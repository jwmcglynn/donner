"""Fail-closed contracts for the signing-only derivative of an existing release."""

import base64
import copy
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess
import tempfile
import unittest
from unittest import mock
import zipfile

from tools import release_candidate as candidate
from tools import release_macos_signing as signing

CERTIFICATE = json.dumps([{"verificationResult": {"signature": {"certificate": {
    "sourceRepositoryIdentifier": "161747980"}}}}])


class SigningTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.team = "ABCDEFGHIJ"
        self.commit = "c" * 40
        self.original = b"original ZIP"
        self.selection = signing.Selection("v0.8.1", self.commit, 77, 2,
                                           hashlib.sha256(self.original).hexdigest())
        self.signature = ("TeamIdentifier=" + self.team + "\n"
                          "Authority=Developer ID Application: Example (" + self.team + ")\n"
                          "Authority=Developer ID Certification Authority\n"
                          "Authority=Apple Root CA\n"
                          "CodeDirectory v=20500 size=99 flags=0x10000(runtime) hashes=1+7\n"
                          "Timestamp=Oct 25, 2026 at 12:00:00\n")

    def test_selection_accepts_only_an_allowlisted_release_and_full_identities(self):
        self.assertEqual(signing.RELEASES, {"v0.8.1": ("refs/heads/release/v0.8.1", False)})
        self.assertEqual(self.selection.ref, "refs/heads/release/v0.8.1")
        good = ("v0.8.1", self.commit, 77, 2, "a" * 64)
        cases = [(0, value) for value in ("main", "v0.8.0", "v0.8.2", "v0.9.0", "v0.8.1\n",
                                          "v0.8.1;echo", "v0.8.1/../../main", "v0.8.1-rc1", "")]
        cases += [(1, "c" * 7), (1, "C" * 40), (1, "c" * 40 + "\n"), (2, 0), (2, True), (3, 0),
                  (4, "a" * 63), (4, "A" * 64), (4, "a" * 64 + "\n")]
        for index, value in cases:
            with self.subTest(index=index, value=value), self.assertRaises(ValueError):
                signing.Selection(*(value if i == index else item for i, item in enumerate(good)))

    def prepare(self, *, run=None, artifact=None, original=None, checksum=None, extra=None,
                attested=("refs/heads/release/v0.8.1", None), selection=None):
        """Run `prepare` on a retained preflight package served by a fake GitHub."""
        original = original or self.original
        digest = hashlib.sha256(original).hexdigest()
        files = {name: b"x" for name in signing.native.NAMES}
        files[signing.ARCHIVE] = original
        files[signing.ARCHIVE + ".sha256"] = (checksum or f"{digest}  {signing.ARCHIVE}\n").encode()
        files.update(extra or {})
        stored = self.root / "stored.zip"
        with zipfile.ZipFile(stored, "w") as archive:
            for name, data in files.items():
                archive.writestr(name, data)
        source = {"head_branch": "release/v0.8.1", "head_sha": self.commit}
        run = {"id": 77, "run_attempt": 2, "path": ".github/workflows/bcr_preflight.yml",
               "event": "workflow_dispatch", "status": "completed", "conclusion": "success",
               "repository": {"id": signing.repository_identity.ID}, **source, **(run or {})}
        name = f"donner-editor-darwin-arm64-{self.commit}-2"
        artifact = {"id": 88, "name": name, "expired": False, "workflow_run": {"id": 77, **source},
                    "digest": "sha256:" + hashlib.sha256(stored.read_bytes()).hexdigest(),
                    **(artifact or {})}

        def api(path):
            if path == "actions/runs/77/attempts/2":
                return run
            self.assertEqual(path, f"actions/runs/77/artifacts?per_page=100&name={name}")
            return {"artifacts": [artifact]}

        def platform(*args, **kwargs):
            self.commands.append(args)
            self.assertEqual(kwargs, {"with_stderr": False})
            named = {flag: args[args.index(flag) + 1] for flag in args if flag.startswith("--s")}
            if (named["--source-ref"], named["--source-digest"]) != (attested[0], attested[1] or self.commit):
                raise ValueError("attestation names another source")
            return CERTIFICATE

        self.commands = []
        work = Path(tempfile.mkdtemp(dir=self.root)) / "work"
        with mock.patch.object(signing, "api", side_effect=api), \
             mock.patch.object(signing, "run", side_effect=platform), \
             mock.patch.object(candidate, "_download_artifact",
                               side_effect=lambda _, path: path.write_bytes(stored.read_bytes())), \
             mock.patch.object(signing, "extract", return_value={"LICENSE": {}}), \
             mock.patch.object(signing.native, "_check_embedded_build_info") as identity, \
             mock.patch.object(signing.native, "validate_native") as native, \
             mock.patch.dict(os.environ, {"GITHUB_SHA": "e" * 40, "GITHUB_RUN_ID": "5",
                                          "GITHUB_RUN_ATTEMPT": "1"}):
            signing.prepare(work, selection or self.selection)
        identity.assert_called_once_with(work / "original" / signing.ARCHIVE,
                                         f"0.8.1\n{self.commit}\n".encode())
        native.assert_called_once()
        return work

    def test_prepare_binds_the_receipt_to_the_attested_preflight_package(self):
        work = self.prepare()
        receipt = json.loads((work / "original/receipt.json").read_text())
        signing.check_receipt(receipt, self.selection)
        self.assertEqual(receipt["preflight"], {"run_id": 77, "attempt": 2, "artifact_id": 88})
        self.assertEqual((work / "original" / signing.ARCHIVE).read_bytes(), self.original)
        (command,) = self.commands
        self.assertEqual(command[:4], ("gh", "attestation", "verify",
                                       str(work / "original" / signing.ARCHIVE)))
        self.assertIn("--deny-self-hosted-runners", command)
        for flag, value in (("--repo", signing.REPOSITORY), ("--source-digest", self.commit),
                            ("--source-ref", "refs/heads/release/v0.8.1"),
                            ("--signer-workflow",
                             signing.REPOSITORY + "/.github/workflows/bcr_preflight.yml")):
            self.assertEqual(command[command.index(flag) + 1], value)

    def test_prepare_refuses_another_run_commit_branch_or_result(self):
        for change in ({"head_branch": "main"}, {"head_branch": "release/v0.8.2"}, {"head_sha": "d" * 40},
                       {"event": "pull_request"}, {"path": ".github/workflows/main.yml"},
                       {"conclusion": "failure"}, {"status": "in_progress"}, {"run_attempt": 1}, {"id": 78},
                       {"repository": {"id": 1, "full_name": signing.REPOSITORY}}, {"repository": {}}):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "preflight attempt"):
                self.prepare(run=change)
        for change in ({"expired": True}, {"name": "other"}, {"workflow_run": {"id": 77}},
                       {"workflow_run": {"id": 1, "head_sha": self.commit}}):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "retain exactly one"):
                self.prepare(artifact=change)
        for attested in (("refs/heads/main", None), ("refs/heads/release/v0.8.1", "d" * 40)):
            with self.subTest(attested=attested), self.assertRaisesRegex(ValueError, "another source"):
                self.prepare(attested=attested)

    def test_prepare_refuses_changed_bytes_and_unexpected_files(self):
        with self.assertRaisesRegex(ValueError, "approved digest"):
            self.prepare(original=b"other ZIP")
        with self.assertRaisesRegex(ValueError, "checksum"):
            self.prepare(checksum="f" * 64 + "  " + signing.ARCHIVE + "\n")
        with self.assertRaisesRegex(ValueError, "GitHub digest"):
            self.prepare(artifact={"digest": "sha256:" + "f" * 64})
        with self.assertRaisesRegex(ValueError, "file set"):
            self.prepare(extra={"extra": b"x"})

    def test_the_allowlist_entry_alone_selects_the_bundle_layout(self):
        for external in (False, True):
            entry = signing.Release("refs/heads/x", external_resources=external)
            with mock.patch.dict(signing.RELEASES, {"v0.8.1": entry}), \
                 mock.patch.object(signing.native, "inspect_archive") as inspect:
                signing.inspect(Path("editor.zip"), "v0.8.1")
            inspect.assert_called_once_with(Path("editor.zip"), external_resources=external)

    def receipt(self, **changes):
        return {"tag": "v0.8.1", "source_commit": self.commit, "source_ref": "refs/heads/release/v0.8.1",
                "preflight": {"run_id": 77, "attempt": 2, "artifact_id": 88},
                "original_sha256": self.selection.digest, **changes}

    def test_receipt_for_another_original_is_refused(self):
        signing.check_receipt(self.receipt(), self.selection)
        for change in ({"tag": "v0.8.0"}, {"source_commit": "d" * 40}, {"source_ref": "refs/heads/main"},
                       {"original_sha256": "f" * 64}, {"preflight": {"run_id": 78, "attempt": 2}},
                       {"preflight": {"run_id": 77, "attempt": 1}}):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "another original"):
                signing.check_receipt(self.receipt(**change), self.selection)

    def test_isolated_verification_refuses_the_original_and_other_receipts(self):
        def verify(data=b"signed ZIP", sidecar=None, inventory=None, **changes):
            work = Path(tempfile.mkdtemp(dir=self.root))
            digest = hashlib.sha256(data).hexdigest()
            (work / signing.ARCHIVE).write_bytes(data)
            (work / (signing.ARCHIVE + ".sha256")).write_text(
                f"{sidecar or digest}  {signing.ARCHIVE}\n")
            (work / "receipt.json").write_text(json.dumps(self.receipt(
                archive_sha256=digest, original_files={}, files={}, team_id=self.team, **changes)))
            with mock.patch.object(signing, "extract", return_value=inventory or {}), \
                 mock.patch.object(signing, "verify_signed") as signature, \
                 mock.patch.object(signing.native, "_check_embedded_build_info"), \
                 mock.patch.object(signing.native, "_check_entrypoint"):
                signing.verify_artifact(work, self.selection)
            signature.assert_called_once_with(mock.ANY, self.team, notarized=True)
            signing.check_verification(work)
        verify()
        with self.assertRaisesRegex(ValueError, "unsigned original"):
            verify(self.original)
        with self.assertRaisesRegex(ValueError, "another original"):
            verify(original_sha256="f" * 64)
        with self.assertRaisesRegex(ValueError, "checksum file"):
            verify(sidecar="f" * 64)
        with self.assertRaisesRegex(ValueError, "inventory differs from receipt"):
            verify(inventory={"LICENSE": {}})

    def test_wrong_team_adhoc_missing_timestamp_and_missing_runtime_are_rejected(self):
        signing.check_signature(self.signature, self.team)
        for fragment in ("TeamIdentifier=" + self.team, "Timestamp=", "runtime",
                         "Authority=Developer ID Certification Authority", "Authority=Apple Root CA"):
            with self.subTest(fragment=fragment), self.assertRaises(ValueError):
                signing.check_signature(self.signature.replace(fragment, "absent"), self.team)
        with self.assertRaises(ValueError):
            signing.check_signature(self.signature + "Signature=adhoc\n", self.team)

    def test_identity_requires_one_valid_developer_id_for_exact_team(self):
        fingerprint = "A" * 40
        line = f'  1) {fingerprint} "Developer ID Application: Example ({self.team})"\n'
        self.assertEqual(signing.signing_identity(line, self.team), fingerprint)
        for text in ("", line + line, line.replace(self.team, "OTHERTEAM1"),
                     line.replace("Developer ID Application", "Apple Development")):
            with self.subTest(text=text), self.assertRaises(ValueError):
                signing.signing_identity(text, self.team)

    def test_resources_allow_only_signatures_images_and_stapled_ticket_to_change(self):
        prefix = signing.native.BUNDLE + "/Contents/"
        original = {name: {"sha256": "old", "mode": 0o644} for name in (
            "LICENSE", "NOTICE.txt", prefix + "Info.plist", prefix + "MacOS/Donner",
            prefix + "Frameworks/libExample.dylib", prefix + "_CodeSignature/CodeResources")}
        final = copy.deepcopy(original)
        final[prefix + "MacOS/Donner"]["sha256"] = "signed"
        final[prefix + "Frameworks/libExample.dylib"]["sha256"] = "signed"
        final[prefix + "_CodeSignature/CodeResources"]["sha256"] = "signed"
        final[prefix + "CodeResources"] = {"sha256": "ticket", "mode": 0o644}
        signing.check_resources(original, final)
        for name in ("LICENSE", "NOTICE.txt", prefix + "Info.plist"):
            bad = copy.deepcopy(final)
            bad[name]["sha256"] = "modified"
            with self.subTest(name=name), self.assertRaises(ValueError):
                signing.check_resources(original, bad)
        with self.assertRaises(ValueError):
            signing.check_resources(original, {**final, prefix + "MacOS/extra": {}})
        with self.assertRaises(ValueError):
            signing.check_resources(original, {k: v for k, v in final.items() if k != "LICENSE"})

    def test_archive_traversal_is_rejected_before_extraction(self):
        source = self.root / "bad.zip"
        with zipfile.ZipFile(source, "w") as archive:
            entry = zipfile.ZipInfo("../outside")
            entry.external_attr = (stat.S_IFREG | 0o644) << 16
            archive.writestr(entry, "bad")
        with self.assertRaises(ValueError):
            signing.extract(source, self.root / "expanded", "v0.8.1")
        self.assertFalse((self.root / "expanded").exists())
        self.assertFalse((self.root / "outside").exists())

    def test_a_caller_can_leave_warnings_out_of_the_output(self):
        result = subprocess.CompletedProcess(["gh"], 0, stdout=b"[]", stderr=b" warning")
        with mock.patch.object(signing.subprocess, "run", return_value=result):
            self.assertEqual(signing.run("gh"), "[] warning")
            self.assertEqual(signing.run("gh", with_stderr=False), "[]")

    def test_failed_platform_command_does_not_disclose_credentials(self):
        secret = "fixture-private-password"
        error = subprocess.CalledProcessError(1, ["security", "-p", secret], stderr=secret.encode())
        with mock.patch.object(signing.subprocess, "run", side_effect=error):
            with self.assertRaises(ValueError) as caught:
                signing.run("/usr/bin/security", "-p", secret)
        self.assertNotIn(secret, str(caught.exception))
        self.assertIsNone(caught.exception.__cause__)

    def test_keychain_failure_retains_safe_actionable_diagnostic(self):
        import contextlib
        import io
        output = io.StringIO()
        path = self.root / "signing-errors.json"
        secret = "fixture-private-password"
        failure = subprocess.CalledProcessError(1, ["security", "import", "-P", secret],
                                                output=b"untrusted certificate", stderr=(
                                                    "MAC verification failed: " + secret).encode())
        with mock.patch.object(signing, "DIAGNOSTIC_PATH", path, create=True), \
             mock.patch.object(signing.subprocess, "run", side_effect=failure), \
             contextlib.redirect_stderr(output), self.assertRaises(ValueError):
            signing.run("/usr/bin/security", "import", "fixture.p12", "-P", secret)
        diagnostic = json.loads(path.read_text())[0]
        self.assertEqual(diagnostic["operation"], "import")
        self.assertEqual(diagnostic["reason"], "pkcs12-password-or-data")
        self.assertEqual(diagnostic["exit_code"], 1)
        self.assertNotIn(secret, path.read_text() + output.getvalue())
        self.assertNotIn("fixture.p12", path.read_text() + output.getvalue())
        self.assertIn("pkcs12-password-or-data", output.getvalue())

    def test_timeout_retains_tool_and_bounded_classification(self):
        import contextlib
        import io
        path = self.root / "signing-errors.json"
        failure = subprocess.TimeoutExpired(["codesign", "secret"], 120,
                                            stderr=b"secret" * 20000)
        with mock.patch.object(signing, "DIAGNOSTIC_PATH", path, create=True), \
             mock.patch.object(signing.subprocess, "run", side_effect=failure), \
             contextlib.redirect_stderr(io.StringIO()), self.assertRaises(ValueError):
            signing.run("/usr/bin/codesign", "--sign", "secret", "app")
        record = json.loads(path.read_text())[0]
        self.assertEqual(record["tool"], "codesign")
        self.assertEqual(record["reason"], "timeout")
        self.assertTrue(record["output_truncated"])
        self.assertLess(path.stat().st_size, 1024)
        self.assertNotIn("secret", path.read_text())

    def test_keychain_and_certificate_cleanup_runs_on_signing_failure(self):
        values = {name: "fixture" for name in signing.SECRET_NAMES}
        values["MACOS_CERTIFICATE_BASE64"] = base64.b64encode(b"fixture-p12").decode() + "\n"
        calls = []
        def platform(*args, **kwargs):
            calls.append(args)
            if "create-keychain" in args:
                Path(args[-1]).write_text("fixture-keychain")
            if "delete-keychain" in args:
                Path(args[-1]).unlink()
            return ""
        with mock.patch.dict(os.environ, values), mock.patch.object(signing, "run", side_effect=platform):
            with self.assertRaisesRegex(ValueError, "test failure"):
                with signing.signing_keychain(self.root):
                    self.assertTrue((self.root / "private/identity.p12").is_file())
                    raise ValueError("test failure")
            for name in signing.SECRET_NAMES:
                self.assertNotIn(name, os.environ)
        self.assertFalse((self.root / "private/identity.p12").exists())
        self.assertFalse((self.root / "private/signing.keychain-db").exists())
        self.assertTrue(any("delete-keychain" in args for args in calls))

    def test_rejected_notarization_preserves_request_and_log(self):
        request_id = "11111111-1111-1111-1111-111111111111"
        result = subprocess.CompletedProcess([], 1, stdout=b'{"status":"Invalid"}', stderr=b"")
        with mock.patch.object(signing.subprocess, "run", return_value=result), \
             mock.patch.object(signing, "run", return_value='{"status":"Invalid","issues":[]}'):
            with self.assertRaisesRegex(ValueError, "did not accept"):
                signing.wait_notarization(self.root, self.root / "keychain", request_id)
        self.assertTrue((self.root / "notary-log.json").exists())
        status = json.loads((self.root / "notary-status.json").read_text())
        self.assertEqual(status, {"id": request_id, "status": "Invalid"})

    def test_wait_timeout_preserves_request_without_claiming_acceptance(self):
        request_id = "11111111-1111-1111-1111-111111111111"
        error = subprocess.TimeoutExpired(["notarytool"], 1260)
        with mock.patch.object(signing.subprocess, "run", side_effect=error), \
             mock.patch.object(signing, "run") as platform:
            with self.assertRaisesRegex(ValueError, "retained request ID"):
                signing.wait_notarization(self.root, self.root / "keychain", request_id)
            platform.assert_not_called()
        self.assertEqual(json.loads((self.root / "notary-status.json").read_text()),
                         {"id": request_id, "status": "Unknown"})

    def test_attestation_rejects_different_bytes_than_the_verifier_checked(self):
        (self.root / signing.ARCHIVE).write_bytes(b"signed package")
        (self.root / "receipt.json").write_text('{"receipt":"fixture"}')
        checksum = self.root / (signing.ARCHIVE + ".sha256")
        checksum.write_text("fixture checksum")
        proof = {"archive_sha256": signing.native.release_cli.digest(self.root / signing.ARCHIVE),
                 "receipt_sha256": signing.native.release_cli.digest(self.root / "receipt.json"),
                 "checksum_sha256": signing.native.release_cli.digest(checksum), "entrypoint": True}
        (self.root / "verification.json").write_text(json.dumps(proof))
        signing.check_verification(self.root)
        checksum.write_text("mutated sidecar")
        with self.assertRaises(ValueError):
            signing.check_verification(self.root)
        checksum.write_text("fixture checksum")
        (self.root / signing.ARCHIVE).write_bytes(b"changed package")
        with self.assertRaises(ValueError):
            signing.check_verification(self.root)

    def test_notary_log_upload_is_bounded_and_redacts_credentials(self):
        raw = json.dumps({"ignored": "private field", "issues": [
            {"severity": "error", "path": "private path", "message": "fixture-password failed"}]})
        with mock.patch.dict(os.environ, {"APPLE_APP_SPECIFIC_PASSWORD": "fixture-password"}):
            summary = signing.notary_log_summary(raw)
        self.assertEqual(summary, {"issues": [{"severity": "error", "message": "[redacted] failed"}]})
        with self.assertRaises(ValueError):
            signing.notary_log_summary(json.dumps({"issues": [{}] * 101}))

    def test_loader_probe_receives_only_explicit_environment(self):
        def execute(*args, **kwargs):
            kwargs["stderr"].write(b"Unknown option --donner-release-loader-check\nUsage: donner-editor ")
            return subprocess.CompletedProcess([], 1)
        minimal = {"PATH": "/usr/bin:/bin", "HOME": str(self.root)}
        with mock.patch.dict(os.environ, {"ACTIONS_ID_TOKEN_REQUEST_TOKEN": "fixture-secret"}), \
             mock.patch.object(signing.native.subprocess, "run", side_effect=execute) as execute_mock:
            signing.native._check_entrypoint(self.root / "app", environment=minimal)
        self.assertEqual(execute_mock.call_args.kwargs["env"], minimal)

    def test_gatekeeper_acceptance_requires_notarized_developer_id(self):
        def platform(*args, **kwargs):
            if "--display" in args:
                return self.signature
            if "--assess" in args:
                return "accepted\nsource=Developer ID\n"
            return ""
        with mock.patch.object(signing, "run", side_effect=platform):
            with self.assertRaisesRegex(ValueError, "Gatekeeper"):
                signing.verify_signed(self.root / "app", self.team, notarized=True)


if __name__ == "__main__":
    unittest.main()
