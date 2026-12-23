"""Fail-closed contracts for publishing a release whose editor ZIP was signed beforehand."""

import copy
import hashlib
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import zipfile

from tools import release_candidate as candidate
from tools import release_macos_signing as signing
from tools import release_signed_publication as publication

TAG = "v0.8.1"
COMMIT = "c" * 40
RECORD = ("55", "1", "a" * 64)
LINE = "Release-Candidate-Record: 55/1 sha256:" + "a" * 64
TEXT = "_Released: 2026-12-23_\n\nThe editor is Developer ID signed and notarized.\n"


def sha256(data):
    return hashlib.sha256(data).hexdigest()


class BodyTest(unittest.TestCase):
    def test_the_workflow_adds_the_only_record_line(self):
        body = publication.compose_body(TEXT, RECORD)
        self.assertEqual(body, TEXT + "\n" + LINE + "\n")
        self.assertEqual(publication.compose_body(TEXT.replace("\n", "\r\n"), RECORD), body)

    def test_a_text_with_a_record_line_or_the_unsigned_wording_is_refused(self):
        for text in ("", " \n", "@release-body.md", "one line\n", TEXT + "<DATE>", TEXT + "<RECORD LINE>", TEXT + LINE, TEXT + "Release-Candidate-Record: later",
                     TEXT + "Release-Candidate-Preflight: 1/1", TEXT + " release-candidate-record:",
                     TEXT + "It is ad-hoc signed.", TEXT + "It is Ad-Hoc\n  signed.", TEXT + "ad hoc signed",
                     TEXT + "ad\u2011hoc signed", TEXT + "ad\u2013hoc", TEXT + "\x00"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                publication.compose_body(text, RECORD)


class FakeGitHub:
    """The release endpoints `publish` uses, with GitHub's refusals for the run's own token."""

    def __init__(self, *, existing=(), refuse=None, runs=()):
        self.releases = [dict(item) for item in existing]
        self.refuse, self.runs, self.calls = refuse, list(runs), []
        self.on_publish = self.on_read = lambda release: None

    def __call__(self, path, *, method="GET", body=None, pages=False):
        self.calls.append((method, path, body))
        path = path.split("?")[0]
        if method == "POST":
            if self.refuse == "create" or "target_commitish" in body:
                raise RuntimeError("HTTP 403: Resource not accessible by integration")
            release = {"id": 9, "assets": [], "target_commitish": "main",
                       "upload_url": "https://uploads.example/9/assets{?name,label}", **body}
            self.releases.append(release)
            return copy.deepcopy(release)
        if method == "PATCH":
            if self.refuse == "publish" or "target_commitish" in body:
                raise RuntimeError("HTTP 403: Resource not accessible by integration")
            self.releases[-1].update(body)
            self.on_publish(self.releases[-1])
            return copy.deepcopy(self.releases[-1])
        if path == "actions/workflows/release.yml/runs":
            return {"workflow_runs": self.runs}
        if path == "releases":
            return [copy.deepcopy(self.releases)]
        if path == "releases/9":
            release = copy.deepcopy(self.releases[-1])
            self.on_read(release)
            return release
        assert path == "releases/tags/" + TAG, path
        return copy.deepcopy(next(item for item in self.releases if not item["draft"]))


class PublishTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.files = Path(temp.name)
        self.manifest = {}
        self.signed = sha256(b"signed ZIP")
        contents = {name: name.encode() for name in publication.asset_names("0.8.1")}
        contents[signing.ARCHIVE] = b"signed ZIP"
        contents[signing.ARCHIVE + ".sha256"] = f"{self.signed}  {signing.ARCHIVE}\n".encode()
        for name, data in contents.items():
            (self.files / name).write_bytes(data)
            self.manifest[name] = sha256(data)

    def publish(self, github, *, upload=None, tag_check=None, manifest=None):
        def store(paths):
            self.uploaded = [path.name for path in paths]
            for path in paths:
                github.releases[-1]["assets"].append(
                    {"name": path.name, "state": "uploaded", "digest": "sha256:" + sha256(path.read_bytes())})
        with mock.patch.object(publication, "github", github), \
             mock.patch.object(publication.time, "sleep"), \
             mock.patch.object(publication.release_artifact_publisher, "Publisher") as publisher, \
             mock.patch.object(publication.release_artifact_publisher, "verify_remote_tag",
                               side_effect=tag_check) as tag:
            publisher.return_value.publish.side_effect = upload or store
            publication.publish(TAG, COMMIT, self.files, manifest or self.manifest, self.signed,
                                publication.compose_body(TEXT, RECORD))
        self.tag = tag

    def assert_left_as_draft(self, github):
        self.assertEqual([item["draft"] for item in github.releases], [True])

    def test_publishes_only_after_all_eight_assets_read_back(self):
        github = FakeGitHub()
        self.publish(github)
        self.assertEqual(len(self.manifest), 8)
        (release,) = github.releases
        self.assertFalse(release["draft"])
        self.assertEqual(release["body"].count("Release-Candidate-Record:"), 1)
        writes = [(method, path) for method, path, _ in github.calls if method != "GET"]
        self.assertEqual(writes, [("POST", "releases"), ("PATCH", "releases/9")])
        self.assertTrue(all("target_commitish" not in body for _, _, body in github.calls if body))
        read_back = [method + path for method, path, _ in github.calls].index("GETreleases/9")
        self.assertLess(read_back, [method for method, _, _ in github.calls].index("PATCH"))
        self.assertEqual(self.tag.call_args_list, [mock.call(TAG, COMMIT)] * 3)
        self.assertEqual(self.uploaded[0], signing.ARCHIVE)

    def test_refusals_by_github_never_leave_a_public_release(self):
        github = FakeGitHub(refuse="create")
        with self.assertRaisesRegex(RuntimeError, "403"):
            self.publish(github)
        self.assertEqual(github.releases, [])
        github = FakeGitHub(refuse="publish")
        with self.assertRaisesRegex(RuntimeError, "403"):
            self.publish(github)
        self.assert_left_as_draft(github)
        self.assertEqual(len(github.releases[0]["assets"]), 8)

    def test_a_failed_or_changed_upload_leaves_a_draft(self):
        def fail(paths):
            raise RuntimeError("upload failed")
        github = FakeGitHub()
        with self.assertRaisesRegex(RuntimeError, "upload failed"):
            self.publish(github, upload=fail)
        self.assert_left_as_draft(github)

        good = [{"name": name, "state": "uploaded", "digest": "sha256:" + digest}
                for name, digest in self.manifest.items()]
        for assets in ([], good[:-1], good + good[:1], good + [{**good[0], "name": "extra"}],
                       [{**good[0], "digest": "sha256:" + "f" * 64}, *good[1:]],
                       [{**good[0], "state": "starter"}, *good[1:]]):
            github = FakeGitHub()
            with self.subTest(assets=assets), self.assertRaisesRegex(ValueError, "eight"):
                self.publish(github, upload=lambda paths: github.releases[-1]["assets"].extend(assets))
            self.assert_left_as_draft(github)

    def test_a_missing_or_moved_tag_is_never_published(self):
        github = FakeGitHub()
        with self.assertRaisesRegex(RuntimeError, "resolve"):
            self.publish(github, tag_check=RuntimeError("release tag does not resolve"))
        self.assertEqual(github.releases, [])
        with self.assertRaisesRegex(RuntimeError, "resolve"):
            self.publish(github, tag_check=[None, RuntimeError("release tag does not resolve")])
        self.assert_left_as_draft(github)
        with self.assertRaisesRegex(RuntimeError, "resolve"):
            self.publish(FakeGitHub(), tag_check=[None, None, RuntimeError("release tag does not resolve")])

    def test_a_stored_draft_that_differs_is_not_published(self):
        for change in ({"draft": False}, {"tag_name": "v0.8.2"}, {"body": TEXT}):
            github = FakeGitHub()
            github.on_read = lambda release, change=change: release.update(change)
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.publish(github)
            self.assert_left_as_draft(github)

    def test_another_public_release_for_the_tag_is_reported(self):
        for change in ({"id": 10}, {"draft": None}):
            github = FakeGitHub()
            github.on_publish = lambda release, change=change: release.update(change)
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "verified draft"):
                self.publish(github)

    def test_an_existing_release_or_draft_for_the_tag_stops_before_any_write(self):
        for draft in (True, False):
            github = FakeGitHub(existing=[{"id": 1, "tag_name": TAG, "draft": draft}])
            with self.subTest(draft=draft), self.assertRaisesRegex(ValueError, "already"):
                self.publish(github)
            self.assertEqual({method for method, _, _ in github.calls}, {"GET"})

    def test_local_files_must_be_exactly_the_verified_ones(self):
        name = signing.ARCHIVE
        for changed in self.manifest:
            github = FakeGitHub()
            with self.subTest(changed=changed), self.assertRaisesRegex(ValueError, "a local file differs"):
                self.publish(github, manifest={**self.manifest, changed: "f" * 64})
            self.assertEqual(github.calls, [])
        with self.assertRaisesRegex(ValueError, "eight"):
            self.publish(FakeGitHub(), manifest={k: v for k, v in self.manifest.items() if k != name})
        (self.files / "extra").write_bytes(b"x")
        with self.assertRaisesRegex(ValueError, "eight"):
            self.publish(FakeGitHub())

    def test_a_consistent_set_with_another_editor_is_refused(self):
        def replace(name, data):
            (self.files / name).write_bytes(data)
            self.manifest[name] = sha256(data)
        github = FakeGitHub()
        replace(signing.ARCHIVE + ".sha256", b"0" * 64 + b"  " + signing.ARCHIVE.encode() + b"\n")
        with self.assertRaisesRegex(ValueError, "checksum file"):
            self.publish(github)
        replace(signing.ARCHIVE, b"unsigned ZIP")
        with self.assertRaisesRegex(ValueError, "not the approved signed one"):
            self.publish(github)
        self.assertEqual(github.calls, [])

    def test_a_release_run_or_changed_zip_after_publication_is_reported(self):
        for run in ({"head_branch": TAG, "head_sha": "d" * 40}, {"head_branch": "x", "head_sha": COMMIT}):
            with self.subTest(run=run), self.assertRaisesRegex(ValueError, "Release workflow started"):
                self.publish(FakeGitHub(runs=[run]))
        self.publish(FakeGitHub(runs=[{"head_branch": "v0.8.0", "head_sha": "d" * 40}]))
        github = FakeGitHub()
        def replace(release):
            release["assets"][0]["digest"] = "sha256:" + "f" * 64
        github.on_publish = replace
        with self.assertRaisesRegex(ValueError, "eight"):
            self.publish(github)


