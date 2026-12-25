"""Immutable storage, corrupted chunk and concurrent-activation negative controls."""
import base64
import copy
import io
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest import mock

from tools import docs_site as site
from tools import docs_store as store


class RepositoryNameTest(unittest.TestCase):
    def test_the_remote_follows_the_repository_name(self):
        for name in ("jwmcglynn/donner", "jwmcglynn/donner-svg"):
            with self.subTest(name=name), mock.patch.dict(os.environ, GITHUB_REPOSITORY=name):
                fresh = runpy.run_path(store.__file__)
                self.assertEqual(fresh["REMOTE_URL"], "https://github.com/" + name + ".git")


class StoreTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.archive = self.root / "site.tar"
        self.archive.write_bytes(b"independent main and release bytes" * 500)
        self.payload = self.root / "payload"
        self.payload.mkdir()

    def test_roundtrip_survives_actions_expiry_without_github_artifacts(self):
        record = store.split_archive(self.archive, self.payload)
        output = self.root / "restored.tar"
        store.restore(record, output, lambda name: (self.payload / name).read_bytes())
        self.assertEqual(output.read_bytes(), self.archive.read_bytes())

    def test_github_raw_reads_preserve_binary_archive_chunks(self):
        record = store.split_archive(self.archive, self.payload)
        def run(args, *, stdout, **kwargs):
            self.assertIn("Accept: application/vnd.github.raw", args)
            self.assertNotIn("Accept: application/vnd.github.raw+json", args)
            path = args[2].split("/contents/", 1)[1].split("?ref=", 1)[0]
            stdout.write((self.payload / path).read_bytes())
            return store.subprocess.CompletedProcess(args, 0, stderr=b"")
        output = self.root / "downloaded.tar"
        with mock.patch.object(store.subprocess, "run", side_effect=run):
            store.restore(record, output, lambda name: store.GitHub().file("a" * 40, name))
        self.assertEqual(output.read_bytes(), self.archive.read_bytes())

    def test_corrupted_missing_and_oversized_chunks_are_rejected(self):
        record = store.split_archive(self.archive, self.payload)
        for failure in (b"changed", b"", b"x" * (store.CHUNK + 1)):
            with self.subTest(size=len(failure)), self.assertRaisesRegex(ValueError, "chunk changed"):
                store.restore(record, self.root / ("bad-" + str(len(failure)) + ".tar"), lambda name: failure)

    def test_uncompressed_size_and_digest_are_enforced(self):
        record = store.split_archive(self.archive, self.payload)
        for change in ({"size": 10}, {"sha256": "0" * 64}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                store.restore({**record, **change}, self.root / "bad.tar", lambda name: (self.payload / name).read_bytes())
            (self.root / "bad.tar").unlink(missing_ok=True)

    def test_chunk_path_cannot_select_another_blob(self):
        record = store.split_archive(self.archive, self.payload)
        record["chunks"][0]["path"] = "../secret"
        with self.assertRaisesRegex(ValueError, "invalid stored chunk"):
            store.validate_archive(record)

    def test_legacy_complete_archives_remain_restorable(self):
        import gzip
        data = b"previously published complete site"
        compressed = gzip.compress(data, mtime=1)
        digest = site.digest(compressed)
        part = {"path": f"objects/{digest}/0000.part", "sha256": digest, "size": len(compressed)}
        record = {"sha256": site.digest(data), "size": len(data), "compressed_sha256": digest,
                  "chunks": [part]}
        output = self.root / "legacy.tar"
        store.restore(record, output, lambda name: compressed)
        self.assertEqual(output.read_bytes(), data)

    def test_unchanged_raw_chunks_are_reused_across_complete_archives(self):
        one = self.root / "one.tar"
        two = self.root / "two.tar"
        one.write_bytes(b"s" * 1024 + b"old main" * 50)
        two.write_bytes(b"s" * 1024 + b"new main" * 50)
        with mock.patch.object(store, "RAW_CHUNK", 1024):
            first = store.split_archive(one, self.payload)
            second = store.split_archive(two, self.payload)
            self.assertEqual(first["schema"], 2)
            self.assertEqual(first["chunks"][0], second["chunks"][0])
            self.assertNotEqual(first["chunks"][1], second["chunks"][1])
            self.assertEqual(len(list(self.payload.rglob("*.part"))), 3)
            for name, record, original in (("first", first, one), ("second", second, two)):
                output = self.root / name
                store.restore(record, output, lambda path: (self.payload / path).read_bytes())
                self.assertEqual(output.read_bytes(), original.read_bytes())

    def test_compressed_raw_and_complete_hashes_are_independently_verified(self):
        record = store.split_archive(self.archive, self.payload)
        wrong_raw = copy.deepcopy(record)
        wrong_raw["chunks"][0]["raw_sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "raw chunk changed"):
            store.restore(wrong_raw, self.root / "raw-bad", lambda path: (self.payload / path).read_bytes())
        wrong_total = {**record, "sha256": "0" * 64}
        with self.assertRaisesRegex(ValueError, "restored archive changed"):
            store.restore(wrong_total, self.root / "total-bad", lambda path: (self.payload / path).read_bytes())
        with self.assertRaisesRegex(ValueError, "format"):
            store.validate_archive({**record, "schema": 3})

    def test_chunk_expansion_is_bounded_by_its_declared_raw_size(self):
        record = store.split_archive(self.archive, self.payload)
        record["size"] = 1
        record["chunks"][0]["raw_size"] = 1
        with self.assertRaisesRegex(ValueError, "raw chunk changed"):
            store.restore(record, self.root / "expansion", lambda path: (self.payload / path).read_bytes())

    def test_pinned_branch_advance_blocks_before_any_blob_write(self):
        api = mock.Mock()
        api.tip.return_value = "b" * 40
        with self.assertRaisesRegex(ValueError, "advanced"):
            store.commit(api, "a" * 40, self.payload, {})
        api.call.assert_not_called()

    def test_existing_immutable_entry_cannot_be_replaced(self):
        (self.payload / "objects").mkdir()
        (self.payload / "objects/x").write_bytes(b"new")
        api = mock.Mock()
        api.tip.return_value = "a" * 40
        api.file.return_value = b"old"
        with self.assertRaisesRegex(ValueError, "immutable storage entry"):
            store.commit(api, "a" * 40, self.payload, {})
        api.call.assert_not_called()

    def test_failure_reading_old_entry_does_not_create_or_overwrite_it(self):
        (self.payload / "objects").mkdir()
        (self.payload / "objects/x").write_bytes(b"new")
        api = mock.Mock()
        api.tip.return_value = "a" * 40
        api.file.side_effect = ValueError("permission denied")
        with self.assertRaisesRegex(ValueError, "cannot inspect"):
            store.commit(api, "a" * 40, self.payload, {})
        api.call.assert_not_called()

    def test_rate_limited_request_is_repeated_after_the_reset_with_fresh_output(self):
        import json
        import time
        calls = []
        def run(args, *, stdout, **kwargs):
            calls.append(args[:3])
            if args[:3] == ["gh", "api", "rate_limit"]:
                window = {"limit": 1000, "remaining": 0, "used": 1000, "reset": int(time.time())}
                return store.subprocess.CompletedProcess(
                    args, 0, json.dumps({"resources": {"core": window}}), "")
            if len(calls) == 1:
                stdout.write(b'{"partial"')
                return store.subprocess.CompletedProcess(
                    args, 1, stderr=b"HTTP 403: API rate limit exceeded for installation.")
            stdout.write(b'{"object": {"sha": "' + b"b" * 40 + b'"}}')
            return store.subprocess.CompletedProcess(args, 0, stderr=b"")
        with mock.patch.object(store.subprocess, "run", side_effect=run):
            self.assertEqual(store.GitHub().tip(), "b" * 40)
        endpoint = ["gh", "api", "repos/jwmcglynn/donner-svg/git/ref/heads/docs-snapshots"]
        self.assertEqual(calls, [endpoint, ["gh", "api", "rate_limit"], endpoint])

    def test_actual_subprocess_timeout_becomes_an_unknown_outcome(self):
        import subprocess
        with mock.patch.object(store.subprocess, "run", side_effect=subprocess.TimeoutExpired("gh", 180)), \
             self.assertRaisesRegex(ValueError, "outcome is unknown"):
            store.GitHub().call("repos/jwmcglynn/donner-svg/pages/deployments", "POST", {"artifact_id": 1})

    def test_api_error_reports_status_and_safe_details_without_tokens_or_commands(self):
        import json
        import os
        token = "example-sensitive-token"
        def run(args, *, stdout, **kwargs):
            stdout.write(json.dumps({"message": "Invalid tree " + token + "\n::error::forged",
                                     "errors": [{"resource": "Tree", "field": "base_tree", "code": "invalid",
                                                 "value": "private input"}]}).encode())
            return store.subprocess.CompletedProcess(args, 1, stderr=b"gh: Validation Failed (HTTP 422)")
        with mock.patch.dict(os.environ, {"GH_TOKEN": token}), \
             mock.patch.object(store.subprocess, "run", side_effect=run), \
             self.assertRaises(ValueError) as raised:
            store.GitHub().call("repos/jwmcglynn/donner-svg/git/trees", "POST", {"secret": "private input"})
        detail = str(raised.exception)
        self.assertIn("POST repos/jwmcglynn/donner-svg/git/trees", detail)
        self.assertIn("HTTP 422", detail)
        self.assertIn("base_tree", detail)
        self.assertNotIn(token, detail)
        self.assertNotIn("private input", detail)
        self.assertNotIn("\n", detail)
        self.assertNotIn("::error::", detail)

    def test_missing_api_object_remains_distinguishable_from_other_failures(self):
        result = store.subprocess.CompletedProcess([], 1, stderr=b"gh: Not Found (HTTP 404)")
        with mock.patch.object(store.subprocess, "run", return_value=result):
            self.assertIsNone(store.GitHub().tip())

    def test_non_json_failure_keeps_a_bounded_redacted_network_diagnostic(self):
        import os
        token = "example-network-token"
        result = store.subprocess.CompletedProcess([], 1,
            stderr=("TLS handshake failed " + token + "\n::error::forged " + "x" * 6000).encode())
        with mock.patch.dict(os.environ, {"GH_TOKEN": token}), \
             mock.patch.object(store.subprocess, "run", return_value=result), \
             self.assertRaises(ValueError) as raised:
            store.GitHub().call("repos/jwmcglynn/donner-svg/git/trees", "POST")
        detail = str(raised.exception)
        self.assertIn("TLS handshake failed", detail)
        self.assertNotIn(token, detail)
        self.assertNotIn("\n", detail)
        self.assertNotIn("::error::", detail)
        self.assertLess(len(detail), 1600)

    def test_pending_index_is_optional_but_must_be_a_distinct_content_address(self):
        from tools.docs_site import canonical
        api = mock.Mock()
        state = {"schema": 1, "releases": {}, "current": "a" * 64, "previous": None}
        for pending in ("b" * 64, "a" * 64, "latest", None):
            api.file.return_value = canonical({**state, "pending": pending})
            if pending == "b" * 64:
                self.assertEqual(store.read_index(api, "c" * 40)["pending"], pending)
            else:
                with self.subTest(pending=pending), self.assertRaisesRegex(ValueError, "pending"):
                    store.read_index(api, "c" * 40)

    def test_writer_requires_complete_live_branch_and_environment_protection(self):
        rules = [{"type": "deletion"}, {"type": "non_fast_forward"}]
        env = {"can_admins_bypass": False, "protection_rules": [
            {"type": "required_reviewers", "prevent_self_review": False, "reviewers": [
                {"type": "User", "reviewer": {"login": "jwmcglynn", "id": 103489}}]}],
            "deployment_branch_policy": {"protected_branches": False, "custom_branch_policies": True}}
        branches = {"total_count": 1, "branch_policies": [{"name": "main", "type": "branch"}]}
        api = store.GitHub()
        with mock.patch.object(api, "call", side_effect=[rules, env, branches]):
            api.require_protection()
        with mock.patch.object(api, "call", side_effect=[rules, {**env, "can_admins_bypass": True}, branches]):
            api.require_protection()
        for changed in ({**env, "can_admins_bypass": None}, {**env, "protection_rules": []}):
            with mock.patch.object(api, "call", side_effect=[rules, changed]), self.assertRaisesRegex(ValueError, "required reviewers"):
                api.require_protection()
        with mock.patch.object(api, "call", side_effect=[rules, env,
            {"total_count": 1, "branch_policies": [{"name": "*", "type": "branch"}]}]), \
            self.assertRaisesRegex(ValueError, "only the main"):
            api.require_protection()

    def test_manual_environment_rejects_another_reviewer_or_team(self):
        rules = [{"type": "deletion"}, {"type": "non_fast_forward"}]
        reviewer = {"type": "User", "reviewer": {"login": "jwmcglynn", "id": 103489}}
        env = {"can_admins_bypass": True, "protection_rules": [
            {"type": "required_reviewers", "prevent_self_review": False, "reviewers": [reviewer]}],
            "deployment_branch_policy": {"protected_branches": False, "custom_branch_policies": True}}
        for replacement in ([{"type": "User"}], [{"type": "Team", "reviewer": {"login": "jwmcglynn", "id": 103489}}],
                            [{"type": "User", "reviewer": {"login": "another-user", "id": 103489}}],
                            [{"type": "User", "reviewer": {"login": "jwmcglynn", "id": 1}}], [reviewer, reviewer]):
            changed = copy.deepcopy(env)
            changed["protection_rules"][0]["reviewers"] = replacement
            with self.subTest(replacement=replacement), mock.patch.object(store.GitHub, "call", side_effect=[rules, changed, {"total_count": 1, "branch_policies": [{"name": "main", "type": "branch"}]}]), \
                 self.assertRaisesRegex(ValueError, "reviewer"):
                store.GitHub().require_protection()

    def test_automatic_environment_has_its_own_exact_main_only_protection(self):
        import os
        context = {"GITHUB_REPOSITORY": "jwmcglynn/donner",
                   "GITHUB_REPOSITORY_ID": "161747980", "GITHUB_REF": "refs/heads/main",
                   "GITHUB_EVENT_NAME": "workflow_run", "GITHUB_SHA": "a" * 40,
                   "GITHUB_WORKFLOW_REF": "jwmcglynn/donner/.github/workflows/deploy_docs.yaml@refs/heads/main"}
        rules = [{"type": "deletion"}, {"type": "non_fast_forward"}]
        env = {"can_admins_bypass": False, "protection_rules": [],
               "deployment_branch_policy": {"protected_branches": False, "custom_branch_policies": True}}
        branches = {"total_count": 1, "branch_policies": [{"name": "main", "type": "branch"}]}
        api = store.GitHub()
        with mock.patch.dict(os.environ, context), mock.patch.object(api, "call", side_effect=[rules, env, branches]) as call:
            api.require_protection()
            self.assertIn("environments/github-pages-main", call.call_args_list[1].args[0])
        with mock.patch.dict(os.environ, context), mock.patch.object(api, "call", side_effect=[rules, {**env, "can_admins_bypass": True}, branches]):
            api.require_protection()
        with mock.patch.dict(os.environ, context), \
             mock.patch.object(api, "call", side_effect=[rules, {**env, "can_admins_bypass": None}]), \
             self.assertRaisesRegex(ValueError, "explicit administrator bypass"):
            api.require_protection()

    def test_unconfigured_snapshot_rules_block_the_writer(self):
        api = store.GitHub()
        with mock.patch.object(api, "call", return_value=[]) as call, \
             self.assertRaisesRegex(ValueError, "deletion and non-fast-forward"):
            api.require_protection()
        self.assertEqual(call.call_count, 1)

    def test_noncanonical_index_and_composition_ids_are_rejected(self):
        api = mock.Mock()
        api.tip.return_value = "a" * 40
        api.file.return_value = site.canonical({"schema": 1, "releases": {}, "current": "../x", "previous": None})
        with self.assertRaisesRegex(ValueError, "composition ID"):
            store.index(api, "a" * 40)

    def _git(self, repo: Path, *args: str, input_bytes: bytes | None = None) -> str:
        env = {
            **os.environ,
            "GIT_AUTHOR_NAME": "test-bot",
            "GIT_AUTHOR_EMAIL": "test-bot@example.com",
            "GIT_COMMITTER_NAME": "test-bot",
            "GIT_COMMITTER_EMAIL": "test-bot@example.com",
        }
        result = subprocess.run(
            ["git", *args],
            cwd=repo,
            env=env,
            input=input_bytes,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        )
        return result.stdout.decode("utf-8").strip()

    def _init_upstream_repo(self, name: str = "upstream.git") -> Path:
        upstream = self.root / name
        self._git(self.root, "init", "--bare", str(upstream))
        self._git(upstream, "config", "uploadpack.allowFilter", "true")
        return upstream

    def _seed_branch(self, upstream: Path, entries: dict[str, bytes]) -> str:
        seed = self.root / (upstream.stem + "-seed.git")
        self._git(self.root, "init", "--bare", str(seed))
        index_lines = []
        for rel, content in sorted(entries.items()):
            blob_sha = self._git(seed, "hash-object", "-w", "--stdin", input_bytes=content)
            index_lines.append(f"100644 blob {blob_sha}\t{rel}\n")
        self._git(seed, "update-index", "--index-info", input_bytes="".join(index_lines).encode("utf-8"))
        tree_sha = self._git(seed, "write-tree")
        commit_sha = self._git(seed, "commit-tree", tree_sha, "-m", "Seed snapshot")
        self._git(seed, "push", f"file://{upstream}", f"{commit_sha}:refs/heads/{store.BRANCH}")
        return commit_sha

    def _make_git_backed_api(self, upstream: Path):
        """Build a real store.GitHub pointed at a local bare repo with REST calls forbidden."""
        api = store.GitHub(remote_url=f"file://{upstream}")

        def tip():
            result = subprocess.run(
                ["git", "rev-parse", "--verify", f"refs/heads/{store.BRANCH}"],
                cwd=upstream,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
            return result.stdout.strip() if result.returncode == 0 else None

        def read_file(commit: str, name: str) -> bytes:
            result = subprocess.run(
                ["git", "cat-file", "-p", f"{commit}:{name}"],
                cwd=upstream,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
            if result.returncode != 0:
                raise ValueError("GitHub request failed: GET contents; HTTP 404 (404)")
            return result.stdout

        def forbid_call(endpoint, method="GET", data=None, raw=False, maximum=store.MAX_CONTROL):
            raise AssertionError(f"unexpected REST API call: {method} {endpoint}")

        api.tip = mock.Mock(side_effect=tip)
        api.require_protection = mock.Mock()
        api.file = mock.Mock(side_effect=read_file)
        api.call = mock.Mock(side_effect=forbid_call)
        return api

    def test_commit_pushes_blobless_git_pack_with_large_objects_tree(self):
        upstream = self._init_upstream_repo("large-upstream.git")
        seed = self.root / "large-seed.git"
        self._git(self.root, "init", "--bare", str(seed))
        chunk_sha = self._git(seed, "hash-object", "-w", "--stdin", input_bytes=b"chunk-bytes")
        index_sha = self._git(seed, "hash-object", "-w", "--stdin", input_bytes=b'{"schema":1}')
        lines = [f"100644 blob {index_sha}\tindex.json\n"]
        lines.extend(f"100644 blob {chunk_sha}\tobjects/{i:064x}/0000.part\n" for i in range(5000))
        self._git(seed, "update-index", "--index-info", input_bytes="".join(lines).encode("utf-8"))
        root_tree = self._git(seed, "write-tree")
        expected = self._git(seed, "commit-tree", root_tree, "-m", "Seed 5000 objects")
        self._git(seed, "push", f"file://{upstream}", f"{expected}:refs/heads/{store.BRANCH}")

        new_obj = "f" * 64
        comp_id = "9" * 64
        for rel, content in (
            (f"objects/{new_obj}/0000.part", b"part-zero"),
            (f"compositions/{comp_id}/manifest.json", b"{}"),
            ("releases/0.8.0/record.json", b"{}"),
        ):
            path = self.payload / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)

        api = self._make_git_backed_api(upstream)
        new_index = {"schema": 1, "releases": {}, "current": comp_id, "previous": None}
        created = store.commit(api, expected, self.payload, new_index)

        self.assertEqual(self._git(upstream, "rev-parse", f"refs/heads/{store.BRANCH}"), created)
        self.assertEqual(self._git(upstream, "rev-parse", f"{created}^"), expected)
        self.assertEqual(self._git(upstream, "cat-file", "-p", f"{created}:objects/{0:064x}/0000.part"),
                         "chunk-bytes")
        self.assertEqual(self._git(upstream, "cat-file", "-p", f"{created}:objects/{new_obj}/0000.part"),
                         "part-zero")
        self.assertEqual(self._git(upstream, "cat-file", "-p", f"{created}:compositions/{comp_id}/manifest.json"),
                         "{}")
        self.assertEqual(self._git(upstream, "cat-file", "-p", f"{created}:releases/0.8.0/record.json"), "{}")
        self.assertEqual(json.loads(self._git(upstream, "cat-file", "-p", f"{created}:index.json")), new_index)
        api.call.assert_not_called()

    def test_bootstrap_commit_creates_parentless_branch_and_rejects_concurrent_creation(self):
        upstream = self._init_upstream_repo("bootstrap.git")
        for rel, content in (
            (f"objects/{'e' * 64}/0000.part", b"chunk"),
            (f"compositions/{'9' * 64}/manifest.json", b"{}"),
        ):
            path = self.payload / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)

        api = self._make_git_backed_api(upstream)
        created = store.commit(api, None, self.payload, {"schema": 1})
        self.assertEqual(self._git(upstream, "rev-parse", f"refs/heads/{store.BRANCH}"), created)
        self.assertEqual(self._git(upstream, "rev-list", "--parents", "-n", "1", created).split(), [created])

        # Attempting a second bootstrap push against an already-existing branch must fail closed via CAS.
        api.tip = mock.Mock(return_value=None)
        with self.assertRaisesRegex(ValueError, "Git snapshot push failed"):
            api.push_commit(None, {"index.json": b'{"schema":1}'})
        self.assertEqual(self._git(upstream, "rev-parse", f"refs/heads/{store.BRANCH}"), created)

    def test_concurrent_branch_advance_before_push_is_rejected_atomically(self):
        upstream = self._init_upstream_repo("race.git")
        first = self._seed_branch(upstream, {"index.json": b'{"schema":1}'})
        # Pre-create a rival commit in upstream so we can atomically advance the ref before push.
        rival_blob = self._git(upstream, "hash-object", "-w", "--stdin",
                               input_bytes=b'{"schema":1,"other":true}')
        rival_tree = self._git(upstream, "mktree",
                               input_bytes=f"100644 blob {rival_blob}\tindex.json\n".encode("utf-8"))
        rival_commit = self._git(upstream, "commit-tree", rival_tree, "-p", first, "-m", "Rival advance")
        api = self._make_git_backed_api(upstream)

        real_run = store.subprocess.run
        triggered = {"done": False}

        def advance_before_push(args, **kwargs):
            if len(args) >= 2 and args[0] == "git" and args[1] == "push" and not triggered["done"]:
                triggered["done"] = True
                real_run(["git", "update-ref", f"refs/heads/{store.BRANCH}", rival_commit],
                         cwd=upstream, check=True)
            return real_run(args, **kwargs)

        api.tip = mock.Mock(return_value=first)
        with mock.patch.object(store.subprocess, "run", side_effect=advance_before_push), \
             self.assertRaisesRegex(ValueError, "Git snapshot push failed"):
            api.push_commit(first, {"index.json": b'{"schema":1,"mine":true}'})
        self.assertEqual(self._git(upstream, "rev-parse", f"refs/heads/{store.BRANCH}"), rival_commit)

    def test_commit_rejects_file_and_directory_collisions_in_all_directions(self):
        # 1. Expected tree has directory `objects/`; new payload tries to write blob `objects`.
        up_dir = self._init_upstream_repo("collide-dir.git")
        tip_dir = self._seed_branch(up_dir, {f"objects/{'a' * 64}/0000.part": b"chunk", "index.json": b"{}"})
        api_dir = self._make_git_backed_api(up_dir)
        with self.assertRaisesRegex(ValueError, "conflicting file and directory paths"):
            api_dir.push_commit(tip_dir, {"objects/extra": b"x", "objects/extra/nested": b"y", "index.json": b"{}"})
        self.assertEqual(self._git(up_dir, "rev-parse", f"refs/heads/{store.BRANCH}"), tip_dir)

        # 2. Expected tree has blob at `objects`; new payload tries to add `objects/<sha>/0000.part`.
        up_blob = self._init_upstream_repo("collide-blob.git")
        tip_blob = self._seed_branch(up_blob, {"objects": b"not-a-dir", "index.json": b"{}"})
        api_blob = self._make_git_backed_api(up_blob)
        obj_path = self.payload / "objects" / ("e" * 64) / "0000.part"
        obj_path.parent.mkdir(parents=True, exist_ok=True)
        obj_path.write_bytes(b"chunk")
        with self.assertRaisesRegex(ValueError, "conflicting file and directory paths"):
            store.commit(api_blob, tip_blob, self.payload, {"schema": 1})
        self.assertEqual(self._git(up_blob, "rev-parse", f"refs/heads/{store.BRANCH}"), tip_blob)

        # 3. Expected tree has nested file `objects/<sha>/0000.part`; new payload tries to write file `objects/<sha>`.
        up_nested = self._init_upstream_repo("collide-nested.git")
        tip_nested = self._seed_branch(up_nested, {f"objects/{'e' * 64}/0000.part": b"chunk", "index.json": b"{}"})
        api_nested = self._make_git_backed_api(up_nested)
        with self.assertRaisesRegex(ValueError, "conflicting file and directory paths"):
            api_nested.push_commit(tip_nested, {f"objects/{'e' * 64}": b"overwrite-dir", "index.json": b"{}"})
        self.assertEqual(self._git(up_nested, "rev-parse", f"refs/heads/{store.BRANCH}"), tip_nested)

    def test_immutable_storage_entry_checks_reject_mutation_and_skip_identical_bytes(self):
        upstream = self._init_upstream_repo("immutable.git")
        obj_rel = f"objects/{'e' * 64}/0000.part"
        expected = self._seed_branch(upstream, {obj_rel: b"original", "index.json": b'{"schema":1}'})
        obj_path = self.payload / obj_rel
        obj_path.parent.mkdir(parents=True, exist_ok=True)
        obj_path.write_bytes(b"mutated")
        api = self._make_git_backed_api(upstream)
        with self.assertRaisesRegex(ValueError, "immutable storage entry would change"):
            store.commit(api, expected, self.payload, {"schema": 1})
        self.assertEqual(self._git(upstream, "rev-parse", f"refs/heads/{store.BRANCH}"), expected)

        # Identical bytes are skipped cleanly and index.json still updates.
        obj_path.write_bytes(b"original")
        created = store.commit(api, expected, self.payload, {"schema": 1, "current": None})
        self.assertEqual(self._git(upstream, "rev-parse", f"refs/heads/{store.BRANCH}"), created)
        self.assertEqual(self._git(upstream, "cat-file", "-p", f"{created}:{obj_rel}"), "original")

    def test_git_push_failure_redacts_tokens_and_basic_auth_header(self):
        token = "ghs_ExampleSecretTokenValue123456"
        basic = base64.b64encode(f"x-access-token:{token}".encode("utf-8")).decode("ascii")
        api = store.GitHub()
        api.tip = mock.Mock(return_value="a" * 40)
        stderr = f"fatal: unable to access https://github.com/jwmcglynn/donner.git\nAuthorization: Basic {basic} {token}\n".encode()
        real_run = store.subprocess.run

        def fail_fetch(args, **kwargs):
            if len(args) >= 2 and args[0] == "git" and args[1] == "fetch":
                self.assertNotIn(token, " ".join(args))
                self.assertNotIn(basic, " ".join(args))
                self.assertEqual(kwargs["env"].get("GIT_CONFIG_COUNT"), "2")
                self.assertEqual(kwargs["env"].get("GIT_CONFIG_KEY_0"), "pack.window")
                self.assertEqual(kwargs["env"].get("GIT_CONFIG_VALUE_0"), "0")
                self.assertEqual(kwargs["env"].get("GIT_CONFIG_KEY_1"), "http.https://github.com/.extraheader")
                return subprocess.CompletedProcess(args, 128, stdout=b"", stderr=stderr)
            return real_run(args, **kwargs)

        with mock.patch.dict(os.environ, {"GH_TOKEN": token}, clear=False), \
             mock.patch.object(store.subprocess, "run", side_effect=fail_fetch), \
             self.assertRaisesRegex(ValueError, "Git snapshot fetch failed") as caught:
            api.push_commit("a" * 40, {"index.json": b'{"schema":1}'})
        message = str(caught.exception)
        self.assertNotIn(token, message)
        self.assertNotIn(basic, message)
        self.assertNotIn("\n", message)
        self.assertIn("[REDACTED]", message)

    def test_github_rejects_untrusted_remote_urls(self):
        with self.assertRaisesRegex(ValueError, "invalid snapshot remote URL"):
            store.GitHub(remote_url="https://evil.example/donner.git")
        with self.assertRaisesRegex(ValueError, "invalid snapshot remote URL"):
            store.GitHub(remote_url="ssh://github.com/jwmcglynn/donner.git")

    def test_push_commit_writes_tree_and_pushes_without_lazy_fetching_unchanged_blobs(self):
        env, _ = store._git_env("file:///tmp/example.git")
        self.assertEqual(env.get("GIT_NO_LAZY_FETCH"), "1")

        upstream = self._init_upstream_repo("no-lazy-fetch.git")
        digest_a = "a" * 64
        digest_b = "b" * 64
        initial_index = (
            b'{"schema":1,"current":"' + b"1" * 64 + b'","pad":"' + b"x" * 5000 + b'"}'
        )
        updated_index = (
            b'{"schema":1,"current":"' + b"2" * 64 + b'","pad":"' + b"y" * 5000 + b'"}'
        )
        expected = self._seed_branch(upstream, {
            "index.json": initial_index,
            f"objects/{digest_a}/0000.part": b"unchanged-part-zero",
            f"objects/{digest_a}/0001.part": b"unchanged-part-one",
        })
        api = self._make_git_backed_api(upstream)
        real_run = store.subprocess.run
        thin_pack_checked = False

        def enforce_no_lazy_fetch(args, **kwargs):
            nonlocal thin_pack_checked
            child_env = dict(os.environ if kwargs.get("env") is None else kwargs["env"])
            if len(args) >= 2 and args[0] == "git" and args[1] != "fetch":
                child_env["GIT_NO_LAZY_FETCH"] = "1"
            kwargs["env"] = child_env
            if len(args) >= 2 and args[0] == "git" and args[1] == "push":
                commit_sha = args[-1].split(":", 1)[0]
                # git-remote-https ignores --no-thin and generates a --thin pack against expected.
                pack = real_run(
                    ["git", "pack-objects", "--stdout", "--thin"],
                    cwd=kwargs["cwd"],
                    env=child_env,
                    input=f"{commit_sha}\n^{expected}\n".encode("utf-8"),
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    check=False,
                )
                self.assertEqual(
                    pack.returncode,
                    0,
                    f"thin pack-objects attempted lazy fetch: {pack.stderr.decode('utf-8', errors='replace')}",
                )
                thin_pack_checked = True
            return real_run(args, **kwargs)

        with mock.patch.object(store.subprocess, "run", side_effect=enforce_no_lazy_fetch):
            created = api.push_commit(expected, {
                "index.json": updated_index,
                f"objects/{digest_a}/0002.part": b"new-sibling-part",
                f"objects/{digest_b}/0000.part": b"new-object-part",
            })
            self.assertTrue(thin_pack_checked)
            thin_pack_checked = False
            expected = created
            activated = api.push_commit(expected, {
                "index.json": b'{"schema":1,"current":"' + b"3" * 64 + b'","pad":"' + b"z" * 5000 + b'"}',
            })
            self.assertTrue(thin_pack_checked)

        self.assertEqual(self._git(upstream, "rev-parse", f"refs/heads/{store.BRANCH}"), activated)
        self.assertEqual(
            self._git(upstream, "cat-file", "-p", f"{activated}:objects/{digest_a}/0000.part"),
            "unchanged-part-zero",
        )
        self.assertEqual(
            self._git(upstream, "cat-file", "-p", f"{activated}:objects/{digest_a}/0002.part"),
            "new-sibling-part",
        )
        self.assertEqual(
            self._git(upstream, "cat-file", "-p", f"{activated}:objects/{digest_b}/0000.part"),
            "new-object-part",
        )

    def test_commit_retries_stale_rest_tip_after_push_and_rejects_unexpected_tip(self):
        expected = "a" * 40
        created = "b" * 40
        unexpected = "c" * 40
        payload = self.root / "tip-confirm-payload"
        payload.mkdir()
        state = {"schema": 1, "current": "1" * 64, "previous": None, "releases": {}}

        api = mock.Mock()
        api.tip.side_effect = [expected, expected, expected, created]
        api.push_commit.return_value = created
        with mock.patch.object(store.time, "sleep") as sleep:
            self.assertEqual(store.commit(api, expected, payload, state), created)
        self.assertEqual(sleep.call_args_list, [mock.call(1.0), mock.call(2.0)])

        api_bootstrap = mock.Mock()
        api_bootstrap.tip.side_effect = [None, None, created]
        api_bootstrap.push_commit.return_value = created
        with mock.patch.object(store.time, "sleep") as sleep:
            self.assertEqual(store.commit(api_bootstrap, None, payload, state), created)
        self.assertEqual(sleep.call_args_list, [mock.call(1.0)])

        api_exhausted = mock.Mock()
        api_exhausted.tip.side_effect = [expected] * (store.TIP_CONFIRM_ATTEMPTS + 1)
        api_exhausted.push_commit.return_value = created
        with mock.patch.object(store.time, "sleep") as sleep, \
             self.assertRaisesRegex(ValueError, "snapshot activation is unconfirmed"):
            store.commit(api_exhausted, expected, payload, state)
        self.assertEqual(sleep.call_count, store.TIP_CONFIRM_ATTEMPTS - 1)

        api_unexpected = mock.Mock()
        api_unexpected.tip.side_effect = [expected, unexpected]
        api_unexpected.push_commit.return_value = created
        with mock.patch.object(store.time, "sleep") as sleep, \
             self.assertRaisesRegex(ValueError, "snapshot activation is unconfirmed"):
            store.commit(api_unexpected, expected, payload, state)
        sleep.assert_not_called()


if __name__ == "__main__":
    unittest.main()
