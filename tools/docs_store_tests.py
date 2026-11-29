"""Immutable storage, corrupted chunk and concurrent-activation negative controls."""
import copy
import io
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from tools import docs_site as site
from tools import docs_store as store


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
        endpoint = ["gh", "api", "repos/jwmcglynn/donner/git/ref/heads/docs-snapshots"]
        self.assertEqual(calls, [endpoint, ["gh", "api", "rate_limit"], endpoint])

    def test_actual_subprocess_timeout_becomes_an_unknown_outcome(self):
        import subprocess
        with mock.patch.object(store.subprocess, "run", side_effect=subprocess.TimeoutExpired("gh", 180)), \
             self.assertRaisesRegex(ValueError, "outcome is unknown"):
            store.GitHub().call("repos/jwmcglynn/donner/pages/deployments", "POST", {"artifact_id": 1})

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
            store.GitHub().call("repos/jwmcglynn/donner/git/trees", "POST", {"secret": "private input"})
        detail = str(raised.exception)
        self.assertIn("POST repos/jwmcglynn/donner/git/trees", detail)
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
            store.GitHub().call("repos/jwmcglynn/donner/git/trees", "POST")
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
        context = {"GITHUB_REPOSITORY": "jwmcglynn/donner", "GITHUB_REF": "refs/heads/main",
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

    def _make_tree_api(self, expected, *, root_tree_listing=None, subtrees=None,
                       subtree_error=None):
        """Build a fake GitHub API that records all git-database calls."""
        subtrees = dict(subtrees or {})
        tip_state = {"sha": expected}
        calls = []
        tree_posts = []
        tree_gets = []
        counter = {"blob": 0, "tree": 0}
        commit_sha = "c" * 40
        root_tree_sha = "1" * 40

        def next_sha(prefix, kind):
            counter[kind] += 1
            return f"{prefix}{counter[kind]:039x}"

        def get_tree(endpoint):
            tree_gets.append(endpoint)
            ref = endpoint.split("/git/trees/", 1)[1]
            if ref == root_tree_sha:
                return root_tree_listing if root_tree_listing is not None else {
                    "sha": root_tree_sha, "truncated": False, "tree": []}
            if subtree_error is not None:
                raise subtree_error
            if ref in subtrees:
                return {"sha": subtrees[ref], "truncated": False, "tree": []}
            raise ValueError(f"GitHub request failed: GET {endpoint}; HTTP 404 (404)")

        def post_tree(data):
            sha = next_sha("d", "tree")
            tree_posts.append((sha, copy.deepcopy(data)))
            return {"sha": sha}

        def update_ref(data):
            tip_state["sha"] = data["sha"]
            return {"object": {"sha": data["sha"]}}

        routes = {
            ("POST", store.REPO + "/git/blobs"): lambda _ep, _d: {"sha": next_sha("b", "blob")},
            ("POST", store.REPO + "/git/trees"): lambda _ep, data: post_tree(data),
            ("POST", store.REPO + "/git/commits"): lambda _ep, _d: {"sha": commit_sha},
            ("PATCH", store.REPO + "/git/refs/heads/" + store.BRANCH): lambda _ep, d: update_ref(d),
            ("POST", store.REPO + "/git/refs"): lambda _ep, d: update_ref(d),
        }
        if expected:
            routes[("GET", store.REPO + "/git/commits/" + expected)] = (
                lambda _ep, _d: {"tree": {"sha": root_tree_sha}})

        def api_call(endpoint, method="GET", data=None, raw=False, maximum=store.MAX_CONTROL):
            calls.append((method, endpoint, copy.deepcopy(data)))
            handler = routes.get((method, endpoint))
            if handler is not None:
                return handler(endpoint, data)
            if method == "GET" and endpoint.startswith(store.REPO + "/git/trees/"):
                return get_tree(endpoint)
            raise AssertionError(f"unexpected API call: {method} {endpoint}")

        api = mock.Mock()
        api.tip.side_effect = lambda: tip_state["sha"]
        api.file.side_effect = ValueError("GitHub request failed: GET contents; HTTP 404 (404)")
        api.call.side_effect = api_call
        return api, calls, tree_gets, tree_posts, root_tree_sha, commit_sha

    def test_commit_builds_incremental_single_segment_trees_for_nested_payloads(self):
        expected = "a" * 40
        existing_obj = "e" * 64
        new_obj = "f" * 64
        comp_id = "9" * 64
        for rel, content in (
            (f"objects/{existing_obj}/0001.part", b"part-one"),
            (f"objects/{new_obj}/0000.part", b"part-zero"),
            (f"compositions/{comp_id}/manifest.json", b"{}"),
            ("releases/0.8.0/record.json", b"{}"),
        ):
            path = self.payload / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)

        root_listing = {
            "sha": "1" * 40,
            "truncated": False,
            "tree": [
                {"path": "compositions", "type": "tree", "sha": "3" * 40},
                {"path": "index.json", "type": "blob", "sha": "8" * 40},
                {"path": "objects", "type": "tree", "sha": "2" * 40},
            ],
        }
        existing_subtrees = {f"{expected}:objects/{existing_obj}": "4" * 40}
        api, calls, tree_gets, tree_posts, root_tree_sha, commit_sha = self._make_tree_api(
            expected, root_tree_listing=root_listing, subtrees=existing_subtrees)

        result = store.commit(api, expected, self.payload, {"schema": 1})
        self.assertEqual(result, commit_sha)

        # Every POST /git/trees request must use only single-segment paths.
        self.assertGreaterEqual(len(tree_posts), 7)
        for _, post in tree_posts:
            for entry in post["tree"]:
                self.assertNotIn("/", entry["path"])

        # Top-level releases/ did not exist yet, so its children are not queried.
        self.assertNotIn(f"{store.REPO}/git/trees/{expected}:releases/0.8.0", tree_gets)

        # Existing objects/<existing_obj> subtree preserves its base_tree; new subtrees omit it.
        by_paths = {tuple(e["path"] for e in post["tree"]): (sha, post) for sha, post in tree_posts}
        existing_leaf_sha, existing_leaf_post = by_paths[("0001.part",)]
        new_leaf_sha, new_leaf_post = by_paths[("0000.part",)]
        comp_leaf_sha, comp_leaf_post = by_paths[("manifest.json",)]
        rel_leaf_sha, rel_leaf_post = by_paths[("record.json",)]
        self.assertEqual(existing_leaf_post.get("base_tree"), "4" * 40)
        self.assertNotIn("base_tree", new_leaf_post)
        self.assertNotIn("base_tree", comp_leaf_post)
        self.assertNotIn("base_tree", rel_leaf_post)

        # Existing top-level directories update against their existing tree SHAs and wire child SHAs.
        obj_sha, obj_post = by_paths[tuple(sorted([existing_obj, new_obj]))]
        self.assertEqual(obj_post.get("base_tree"), "2" * 40)
        self.assertTrue(all(e["mode"] == "040000" and e["type"] == "tree" for e in obj_post["tree"]))
        self.assertEqual({e["path"]: e["sha"] for e in obj_post["tree"]},
                         {existing_obj: existing_leaf_sha, new_obj: new_leaf_sha})

        comp_sha, comp_post = by_paths[(comp_id,)]
        self.assertEqual(comp_post.get("base_tree"), "3" * 40)
        self.assertEqual(comp_post["tree"][0]["sha"], comp_leaf_sha)

        rel_sha, rel_post = by_paths[("0.8.0",)]
        self.assertNotIn("base_tree", rel_post)
        self.assertEqual(rel_post["tree"][0]["sha"], rel_leaf_sha)

        # Final root tree updates against root_tree_sha with single-segment entries wired bottom-up.
        final_sha, final_post = tree_posts[-1]
        self.assertEqual(final_post.get("base_tree"), root_tree_sha)
        self.assertEqual([e["path"] for e in final_post["tree"]],
                         ["compositions", "index.json", "objects", "releases"])
        root_entries = {e["path"]: e["sha"] for e in final_post["tree"]}
        self.assertEqual(root_entries["objects"], obj_sha)
        self.assertEqual(root_entries["compositions"], comp_sha)
        self.assertEqual(root_entries["releases"], rel_sha)
        commit_calls = [data for method, ep, data in calls
                        if method == "POST" and ep == store.REPO + "/git/commits"]
        self.assertEqual(commit_calls[0]["tree"], final_sha)
        self.assertEqual(commit_calls[0]["parents"], [expected])

    def test_commit_fails_closed_on_non_404_subtree_lookup_error(self):
        expected = "a" * 40
        obj_path = self.payload / "objects" / ("e" * 64) / "0000.part"
        obj_path.parent.mkdir(parents=True, exist_ok=True)
        obj_path.write_bytes(b"chunk")
        root_listing = {
            "sha": "1" * 40,
            "truncated": False,
            "tree": [{"path": "objects", "type": "tree", "sha": "2" * 40}],
        }
        api, calls, _, tree_posts, _, _ = self._make_tree_api(
            expected,
            root_tree_listing=root_listing,
            subtree_error=ValueError("GitHub request failed: GET trees; HTTP 500"),
        )
        with self.assertRaisesRegex(ValueError, "HTTP 500"):
            store.commit(api, expected, self.payload, {"schema": 1})
        self.assertEqual(tree_posts, [])
        self.assertFalse(any(ep.endswith("/git/commits") and m == "POST" for m, ep, _ in calls))
        self.assertFalse(any("/git/refs" in ep for _, ep, _ in calls))

    def test_commit_fails_closed_on_truncated_root_tree_or_non_tree_collision(self):
        expected = "a" * 40
        obj_path = self.payload / "objects" / ("e" * 64) / "0000.part"
        obj_path.parent.mkdir(parents=True, exist_ok=True)
        obj_path.write_bytes(b"chunk")
        for label, listing in (
            ("truncated", {"sha": "1" * 40, "truncated": True, "tree": []}),
            ("missing-tree", {"sha": "1" * 40, "truncated": False}),
            ("blob-collision", {"sha": "1" * 40, "truncated": False,
                                "tree": [{"path": "objects", "type": "blob", "sha": "2" * 40}]}),
        ):
            with self.subTest(case=label):
                api, _, _, tree_posts, _, _ = self._make_tree_api(
                    expected, root_tree_listing=listing)
                with self.assertRaises(ValueError):
                    store.commit(api, expected, self.payload, {"schema": 1})
                self.assertEqual(tree_posts, [])

    def test_index_only_activation_commit_makes_no_get_tree_calls(self):
        expected = "a" * 40
        api, _, tree_gets, tree_posts, root_tree_sha, commit_sha = self._make_tree_api(expected)
        result = store.commit(api, expected, self.payload, {"schema": 1})
        self.assertEqual(result, commit_sha)
        self.assertEqual(tree_gets, [])
        self.assertEqual(len(tree_posts), 1)
        self.assertEqual(tree_posts[0][1]["base_tree"], root_tree_sha)
        self.assertEqual([e["path"] for e in tree_posts[0][1]["tree"]], ["index.json"])

    def test_bootstrap_commit_builds_nested_trees_without_base_tree_or_tree_reads(self):
        for rel, content in (
            (f"objects/{'e' * 64}/0000.part", b"chunk"),
            (f"compositions/{'9' * 64}/manifest.json", b"{}"),
        ):
            path = self.payload / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)

        api, calls, tree_gets, tree_posts, _, commit_sha = self._make_tree_api(None)
        result = store.commit(api, None, self.payload, {"schema": 1})
        self.assertEqual(result, commit_sha)
        self.assertEqual(tree_gets, [])
        self.assertFalse(any(m == "GET" and "/git/commits/" in ep for m, ep, _ in calls))
        self.assertGreaterEqual(len(tree_posts), 5)
        for _, post in tree_posts:
            self.assertNotIn("base_tree", post)
            for entry in post["tree"]:
                self.assertNotIn("/", entry["path"])
        commit_calls = [data for m, ep, data in calls
                        if m == "POST" and ep == store.REPO + "/git/commits"]
        self.assertEqual(commit_calls[0]["parents"], [])
        self.assertTrue(any(m == "POST" and ep == store.REPO + "/git/refs" for m, ep, _ in calls))


if __name__ == "__main__":
    unittest.main()