class AttestationTest(unittest.TestCase):
    def test_every_part_of_the_attested_identity_is_required(self):
        with mock.patch.object(publication.subprocess, "run") as run:
            publication.attest(Path("file"), "bcr_preflight.yml", COMMIT, "refs/heads/release/v0.8.1")
        self.assertEqual(run.call_args.args[0], [
            "gh", "attestation", "verify", "file", "--repo", "jwmcglynn/donner",
            "--signer-workflow", "jwmcglynn/donner/.github/workflows/bcr_preflight.yml",
            "--source-digest", COMMIT, "--source-ref", "refs/heads/release/v0.8.1",
            "--deny-self-hosted-runners"])
        self.assertTrue(run.call_args.kwargs["check"])


class SignedPackageTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.original = b"unsigned original"
        self.selection = signing.Selection(TAG, COMMIT, 77, 2, sha256(self.original))

    def fetch(self, *, data=b"signed", approved=None, run=None, receipt=None, proof=None,
              attested=True, files=None, sidecar=None):
        digest = sha256(data)
        receipt = {"tag": TAG, "source_commit": COMMIT, "source_ref": "refs/heads/release/v0.8.1",
                   "preflight": {"run_id": 77, "attempt": 2, "artifact_id": 88},
                   "original_sha256": self.selection.digest, "original_files": {"LICENSE": 1},
                   "files": {"LICENSE": 1}, "archive_sha256": digest, "run_id": "66",
                   "run_attempt": "1", "workflow_commit": "e" * 40, **(receipt or {})}
        members = {signing.ARCHIVE: data, "receipt.json": json.dumps(receipt).encode(),
                   signing.ARCHIVE + ".sha256": sidecar or f"{digest}  {signing.ARCHIVE}\n".encode()}
        members["verification.json"] = json.dumps(proof or {
            "archive_sha256": digest, "receipt_sha256": sha256(members["receipt.json"]),
            "checksum_sha256": sha256(members[signing.ARCHIVE + ".sha256"]), "entrypoint": True}).encode()
        members.update(files or {})
        stored = self.root / "stored.zip"
        with zipfile.ZipFile(stored, "w") as archive:
            for name, value in members.items():
                archive.writestr(name, value)
        run = {"id": 66, "run_attempt": 1, "path": ".github/workflows/sign_macos_release.yml",
               "event": "workflow_dispatch", "status": "completed", "conclusion": "success",
               "head_branch": "main", "head_sha": "e" * 40,
               "repository": {"full_name": signing.REPOSITORY}, **(run or {})}
        artifact = {"id": 99, "name": "signed-editor-66-1", "expired": False,
                    "digest": "sha256:" + sha256(stored.read_bytes()),
                    "workflow_run": {"id": 66, "head_sha": "e" * 40}}

        def attest(path, workflow, commit, ref):
            self.attested.append((path.name, workflow, commit, ref))
            if not attested:
                raise RuntimeError("no attestation")
        self.attested = []
        original = self.root / "original.zip"
        original.write_bytes(self.original)
        with mock.patch.object(signing, "api", side_effect=lambda path: run if "/attempts/" in path
                               else {"artifacts": [artifact]}), \
             mock.patch.object(candidate, "_download_artifact",
                               side_effect=lambda _, path: path.write_bytes(stored.read_bytes())), \
             mock.patch.object(publication, "attest", side_effect=attest), \
             mock.patch.object(signing.native, "inspect_archive", return_value={"LICENSE": 1}), \
             mock.patch.object(signing, "check_resources") as resources:
            result = publication.signed_package(Path(tempfile.mkdtemp(dir=self.root)) / "signed",
                                                self.selection, original, (66, 1), approved or digest)
        resources.assert_called_once()
        return result

    def test_accepts_the_attested_derivative_of_the_recorded_original(self):
        result = self.fetch()
        self.assertEqual((result / signing.ARCHIVE).read_bytes(), b"signed")
        self.assertEqual({name for name, *_ in self.attested},
                         {signing.ARCHIVE, signing.ARCHIVE + ".sha256", "receipt.json", "verification.json"})
        self.assertEqual({item[1:] for item in self.attested},
                         {("sign_macos_release.yml", "e" * 40, "refs/heads/main")})

    def test_the_unsigned_original_is_refused_as_signed(self):
        with self.assertRaisesRegex(ValueError, "unsigned original"):
            self.fetch(data=self.original)
        with self.assertRaisesRegex(RuntimeError, "no attestation"):
            self.fetch(attested=False)

    def test_other_digests_runs_receipts_and_proofs_are_refused(self):
        cases = {
            "approved digest": {"approved": "f" * 64},
            "another branch": {"run": {"head_branch": "release/v0.8.1"}},
            "another workflow": {"run": {"path": ".github/workflows/main.yml"}},
            "failed run": {"run": {"conclusion": "failure"}},
            "another original": {"receipt": {"original_sha256": "f" * 64}},
            "another preflight": {"receipt": {"preflight": {"run_id": 1, "attempt": 1}}},
            "another commit": {"receipt": {"source_commit": "d" * 40}},
            "another tag": {"receipt": {"tag": "v0.8.0"}},
            "another signing run": {"receipt": {"run_id": "67"}},
            "another archive": {"receipt": {"archive_sha256": "f" * 64}},
            "another inventory": {"receipt": {"files": {"LICENSE": 2}}},
            "another original inventory": {"receipt": {"original_files": {"LICENSE": 2}}},
            "unbound proof": {"proof": {"entrypoint": True}},
            "another checksum": {"sidecar": b"f" * 64 + b"  " + signing.ARCHIVE.encode() + b"\n"},
            "extra file": {"files": {"extra": b"x"}},
        }
        for label, change in cases.items():
            with self.subTest(label), self.assertRaises(ValueError):
                self.fetch(**change)


