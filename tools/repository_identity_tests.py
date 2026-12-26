"""The repository is known by its numeric ID, before and after a rename."""

import contextlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import unittest
from unittest import mock

from python.runfiles import runfiles

from tools import bcr_source
from tools import repository_identity as identity

OLD, NEW = "jwmcglynn/donner", "jwmcglynn/donner-svg"
OURS = "161747980"
COMMIT = "a" * 40
WORKFLOW = ".github/workflows/deploy_docs.yaml"


def _text(path):
    return Path(runfiles.Create().Rlocation("donner/" + path)).read_text(encoding="utf-8")


def _output(*identifiers):
    """gh's JSON for one attestation per identifier; None leaves the field out."""
    return json.dumps([{"verificationResult": {"signature": {"certificate": (
        {} if value is None else {"sourceRepositoryIdentifier": value})}}}
        for value in identifiers]).encode()


class RepositoryTest(unittest.TestCase):
    def test_the_id_decides_and_the_name_does_not(self):
        for name in (OLD, NEW):
            self.assertTrue(identity.is_donner({"id": 161747980, "full_name": name}))
            for repository in ({"id": 1, "full_name": name}, {"id": OURS, "full_name": name},
                               {"id": None, "full_name": name}, {"id": 161747980.0},
                               {"full_name": name}, {}, None, name):
                with self.subTest(repository=repository):
                    self.assertFalse(identity.is_donner(repository))

    def test_a_workflow_needs_the_id_of_the_repository(self):
        for name in (OLD, NEW):
            self.assertTrue(identity.runs_in_donner(
                {"GITHUB_REPOSITORY": name, "GITHUB_REPOSITORY_ID": OURS}))
            for value in ({}, {"GITHUB_REPOSITORY_ID": ""}, {"GITHUB_REPOSITORY_ID": "1"},
                          {"GITHUB_REPOSITORY_ID": OURS + " "}):
                with self.subTest(name=name, value=value):
                    self.assertFalse(identity.runs_in_donner({"GITHUB_REPOSITORY": name, **value}))

    def test_addresses_follow_the_current_name_and_never_an_unknown_one(self):
        for environ, name, base in (({"GITHUB_REPOSITORY": OLD}, OLD, "/donner/"),
                                    ({"GITHUB_REPOSITORY": NEW}, NEW, "/donner-svg/"),
                                    ({"GITHUB_REPOSITORY": "someone/donner"}, NEW, "/donner-svg/"),
                                    ({"GITHUB_REPOSITORY": "jwmcglynn/third"}, NEW, "/donner-svg/"),
                                    ({}, NEW, "/donner-svg/")):
            with self.subTest(environ=environ):
                self.assertEqual(identity.current_name(environ), name)
                self.assertEqual(identity.site_base(environ), base)

    def test_the_literal_ids_agree(self):
        self.assertIn(f"donner_id={identity.ID}\n", _text(".github/actions/pr-trust/classify.sh"))
        for workflow, count in (("bcr_preflight.yml", 2), ("publish_bcr.yml", 1),
                                ("release_candidate.yml", 1)):
            text = _text(".github/workflows/" + workflow)
            self.assertEqual(re.findall(r"github\.repository_id == '(\d+)'", text),
                             [str(identity.ID)] * count, workflow)
            self.assertNotRegex(text, r"github\.repository == ", workflow)
        self.assertIn(f'environ.get("GITHUB_REPOSITORY_ID") == "{identity.ID}"',
                      _text("tools/bcr_preflight.py"))

    def test_the_registry_templates_use_one_name(self):
        # The registry matches source.json's URL against metadata.json's `repository` as text.
        metadata = json.loads(_text(".bcr/metadata.template.json"))
        source = json.loads(_text(".bcr/source.template.json"))
        self.assertEqual(metadata["repository"], ["github:" + identity.NAME])
        self.assertEqual(metadata["homepage"], "https://github.com/" + identity.NAME)
        self.assertEqual(source["url"].format(TAG="v1.2.3", VERSION="1.2.3"),
                         bcr_source.source_url("1.2.3"))
        self.assertTrue(source["url"].startswith(f"https://github.com/{identity.NAME}/"))

    def test_the_registry_presubmit_uses_the_module_name(self):
        # The registry's own test module has no repo_name, so only the module's name resolves there.
        repositories = re.findall(r"@+([^/\s\"']*)//", _text(".bcr/presubmit.yml"))
        self.assertTrue(repositories)
        self.assertEqual(set(repositories), {bcr_source.MODULE_NAME})