class VerifyTest(unittest.TestCase):
    def test_a_staged_file_that_differs_from_the_record_is_refused(self):
        for changed in ("donner-0.8.1.tar.gz", "donner-svg_linux_x86_64.sha256"):
            with self.subTest(changed=changed), self.assertRaisesRegex(ValueError, "candidate record"):
                self.verify(changed)

    def test_release_commit_tools_run_every_release_check_before_staging(self):
        """The commands are release.yml's, run by the release commit's own tools."""
        self.verify()

    def verify(self, changed=None):
        with tempfile.TemporaryDirectory() as temporary:
            root, work = Path(temporary) / "release", Path(temporary) / "work"
            root.mkdir()
            version, commands, attested = "0.8.1", [], []
            names = {"source": f"donner-{version}.tar.gz", "cli-linux": "donner-svg_linux_x86_64",
                     "cli-macos": "donner-svg_darwin_arm64", "editor-macos": signing.ARCHIVE}
            artifacts = {role: {} for role in candidate.ARTIFACT_WORKFLOWS}
            for role, name in names.items():
                artifacts[role] = {"run_id": 77, "attempt": 2, "files": {
                    item: sha256(item.encode()) for item in (name, name + ".sha256")}}
            raw = candidate._canonical_bytes({
                "schema": candidate.SCHEMA, "source": {"commit": COMMIT, "version": version},
                "artifacts": artifacts, "evidence": {key: {} for key in candidate.EVIDENCE_WORKFLOWS},
                "reviews": {key: "0" * 64 for key in candidate.REVIEW_NAMES}})

            def tool(release_root, module, *args):
                self.assertEqual(release_root, root)
                commands.append((module, args[0]))
                if args[0] == "select-record":
                    Path(args[args.index("--github-output") + 1]).write_text("artifact_id=88\n")
                if args[0] == "release":
                    record = work / "candidate/record"
                    record.mkdir(parents=True)
                    (record / "candidate.json").write_bytes(raw)
                    for role, name in names.items():
                        (work / "release" / role).mkdir(parents=True)
                        for item in (name, name + ".sha256", name + ".bazel.lock", name + ".NOTICE.txt"):
                            data = b"changed" if item == changed else item.encode()
                            (work / "release" / role / item).write_bytes(data)

            def signed(directory, selection, original, run, digest):
                self.assertEqual(selection, signing.Selection(TAG, COMMIT, 77, 2,
                                                              sha256(signing.ARCHIVE.encode())))
                directory.mkdir()
                for item in (signing.ARCHIVE, signing.ARCHIVE + ".sha256"):
                    (directory / item).write_bytes(b"signed " + item.encode())
                return directory

            with mock.patch.object(publication, "release_tool", side_effect=tool), \
                 mock.patch.object(publication, "head_commit", return_value=COMMIT), \
                 mock.patch.object(publication, "attest", side_effect=lambda path, *rest: attested.append(
                     (path.name, *rest))), \
                 mock.patch.object(publication, "signed_package", side_effect=signed):
                manifest = publication.verify(root, work, TAG, COMMIT, ("55", "1", sha256(raw)), (66, 1), "b" * 64, TEXT)
            self.assertEqual(commands, [
                ("bcr_release", "select-record"), ("release_candidate", "release"), ("bcr_source", "verify"),
                ("release_cli", "verify-release"), ("release_macos_editor", "verify")])
            self.assertEqual(attested[0], ("candidate.json", "release_candidate.yml", COMMIT,
                                           "refs/heads/release/v0.8.1"))
            self.assertEqual(len(attested), 11)
            self.assertEqual({item[1:] for item in attested[1:]},
                             {("bcr_preflight.yml", COMMIT, "refs/heads/release/v0.8.1")})
            self.assertEqual(set(manifest), publication.asset_names(version))
            self.assertEqual(manifest[signing.ARCHIVE], sha256(b"signed " + signing.ARCHIVE.encode()))
            self.assertEqual({path.name for path in (work / "assets").iterdir()}, set(manifest))

    def test_a_tag_outside_the_allowlist_is_refused_before_any_command(self):
        with mock.patch.object(publication, "release_tool") as tool, self.assertRaisesRegex(ValueError, "allowlist"):
            publication.verify(Path("x"), Path("y"), "v0.8.0", COMMIT, RECORD, (66, 1), "b" * 64, TEXT)
        tool.assert_not_called()

    def test_a_tag_on_another_commit_runs_none_of_its_code(self):
        with mock.patch.object(publication, "release_tool") as tool, \
             mock.patch.object(publication, "head_commit", return_value="d" * 40), \
             self.assertRaisesRegex(ValueError, "approved commit"):
            publication.verify(Path("x"), Path("y"), TAG, COMMIT, RECORD, (66, 1), "b" * 64, TEXT)
        tool.assert_not_called()


if __name__ == "__main__":
    unittest.main()