class AttestationTest(unittest.TestCase):
    def verify(self, signed_as, output=_output(OURS), current=NEW, **changes):
        """Verify a record whose certificate carries the name `signed_as`."""
        self.commands = []

        def gh(command):
            self.commands.append(command)
            if command[command.index("--repo") + 1] != signed_as:
                raise ValueError("expected SourceRepositoryURI differs")
            return output

        with mock.patch.dict(os.environ, {"GITHUB_REPOSITORY": current}):
            return identity.verify_attestation(
                Path("record"), workflow=WORKFLOW, commit=COMMIT, ref="refs/heads/main",
                execute=gh, **changes)

    def test_every_part_of_the_identity_is_required(self):
        self.verify(NEW, bundle=Path("bundle.json"))
        self.assertEqual(self.commands, [[
            "gh", "attestation", "verify", "record", "--bundle", "bundle.json", "--repo", NEW,
            "--signer-workflow", NEW + "/" + WORKFLOW, "--source-digest", COMMIT,
            "--source-ref", "refs/heads/main", "--deny-self-hosted-runners", "--format", "json"]])

    def test_records_of_both_names_pass_on_both_sides_of_the_rename(self):
        for current in (OLD, NEW):
            for signed_as in (OLD, NEW):
                with self.subTest(current=current, signed_as=signed_as):
                    self.assertEqual(self.verify(signed_as, current=current), _output(OURS))
                    names = [command[command.index("--repo") + 1] for command in self.commands]
                    self.assertEqual(names, [current] if signed_as == current else
                                     [current, signed_as])
                    for name, command in zip(names, self.commands):
                        self.assertIn(name + "/" + WORKFLOW, command)

    def test_a_record_under_any_other_name_is_refused(self):
        for signed_as in ("someone/donner", "someone/donner-svg", "jwmcglynn/third"):
            for current in (OLD, NEW, signed_as):
                with self.subTest(signed_as=signed_as, current=current), \
                     self.assertRaisesRegex(ValueError, "SourceRepositoryURI differs"):
                    self.verify(signed_as, current=current)

    def test_a_certificate_with_another_id_or_none_is_refused_under_either_name(self):
        for name in (OLD, NEW):
            for output in (_output("1"), _output(None), _output(""), _output(OURS, "1"),
                           _output(OURS, None), b"[]"):
                with self.subTest(name=name, output=output), \
                     self.assertRaisesRegex(ValueError, "another repository ID"):
                    self.verify(name, output)
            for output in (b"", b"null", b"{}x", b"[{}]", b'[{"verificationResult": null}]',
                           b'[{"verificationResult": {"signature": {"certificate": []}}}]'):
                with self.subTest(name=name, output=output), \
                     self.assertRaisesRegex(ValueError, "no readable attestation certificate"):
                    self.verify(name, output)

    def test_the_log_says_when_the_other_name_made_the_check_pass(self):
        other = f"valid under the repository's other name, {OLD}"
        for signed_as, expected in ((NEW, ""), (OLD, other)):
            with self.subTest(signed_as=signed_as), \
                 contextlib.redirect_stderr(io.StringIO()) as log:
                self.verify(signed_as)
                self.assertIn(expected, log.getvalue())
                self.assertEqual(bool(expected), bool(log.getvalue()))

    def test_a_failed_command_is_a_failed_check(self):
        errors = [subprocess.CalledProcessError(status, ["gh"]) for status in (1, 4)]
        with mock.patch.object(identity.subprocess, "run", side_effect=errors) as run, \
             self.assertRaisesRegex(ValueError, "exit status 1.*; .*exit status 4"):
            identity.verify_attestation(Path("record"), workflow=WORKFLOW, commit=COMMIT,
                                        ref="refs/heads/main")
        self.assertEqual(run.call_count, 2)
        self.assertTrue(run.call_args.kwargs["check"])


if __name__ == "__main__":
    unittest.main()
