"""Publication authority, exact-input binding and truthful failure/recovery regressions."""
import hashlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import tempfile
import unittest
from unittest import mock
import zipfile

from tools import docs_publish as publish
from tools import docs_site as site


class DocsPublishTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.record = {"manifest_sha256": "a" * 64, "workflow_commit": "b" * 40}
        self.prior = {"kind": "composition", "manifest_sha256": "c" * 64}
        self.api = mock.Mock()
        self.api.tip.return_value = "e" * 40
        self.api.call.return_value = {"status": "succeed"}
        execution = mock.patch.dict(os.environ, {
            "GITHUB_SHA": "b" * 40, "GITHUB_RUN_ID": "123", "GITHUB_RUN_ATTEMPT": "1"})
        execution.start()
        self.addCleanup(execution.stop)

    def test_the_site_address_follows_the_repository_name(self):
        for name in ("donner", "donner-svg"):
            with self.subTest(name=name), \
                 mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/" + name):
                fresh = runpy.run_path(publish.__file__)
                self.assertEqual(fresh["SITE_URL"], "https://jwmcglynn.github.io/" + name + "/")

    def test_another_repository_with_our_name_is_refused_everywhere(self):
        other = {"id": 1, "full_name": "jwmcglynn/donner-svg"}
        ours = {"id": 161747980, "full_name": "jwmcglynn/donner-svg"}
        manual = {"id": 123, "run_attempt": 1, "path": publish.WORKFLOW,
                  "event": "workflow_dispatch", "head_branch": "main", "head_sha": "a" * 40,
                  "status": "completed", "conclusion": "success", "repository": other}
        automatic = {**manual, "event": "workflow_run"}
        source = {"source_commit": "a" * 40, "run_id": 123, "attempt": 1}
        record = {"run_id": 123, "attempt": 1, "workflow_commit": "a" * 40}

        def refused(run, reason, call):
            with mock.patch.object(publish, "github_json", return_value=run), \
                 self.assertRaisesRegex(ValueError, reason):
                call()

        refused(manual, "not a successful trusted-main manual attempt",
                lambda: publish.fetch_composition("123/1", "b" * 64, self.root))
        with mock.patch.dict(os.environ, {"GITHUB_RUN_ATTEMPT": "2"}):
            refused(automatic, "not a completed trusted automatic run",
                    lambda: publish._pending_origins(record))
        with mock.patch.object(publish.pages_artifact, "verify_source_run"):
            refused({**automatic, "repository": ours, "head_repository": other},
                    "retained automatic source repository differs",
                    lambda: publish._verify_retained_auto_source(source))
        for repository, trusted in ((ours, True), (other, False)):
            self.assertIs(publish._trusted_auto_run_attempt(
                {**automatic, "repository": repository}, 123, 1, "a" * 40,
                require_in_progress=False), trusted)

    def test_attestation_failures_keep_bounded_redacted_diagnostics(self):
        tokens = {"GH_TOKEN": "example-gh-secret", "GITHUB_TOKEN": "example-github-secret",
                  "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "example-oidc-secret"}
        diagnostic = ("verification rejected " + " ".join(tokens.values()) +
                      "\n::error::untrusted response " + "x" * 6000).encode()
        error = publish.subprocess.CalledProcessError(7, ["gh", "attestation", "verify"],
                                                     stderr=diagnostic)
        bundle = self.root / "bundle.json"
        bundle.write_text("{}")
        calls = {
            "online": lambda: publish.attestation(self.root / "subject", publish.WORKFLOW,
                              "b" * 40, self.root / "online.json"),
            "bundle": lambda: publish._bundle_attestation(self.root / "subject", bundle,
                              "b" * 40, self.root / "bundle-proof.json"),
            "retained": lambda: publish._offline_attestation(self.root / "subject",
                site.canonical([{"attestation": {"bundle": {}}}]), "b" * 40, self.root),
        }
        for name, call in calls.items():
            with self.subTest(name=name), mock.patch.dict(os.environ, tokens), \
                 mock.patch.object(publish.subprocess, "run", side_effect=error):
                with self.assertRaisesRegex(ValueError, "attestation verification failed.*exit 7") as caught:
                    call()
                message = str(caught.exception)
                self.assertIn("verification rejected", message)
                self.assertIn("[REDACTED]", message)
                self.assertNotIn("\n", message)
                self.assertLess(len(message), 5000)
                for token in tokens.values():
                    self.assertNotIn(token, message)

    def test_different_failures_for_the_two_names_are_both_reported(self):
        errors = [publish.subprocess.CalledProcessError(7, ["gh"], stderr=reason + b"x" * 6000)
                  for reason in (b"first reason ", b"second reason ")]
        with mock.patch.object(publish.subprocess, "run", side_effect=errors), \
             self.assertRaisesRegex(ValueError, "first reason .*second reason ") as caught:
            publish.attestation(self.root / "subject", publish.WORKFLOW,
                                "b" * 40, self.root / "both.json")
        self.assertLess(len(str(caught.exception)), 5000)

    def test_attestation_diagnostic_redacts_overlapping_tokens_longest_first(self):
        tokens = {"GH_TOKEN": "example-token", "GITHUB_TOKEN": "example-token-extended",
                  "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "example-token-extended-longest"}
        error = publish.subprocess.CalledProcessError(7, ["gh"],
            stderr=" ".join(tokens.values()).encode())
        with mock.patch.dict(os.environ, tokens), \
             mock.patch.object(publish.subprocess, "run", side_effect=error), \
             self.assertRaises(ValueError) as caught:
            publish.attestation(self.root / "subject", publish.WORKFLOW,
                                "b" * 40, self.root / "overlap.json")
        self.assertTrue(str(caught.exception).endswith(json.dumps("[REDACTED] [REDACTED] [REDACTED]")))

    def test_attestation_diagnostics_neutralize_legacy_actions_commands(self):
        diagnostic = "certificate error ##[error]text ##[add-mask]value ##[stop-commands]marker"
        error = publish.subprocess.CalledProcessError(7, ["gh"], stderr=diagnostic.encode())
        with mock.patch.object(publish.subprocess, "run", side_effect=error), \
             self.assertRaises(ValueError) as caught:
            publish.attestation(self.root / "subject", publish.WORKFLOW,
                                "b" * 40, self.root / "legacy.json")
        message = str(caught.exception)
        self.assertNotIn("##[", message)
        self.assertEqual(json.loads(message.split(": ", 1)[1]), diagnostic)

    def test_request_cannot_override_workflow_context_or_smuggle_extra_fields(self):
        request = {"composition_run": "123/1", "composition_sha256": "a" * 64, "prior_composition": "b" * 64, "bootstrap": None}
        with mock.patch.dict(os.environ, {"DOCS_REQUEST": json.dumps(request)}):
            self.assertEqual(publish.workflow_request("publish"), request)
        for key, value in (("GH_TOKEN", "secret"), ("source_commit", "c" * 40)):
            with mock.patch.dict(os.environ, {"DOCS_REQUEST": json.dumps({**request, key: value})}), self.assertRaisesRegex(ValueError, "unexpected"):
                publish.workflow_request("publish")

    def test_context_requires_exact_repository_manual_main(self):
        good = {"GITHUB_REPOSITORY_ID": "161747980", "GITHUB_REF": "refs/heads/main",
                "GITHUB_EVENT_NAME": "workflow_dispatch"}
        for name in ("jwmcglynn/donner", "jwmcglynn/donner-svg"):
            with mock.patch.dict(os.environ, {**good, "GITHUB_REPOSITORY": name}):
                publish.workflow_context()
        for key, value in (("GITHUB_REF", "refs/heads/feature"), ("GITHUB_EVENT_NAME", "push"),
                           ("GITHUB_REPOSITORY_ID", "1"), ("GITHUB_REPOSITORY_ID", "")):
            with mock.patch.dict(os.environ, {**good, key: value}), self.assertRaisesRegex(ValueError, "trusted-main"):
                publish.workflow_context()

    def approval(self):
        return {"recovery_archive_sha256": "a" * 64, "observed_index_sha256": "b" * 64,
                "approve_initial_release_recovery": True}

    def test_bootstrap_requires_exact_digests_and_literal_approval(self):
        good = self.approval()
        publish.validate_bootstrap(good)
        for change in ({"approve_initial_release_recovery": False},
                       {"approve_initial_release_recovery": "true"},
                       {"recovery_archive_sha256": "latest"}, {"observed_index_sha256": ""},
                       {"extra": "unreviewed"}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                publish.validate_bootstrap({**good, **change})

    def test_standalone_composition_does_not_read_or_replace_an_existing_store(self):
        from tools import docs_fixture
        inputs = self.root / "inputs"
        inputs.mkdir()
        source = docs_fixture.source(inputs, "release")
        work = self.root / "standalone"

        def release_source(reference, digest, output):
            (output / "release-candidate.json").write_text("{}")
            (output / "record-attestation.json").write_text("[]")
            return source

        with mock.patch.object(publish, "release_source", side_effect=release_source), \
             mock.patch.object(publish, "main_source", return_value=source):
            publish.prepare(work, "1/1", "2/1", "a" * 64, None, self.api)
        selected = site.read_json(work / "payload/selection.json")
        self.assertIsNone(selected["base_snapshot_commit"])
        self.assertIsNone(selected["previous_composition"])
        self.assertIsNone(selected["bootstrap"])
        self.assertEqual(set(selected["releases"]), {"0.8.0"})
        self.assertEqual(selected["source_inputs"], {"main": source[1], "0.8.0": source[1]})
        self.assertEqual(site.verify_site(work / "site")["manifest_sha256"],
                         site.digest((work / "site/_docs/versions.json").read_bytes()))
        self.assertEqual(self.api.mock_calls, [])

    def test_standalone_composition_still_cannot_publish_over_an_existing_store(self):
        record = {**self.record, "base_snapshot_commit": None, "previous_composition": None}
        with self.assertRaisesRegex(ValueError, "snapshot branch advanced"):
            publish._preflight_record(record, None, self.root / "blocked", self.api)
        self.api.file.assert_not_called()
        self.api.call.assert_not_called()

    def test_bound_composition_still_requires_bootstrap_for_an_unactivated_seed(self):
        state = {"schema": 1, "releases": {"0.8.0": {}}, "current": None, "previous": None}
        self.api.file.return_value = site.canonical(state)
        with mock.patch.object(publish, "release_source") as release, \
             mock.patch.object(publish, "main_source") as main, \
             self.assertRaisesRegex(ValueError, "unactivated seed"):
            publish.prepare(self.root / "bound", "1/1", "2/1", "a" * 64,
                            "e" * 40, self.api)
        release.assert_not_called()
        main.assert_not_called()
        self.api.call.assert_not_called()

    def test_seed_is_only_allowed_before_the_snapshot_branch_exists(self):
        with mock.patch.object(publish, "fetch_composition") as fetch, self.assertRaisesRegex(ValueError, "before the snapshot"):
            publish.seed_recovery("1/1", "c" * 64, self.approval(), self.root / "seed", self.api)
        fetch.assert_not_called()
        self.api.call.assert_not_called()

    def test_preflight_branch_advance_and_prior_mismatch_block_before_publication(self):
        record = {**self.record, "base_snapshot_commit": "a" * 40, "previous_composition": "d" * 64}
        with mock.patch.object(publish, "fetch_composition", return_value=record), \
             mock.patch.object(publish.store, "index", return_value={"current": "e" * 64}), \
             mock.patch.object(publish, "deploy") as deploy, self.assertRaisesRegex(ValueError, "prior composition"):
            publish.preflight("1/1", "f" * 64, "d" * 64, self.root / "preflight", mock.Mock())
        deploy.assert_not_called()

    def test_preflight_requires_a_durable_previous_site_before_writes(self):
        record = {**self.record, "base_snapshot_commit": None, "previous_composition": None}
        with mock.patch.object(publish, "fetch_composition", return_value=record), \
             mock.patch.object(publish.store, "index", return_value={"current": None}), \
             self.assertRaisesRegex(ValueError, "bootstrap"):
            publish.preflight("1/1", "f" * 64, None, self.root / "preflight", mock.Mock())

    def test_recovery_reports_unchanged_when_old_site_is_still_live(self):
        self.api.call.return_value = {"status": "deployment_failed"}
        with mock.patch.object(publish, "_live_identity", return_value=True), mock.patch.object(publish, "deploy") as deploy:
            result = publish._recover(self.record, self.prior, 7, self.api, "POST lost response", "e" * 40, "91")
        self.assertEqual(result["status"], "unchanged")
        deploy.assert_not_called()

    def test_recovery_restores_only_known_candidate_with_verified_prior(self):
        with mock.patch.object(publish, "_live_identity", side_effect=[False, True]), \
             mock.patch.object(publish, "live_marker", return_value={"manifest_sha256": "a" * 64}), \
             mock.patch.object(publish, "deploy", return_value="deployment-9") as deploy:
            result = publish._recover(self.record, self.prior, 7, self.api, "health check failed", "e" * 40, "91")
        self.assertEqual(result["status"], "restored")
        self.assertEqual(deploy.call_args.args[0], 7)

    def test_unknown_live_identity_stops_without_a_second_pages_post(self):
        for live in (None, {"manifest_sha256": "d" * 64}):
            with mock.patch.object(publish, "_live_identity", return_value=False), \
                 mock.patch.object(publish, "live_marker", return_value=live), mock.patch.object(publish, "deploy") as deploy:
                result = publish._recover(self.record, self.prior, 7, self.api, "ambiguous", "e" * 40, "91")
            self.assertEqual(result["status"], "recovery-required")
            deploy.assert_not_called()

    def test_failed_restoration_cannot_be_reported_as_success(self):
        with mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "live_marker", return_value={"manifest_sha256": "a" * 64}), \
             mock.patch.object(publish, "deploy", side_effect=ValueError("restore rejected")):
            result = publish._recover(self.record, self.prior, 7, self.api, "candidate unhealthy", "e" * 40, "91")
        self.assertEqual(result["status"], "recovery-required")
        self.assertIn("restore rejected", result["recovery_error"])

    def test_network_failure_during_reconciliation_keeps_truthful_recovery_state(self):
        with mock.patch.object(publish, "_live_identity", side_effect=OSError("offline")):
            result = publish._recover(self.record, self.prior, 7, self.api, "POST timed out", "e" * 40, "91")
        self.assertEqual(result["status"], "recovery-required")

    def test_uploaded_recovery_artifact_cannot_come_from_another_run(self):
        meta = {"expired": False, "name": "docs-rollback-1", "workflow_run": {"id": 9, "head_sha": "a" * 40}}
        with mock.patch.dict(os.environ, {"GITHUB_RUN_ID": "8", "GITHUB_SHA": "a" * 40, "GITHUB_RUN_ATTEMPT": "1"}), \
             mock.patch.object(publish, "github_json", return_value=meta), \
             mock.patch.object(publish, "download") as download, self.assertRaisesRegex(ValueError, "not from this trusted run"):
            publish._verified_previous(7, {}, self.root)
        download.assert_not_called()

    def test_manual_composition_cannot_be_a_push_pr_or_failed_run(self):
        good = {"id": 123, "run_attempt": 1, "repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"},
                "path": publish.WORKFLOW, "event": "workflow_dispatch", "head_branch": "main",
                "head_sha": "a" * 40, "status": "completed", "conclusion": "success"}
        for change in ({"event": "push"}, {"event": "pull_request"}, {"head_branch": "feature"}, {"conclusion": "failure"}):
            with mock.patch.object(publish, "github_json", return_value={**good, **change}), \
                 self.assertRaisesRegex(ValueError, "successful trusted-main"):
                publish.fetch_composition("123/1", "b" * 64, self.root)

    def test_manual_composition_is_accepted_under_either_name_of_the_repository(self):
        for name in ("jwmcglynn/donner", "jwmcglynn/donner-svg"):
            work = self.root / name.replace("/", "-")
            payload = work / "payload"
            payload.mkdir(parents=True)
            (payload / "part").write_bytes(b"site")
            record = {"run_id": 123, "attempt": 1, "workflow_commit": "a" * 40,
                      "payload_files": publish.site.inventory(payload, publish.store.CHUNK)}
            (payload / "composition.json").write_text(json.dumps(record))
            run = {"id": 123, "run_attempt": 1, "repository": {"id": 161747980, "full_name": name},
                   "path": publish.WORKFLOW, "event": "workflow_dispatch", "head_branch": "main",
                   "head_sha": "a" * 40, "status": "completed", "conclusion": "success"}
            artifacts = {"artifacts": [{"id": 7, "name": "docs-site-payload-1", "expired": False,
                                        "digest": "sha256:" + "c" * 64}]}
            expected = publish.bcr_source.digest(payload / "composition.json")
            with self.subTest(name=name), \
                 mock.patch.object(publish, "github_json", side_effect=[run, artifacts]), \
                 mock.patch.object(publish.candidate, "_download_checked"), \
                 mock.patch.object(publish, "_extract_payload"), \
                 mock.patch.object(publish, "attestation") as attestation, \
                 mock.patch.object(publish, "_fetch_pages") as pages:
                self.assertEqual(publish.fetch_composition("123/1", expected, work), record)
                attestation.assert_called_once_with(
                    payload / "composition.json", publish.WORKFLOW, "a" * 40,
                    work / "composition-attestation.json")
                pages.assert_called_once_with(record, work)

    def test_unrelated_branch_advance_blocks_automatic_restoration(self):
        self.api.tip.return_value = "f" * 40
        with mock.patch.object(publish, "deploy") as deploy:
            result = publish._recover(self.record, self.prior, 7, self.api, "activation failed", "e" * 40, "91")
        self.assertEqual(result["status"], "recovery-required")
        deploy.assert_not_called()
        self.api.call.assert_not_called()

    def test_lost_post_identity_and_inflight_request_do_not_race_a_rollback(self):
        for deployment, state in ((None, "succeed"), ("91", "building")):
            self.api.call.return_value = {"status": state}
            with mock.patch.object(publish, "_live_identity", return_value=False), \
                 mock.patch.object(publish, "live_marker", return_value={"manifest_sha256": "a" * 64}), \
                 mock.patch.object(publish, "deploy") as deploy:
                result = publish._recover(self.record, self.prior, 7, self.api, "POST failed", "e" * 40, deployment)
            self.assertEqual(result["status"], "recovery-required")
            deploy.assert_not_called()

    def test_inflight_timeout_is_not_unchanged_even_if_old_site_is_visible(self):
        self.api.call.return_value = {"status": "building"}
        with mock.patch.object(publish, "_live_identity", return_value=True), mock.patch.object(publish, "deploy") as deploy:
            result = publish._recover(self.record, self.prior, 7, self.api, "timeout", "e" * 40, "91")
        self.assertEqual(result["status"], "recovery-required")
        deploy.assert_not_called()

    def test_reused_sha_status_cannot_authorize_recovery_of_an_inflight_candidate(self):
        self.api.call.return_value = {"status": "succeed"}
        with mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "live_marker", return_value={"manifest_sha256": "a" * 64}), \
             mock.patch.object(publish, "_wait_for_live"), \
             mock.patch.object(publish, "deploy") as deploy:
            result = publish._recover(self.record, self.prior, 7, self.api, "unhealthy candidate",
                                      "e" * 40, self.record["workflow_commit"])
        self.assertEqual(result["status"], "recovery-required")
        self.assertIn("not bound to the current artifact request", result["recovery_error"])
        deploy.assert_not_called()

    def test_sha_pages_handle_accepts_only_the_exact_live_candidate_identity(self):
        execution_commit = "c" * 40
        candidate_identity = {
            "kind": "composition",
            "marker": {"schema": 1, "manifest_sha256": "a" * 64,
                       "files": {"index.html": "d" * 64}},
        }

        def live_identity(identity):
            return identity == candidate_identity

        with mock.patch.dict(os.environ, {"GITHUB_SHA": execution_commit}), \
             mock.patch.object(publish, "_live_identity", side_effect=live_identity), \
             mock.patch.object(publish, "deploy") as deploy:
            result = publish._recover(
                self.record, self.prior, 7, self.api, "Pages deployment timeout",
                "e" * 40, execution_commit,
                candidate_identity=candidate_identity)
        self.assertEqual(result["status"], "candidate-live")
        self.api.call.assert_not_called()
        deploy.assert_not_called()

        for deployment_id, candidate_live in (
            ("d" * 40, True),
            (execution_commit, False),
        ):
            with self.subTest(deployment_id=deployment_id, candidate_live=candidate_live), \
                 mock.patch.dict(os.environ, {"GITHUB_SHA": execution_commit}), \
                 mock.patch.object(
                     publish, "_live_identity",
                     side_effect=lambda identity: candidate_live and identity == candidate_identity,
                 ), mock.patch.object(publish, "deploy") as deploy:
                rejected = publish._recover(
                    self.record, self.prior, 7, self.api, "Pages deployment timeout",
                    "e" * 40, deployment_id, candidate_identity=candidate_identity)
            self.assertEqual(rejected["status"], "recovery-required")
            deploy.assert_not_called()
        self.api.call.assert_not_called()

    def test_subprocess_timeout_cannot_escape_recovery_receipt(self):
        import subprocess
        self.api.call.side_effect = subprocess.TimeoutExpired("gh", 180)
        result = publish._recover(self.record, self.prior, 7, self.api, "timeout", "e" * 40, "91")
        self.assertEqual(result["status"], "recovery-required")

    def test_live_hash_inventory_cannot_be_replaced_alongside_changed_content(self):
        original = {"manifest_sha256": "a" * 64, "files": {"index.html": "b" * 64}}
        changed = {"manifest_sha256": "a" * 64, "files": {"index.html": "c" * 64}}
        with mock.patch.object(publish, "live_marker", return_value=changed), self.assertRaisesRegex(ValueError, "live composition differs"):
            publish._verify_live("a" * 64, original)

    def transaction(self):
        from tools import docs_fixture
        import shutil
        work = self.root / "transaction"
        work.mkdir()
        sources = {"0.8.0": docs_fixture.source(work, "release"), "main": docs_fixture.source(work, "main")}
        site.compose(sources, "0.8.0", work / "site")
        (work / "pages").mkdir()
        site.pack(work / "site", work / "pages/artifact.tar")
        payload = work / "payload"
        payload.mkdir()
        (payload / "selection.json").write_bytes(site.canonical({"releases": {}}))
        record = {"archive_sha256": publish.bcr_source.digest(work / "pages/artifact.tar"),
                  "manifest_sha256": site.read_json(work / "site/docs-site.json")["manifest_sha256"],
                  "workflow_commit": "b" * 40, "artifact_id": 7, "base_snapshot_commit": "a" * 40,
                  "payload_files": site.inventory(payload)}
        (payload / "composition.json").write_bytes(site.canonical(record))
        for name in ("composition-attestation.json", "pages-attestation.json"):
            (work / name).write_text('[]')
        plan = {"prior": "f" * 64, "prior_identity": self.prior,
                "current": {"schema": 1, "releases": {}, "current": "f" * 64, "previous": None}}
        self.api.tip.return_value = "e" * 40
        def commit(api, expected, folder, state):
            return "e" * 40
        def restore(record, output, read):
            shutil.copyfile(work / "pages/artifact.tar", output)
        return work, record, plan, commit, restore

    def publication_plan(self):
        work, record, plan, commit, restore = self.transaction()
        plan.update(record=record, previous_archive_sha256=record["archive_sha256"])
        (work / "preflight.json").write_bytes(site.canonical(plan))
        return work, record, plan, commit, restore

    def publication_uploads(self, work, execution):
        import shutil
        import zipfile
        uploads, metadata = {}, {}
        for artifact_id, role in ((9, "rollback"), (11, "candidate")):
            uploads[artifact_id] = work / (role + "-upload.zip")
            with zipfile.ZipFile(uploads[artifact_id], "w") as zipped:
                zipped.write(work / "pages/artifact.tar", "artifact.tar")
            metadata[artifact_id] = {"expired": False, "name": "docs-" + role + "-1",
                "digest": "sha256:" + publish.bcr_source.digest(uploads[artifact_id]),
                "workflow_run": {"id": 123, "head_sha": execution}}
        def download(artifact_id, output):
            shutil.copyfile(uploads[artifact_id], output)
        return metadata, download

    def test_normal_promotion_uses_current_upload_and_execution_sha(self):
        work, record, plan, commit, restore = self.publication_plan()
        execution = "c" * 40
        metadata, download = self.publication_uploads(work, execution)
        environment = {"GITHUB_RUN_ID": "123", "GITHUB_RUN_ATTEMPT": "1",
                       "GITHUB_SHA": execution, "VERIFIED_CANDIDATE_ARTIFACT_ID": "11"}
        with mock.patch.dict(os.environ, environment), \
             mock.patch.object(publish.store, "index", return_value=plan["current"]), \
             mock.patch.object(publish, "_live_identity", return_value=True), \
             mock.patch.object(publish, "github_json", side_effect=lambda path: metadata[int(path.rsplit("/", 1)[1])]), \
             mock.patch.object(publish, "download", side_effect=download), \
             mock.patch.object(publish.store, "commit", side_effect=commit), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "_wait_for_live"), \
             mock.patch.object(publish, "deploy", return_value="91") as deploy:
            result = publish.promote(work, 9, self.api)
        self.assertEqual(result["status"], "published")
        self.assertEqual(deploy.call_args.args[:2], (11, execution))
        self.assertEqual(record["artifact_id"], 7)
        self.assertEqual(record["workflow_commit"], "b" * 40)

    def test_promotion_consumers_reject_candidate_scope_before_retention(self):
        work, record, plan, _, _ = self.publication_plan()
        wrong_attempt = {"expired": False, "name": "docs-candidate-0",
                         "workflow_run": {"id": 123, "head_sha": "b" * 40}}
        for event in ("workflow_dispatch", "workflow_run"):
            with self.subTest(event=event), \
                 mock.patch.dict(os.environ, {"GITHUB_EVENT_NAME": event, "GITHUB_RUN_ID": "123",
                     "GITHUB_RUN_ATTEMPT": "1", "VERIFIED_CANDIDATE_ARTIFACT_ID": "11"}), \
                 mock.patch.object(publish.store, "index", return_value=plan["current"]), \
                 mock.patch.object(publish, "_live_identity", return_value=True), \
                 mock.patch.object(publish, "_verified_previous"), \
                 mock.patch.object(publish, "github_json", return_value=wrong_attempt), \
                 mock.patch.object(publish, "_retain_and_deploy") as retain:
                with self.assertRaisesRegex(ValueError, "candidate upload is not from this trusted run"):
                    publish.promote(work, 9, self.api)
                retain.assert_not_called()
                self.api.call.assert_not_called()

    def test_recovery_uses_execution_sha_without_changing_signed_source(self):
        execution = "c" * 40
        with mock.patch.dict(os.environ, {"GITHUB_SHA": execution}), \
             mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "live_marker", return_value={"manifest_sha256": "a" * 64}), \
             mock.patch.object(publish, "_wait_for_live"), \
             mock.patch.object(publish, "deploy", return_value="92") as deploy:
            result = publish._recover(self.record, self.prior, 7, self.api, "unhealthy", "e" * 40, "91")
        self.assertEqual(result["status"], "restored")
        self.assertEqual(deploy.call_args.args[:2], (7, execution))
        self.assertEqual(self.record["workflow_commit"], "b" * 40)

    def test_transport_rejection_blocks_retention_for_candidate_and_recovery(self):
        import io
        import shutil
        import tarfile
        import zipfile
        original_root = self.root
        for invalid in ("candidate", "recovery"):
            with self.subTest(invalid=invalid):
                self.root = original_root / invalid
                self.root.mkdir()
                work, record, plan, commit, restore = self.transaction()
                previous = work / "previous.tar"
                site.pack(work / "site", previous)
                bad = work / "pages/artifact.tar" if invalid == "candidate" else previous
                with tarfile.open(bad, "w:") as tar:
                    info = tarfile.TarInfo("index.html")
                    info.mode, info.size = 0o644, 5
                    tar.addfile(info, io.BytesIO(b"prior"))
                record["archive_sha256"] = publish.bcr_source.digest(work / "pages/artifact.tar")
                plan.update(record=record, previous_archive_sha256=publish.bcr_source.digest(previous))
                (work / "preflight.json").write_bytes(site.canonical(plan))
                uploaded = work / "uploaded.zip"
                with zipfile.ZipFile(uploaded, "w") as zipped:
                    zipped.write(previous, "artifact.tar")
                meta = {"expired": False, "name": "docs-rollback-1",
                        "digest": "sha256:" + publish.bcr_source.digest(uploaded),
                        "workflow_run": {"id": 123, "head_sha": "b" * 40}}
                def download(artifact_id, output):
                    shutil.copyfile(uploaded, output)
                with mock.patch.dict(os.environ, {"GITHUB_RUN_ID": "123", "GITHUB_RUN_ATTEMPT": "1",
                                                  "GITHUB_SHA": "b" * 40}), \
                     mock.patch.object(publish.store, "index", return_value=plan["current"]), \
                     mock.patch.object(publish, "_live_identity", return_value=True), \
                     mock.patch.object(publish, "github_json", return_value=meta), \
                     mock.patch.object(publish, "download", side_effect=download), \
                     mock.patch.object(publish, "_retain_and_deploy") as retain, \
                     self.assertRaisesRegex(ValueError, "must start with ./"):
                    publish.promote(work, 9, self.api)
                retain.assert_not_called()
                self.api.call.assert_not_called()
                shutil.rmtree(work)

    def test_actual_post_timeout_retains_a_recovery_required_receipt(self):
        import subprocess
        work, record, plan, commit, restore = self.transaction()
        with mock.patch.object(publish.store, "commit", side_effect=commit), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "deploy", side_effect=subprocess.TimeoutExpired("gh", 180)), \
             self.assertRaisesRegex(ValueError, "inspect result.json"):
            publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
        result = site.read_json(work / "result.json")
        self.assertEqual(result["status"], "recovery-required")
        self.assertEqual(result["deployment_phase"], "pre-post")

    def test_request_intent_without_a_response_remains_recovery_required(self):
        import subprocess
        work, record, plan, commit, restore = self.transaction()

        def lose_response(*args, before_post=None, **kwargs):
            before_post()
            raise subprocess.TimeoutExpired("Pages POST", 180)

        with mock.patch.object(publish.store, "commit", side_effect=commit), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "deploy", side_effect=lose_response), \
             self.assertRaisesRegex(ValueError, "inspect result.json"):
            publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
        result = site.read_json(work / "result.json")
        self.assertEqual(result["status"], "recovery-required")
        self.assertEqual(result["deployment_phase"], "request-intent")
        self.assertFalse((work / "candidate-deployment.json").exists())

    def test_actual_activation_timeout_does_not_revert_healthy_content(self):
        import subprocess
        work, record, plan, commit, restore = self.transaction()
        with mock.patch.object(publish.store, "commit", side_effect=["e" * 40, subprocess.TimeoutExpired("gh", 180)]), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "deploy", return_value="91") as deploy, \
             mock.patch.object(publish, "_verify_live"), self.assertRaisesRegex(ValueError, "inspect result.json"):
            publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
        self.assertEqual(site.read_json(work / "result.json")["status"], "recovery-required")
        self.assertEqual(deploy.call_count, 1)

    def test_all_pages_posts_require_live_protections_before_requesting_oidc(self):
        api = mock.Mock()
        api.require_protection.side_effect = ValueError("missing approval protection")
        with mock.patch.object(publish, "_oidc_token") as token, self.assertRaisesRegex(ValueError, "missing approval"):
            publish.deploy(7, "a" * 40, api)
        token.assert_not_called()
        api.call.assert_not_called()

    def test_self_consistent_forged_archive_and_index_fail_signed_source_binding(self):
        signed = {"source": {"version": "0.8.0", "commit": "a" * 40},
                  "artifacts": {"docs": {"run_id": 123, "attempt": 1,
                                          "files": {"artifact.tar": "b" * 64}}}}
        authentic = publish.release_identity(signed, "0.8.0")
        forged = {**authentic, "archive_sha256": "c" * 64}
        publish.require_release_binding(signed, "0.8.0", authentic, "b" * 64)
        with self.assertRaisesRegex(ValueError, "independently signed source"):
            publish.require_release_binding(signed, "0.8.0", forged, "c" * 64)

    def test_current_signed_roster_rejects_removed_or_replaced_release(self):
        identity = {"version": "0.8.0", "archive_sha256": "a" * 64}
        manifest = {"versions": {"0.8.0": {"identity": identity}, "main": {"identity": {}}}}
        for releases in ({}, {"0.8.0": {"identity": {**identity, "archive_sha256": "b" * 64}}}):
            with self.subTest(releases=releases), self.assertRaisesRegex(ValueError, "existing release"):
                publish.require_preserved_releases(manifest, releases)

    def test_prior_archive_cannot_be_replaced_under_an_approved_content_address(self):
        api = mock.Mock()
        api.file.return_value = site.canonical({"archive_sha256": "b" * 64})
        with self.assertRaisesRegex(ValueError, "content address differs"):
            publish._previous(api, "a" * 40, "c" * 64, self.root)

    def test_retained_release_proof_authenticates_the_release_candidate_workflow(self):
        for version, ref in (("0.8.0", "refs/heads/main"), ("0.8.1", "refs/heads/release/v0.8.1"),
                             ("0.8.2", "refs/heads/main")):
            record = {"source": {"version": version, "commit": "a" * 40},
                      "artifacts": {"docs": {"run_id": 123, "attempt": 1,
                                              "files": {"artifact.tar": "b" * 64}}}}
            api = mock.Mock()
            api.file.return_value = site.canonical([{"attestation": {"bundle": {}}}])
            entry = {"identity": publish.release_identity(record, version),
                     "archive": {"sha256": "b" * 64}}
            responses = [{"tag_name": "v" + version, "draft": False, "prerelease": False},
                         {"object": {"type": "commit", "sha": "a" * 40}}]
            with self.subTest(version=version), \
                 mock.patch.object(publish.candidate, "load_record", return_value=record), \
                 mock.patch.object(publish.repository_identity, "verify_attestation") as verify, \
                 mock.patch.object(publish, "github_json", side_effect=responses):
                publish._verify_retained_release(api, "c" * 40, version, entry, self.root)
            self.assertEqual(verify.call_args.kwargs["workflow"],
                             ".github/workflows/release_candidate.yml")
            self.assertEqual(verify.call_args.kwargs["ref"], ref)

    def release_source(self, name, *, version="0.8.1", record_commit="a" * 40, tag="a" * 40,
                       draft=False, prerelease=False, refused=None):
        """Run release_source on a record whose own checks passed; return its attested ref."""
        work = self.root / name
        work.mkdir()
        (work / "candidate.json").write_bytes(b"{}")
        ref = publish.release_branches.source_ref(version)
        record = {"source": {"version": version, "commit": record_commit},
                  "artifacts": {"docs": {"run_id": 102, "attempt": 1}}}
        answers = {f"{publish.store.REPO}/releases/tags/v{version}": {
                       "tag_name": "v" + version, "draft": draft, "prerelease": prerelease},
                   f"{publish.store.REPO}/git/ref/tags/v{version}": {
                       "object": {"type": "commit", "sha": tag}}}

        def fetch(record, role, root, archive, output, *, branch):
            self.assertEqual((role, "refs/heads/" + branch), ("docs", ref))
            output.mkdir()
            (output / "artifact.tar").write_bytes(b"docs")

        def verify(path, *, workflow, commit, ref, execute):
            self.assertEqual((workflow, commit),
                             (".github/workflows/release_candidate.yml", record_commit))
            if refused == ref:
                raise ValueError("no matching attestation")
            return b"[]"

        with mock.patch.object(publish.candidate, "docs_record", return_value={
                 "record_path": str(work / "candidate.json"), "record_commit": record_commit,
                 "record_ref": ref}), \
             mock.patch.object(publish.candidate, "load_record", return_value=record), \
             mock.patch.object(publish.candidate, "docs_selection"), \
             mock.patch.object(publish.candidate, "fetch_role", side_effect=fetch), \
             mock.patch.object(publish.repository_identity, "verify_attestation",
                               side_effect=verify) as attested, \
             mock.patch.object(publish, "github_json", side_effect=answers.__getitem__), \
             mock.patch.object(publish, "source_file",
                               return_value=f'module(name="donner-svg", version="{version}")'):
            _, identity = publish.release_source("400/1", "e" * 64, work)
        self.assertEqual(identity["source_commit"], record_commit)
        return attested.call_args.kwargs["ref"]

    def test_a_release_branch_serves_only_the_commit_that_its_tag_names(self):
        self.assertEqual(self.release_source("main", version="0.8.2"), "refs/heads/main")
        branch = self.release_source("branch")
        self.assertEqual(branch, "refs/heads/release/v0.8.1")
        # A later push to the branch can bring its own successful docs build and record, but not
        # the published tag, the published release or an attestation for another commit.
        for name, changes, refusal in (
                ("later-push", {"record_commit": "d" * 40}, "tag differs from candidate source"),
                ("moved-tag", {"tag": "d" * 40}, "tag differs from candidate source"),
                ("draft", {"draft": True}, "published stable release"),
                ("prerelease", {"prerelease": True}, "published stable release"),
                ("unattested", {"refused": branch}, "no matching attestation")):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, refusal):
                self.release_source(name, **changes)

    def test_development_docs_never_come_from_a_release_branch(self):
        run = {"id": 123, "run_attempt": 1, "head_sha": "a" * 40, "head_branch": "release/v0.8.1",
               "repository": {"id": 161747980}, "head_repository": {"id": 161747980},
               "event": "push", "status": "completed", "conclusion": "success",
               "path": ".github/workflows/build_docs.yaml"}
        source = {"source_commit": "a" * 40, "run_id": 123, "attempt": 1}
        with mock.patch.object(publish, "github_json", return_value=run):
            for call in (lambda: publish.main_source("123/1", self.root),
                         lambda: publish._verify_retained_auto_source(source)):
                with self.assertRaisesRegex(ValueError, "successful main docs build"):
                    call()

    def recovery_fixture(self):
        from tools import docs_fixture
        work = self.root / "recovery"
        work.mkdir()
        source = docs_fixture.source(work, "release")
        site.compose({"0.8.0": source, "main": source}, "0.8.0", work / "site")
        (work / "pages").mkdir()
        site.pack(work / "site", work / "pages/artifact.tar")
        payload = work / "payload"
        payload.mkdir()
        entry = {"identity": source[1], "archive": publish.store.split_archive(source[0], payload)}
        selected = {"releases": {"0.8.0": entry}, "bootstrap": None,
                    "source_inputs": {"0.8.0": source[1], "main": source[1]}}
        (payload / "selection.json").write_bytes(site.canonical(selected))
        record = {"archive_sha256": publish.bcr_source.digest(work / "pages/artifact.tar"),
                  "manifest_sha256": site.verify_site(work / "site")["manifest_sha256"],
                  "workflow_commit": "c" * 40, "base_snapshot_commit": None,
                  "previous_composition": None, "bootstrap": None, "payload_files": site.inventory(payload)}
        (payload / "composition.json").write_bytes(site.canonical(record))
        for name in ("composition-attestation.json", "pages-attestation.json"):
            (work / name).write_text('[]')
        durable, _ = publish._retain_composition(record, work)
        approved = {**self.approval(), "recovery_archive_sha256": record["archive_sha256"]}
        (durable / "compositions" / record["archive_sha256"] / "bootstrap.json").write_bytes(site.canonical(approved))
        api = mock.Mock()
        api.file.side_effect = lambda commit, name: (durable / name).read_bytes()
        current = {"schema": 1, "releases": selected["releases"], "current": None, "previous": None}
        return work, record, selected, durable, approved, api, current

    def test_bootstrap_restores_both_attested_bytes_and_revalidates_release_source(self):
        work, record, selected, durable, approved, api, current = self.recovery_fixture()
        with mock.patch.object(publish, "_offline_attestation") as attest, \
             mock.patch.object(publish, "_verify_retained_release") as source:
            identity = publish._bootstrap_recovery(api, "e" * 40, current, approved, self.root / "verified")
        self.assertEqual(identity["marker"], site.verify_site(work / "site"))
        self.assertEqual(attest.call_count, 2)
        self.assertEqual(source.call_count, 1)
        api.call.assert_not_called()

    def test_bootstrap_cannot_be_reused_after_either_activation(self):
        for active in ("a" * 64, "c" * 64):
            with self.subTest(active=active), self.assertRaisesRegex(ValueError, "before a composition is activated"):
                publish._bootstrap_recovery(self.api, "d" * 40,
                    {"current": active, "previous": None}, self.approval(), self.root / "unused")
        self.api.file.assert_not_called()

    def test_bootstrap_rejects_seed_drift_forged_selection_and_corrupt_stored_bytes(self):
        work, record, selected, durable, approved, api, current = self.recovery_fixture()
        with self.assertRaisesRegex(ValueError, "immutable seed"):
            publish._bootstrap_recovery(api, "e" * 40, current,
                {**approved, "observed_index_sha256": "f" * 64}, self.root / "drift")
        prefix = durable / "compositions" / record["archive_sha256"]
        selection = prefix / "selection.json"
        original = selection.read_bytes()
        selection.write_bytes(site.canonical({**selected, "bootstrap": approved}))
        with mock.patch.object(publish, "_offline_attestation"), self.assertRaisesRegex(ValueError, "signed selection changed"):
            publish._bootstrap_recovery(api, "e" * 40, current, approved, self.root / "forged")
        selection.write_bytes(original)
        chunk = next((durable / "objects").rglob("*.part"))
        chunk.write_bytes(b"corrupt")
        with mock.patch.object(publish, "_offline_attestation"), \
             mock.patch.object(publish, "_verify_retained_release"), self.assertRaisesRegex(ValueError, "stored chunk changed"):
            publish._bootstrap_recovery(api, "e" * 40, current, approved, self.root / "corrupt")

    def test_recovery_main_must_equal_its_independently_signed_release(self):
        work, record, selected, durable, approved, api, current = self.recovery_fixture()
        forged = {**selected, "source_inputs": {**selected["source_inputs"], "main": {}}}
        with mock.patch.object(publish, "_verify_retained_release") as verify, \
             self.assertRaisesRegex(ValueError, "same signed release source"):
            publish._recovery_sources(record, forged, work, api, "e" * 40)
        verify.assert_not_called()

    def test_first_publication_request_must_match_the_signed_bootstrap_selection(self):
        record = {**self.record, "base_snapshot_commit": "c" * 40, "previous_composition": None,
                  "bootstrap": self.approval()}
        with mock.patch.object(publish, "fetch_composition", return_value=record), \
             mock.patch.object(publish.store, "index", return_value={"current": None}), \
             mock.patch.object(publish, "_bootstrap_recovery") as recovery, \
             self.assertRaisesRegex(ValueError, "signed bootstrap selection"):
            publish.preflight("1/1", "e" * 64, None, self.root / "preflight", self.api)
        recovery.assert_not_called()

    def test_seed_never_claims_recovery_site_is_already_live(self):
        work, record, selected, durable, approved, api, current = self.recovery_fixture()
        api.tip.return_value = None
        target = self.root / "seed"
        def fetch(reference, expected, output):
            import shutil
            for name in ("site", "pages", "payload"):
                shutil.copytree(work / name, output / name)
            for name in ("composition-attestation.json", "pages-attestation.json"):
                shutil.copyfile(work / name, output / name)
            return record
        with mock.patch.object(publish, "fetch_composition", side_effect=fetch), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_live_identity", return_value=True), \
             mock.patch.object(publish.store, "commit", return_value="e" * 40) as commit, \
             mock.patch.object(publish, "deploy") as deploy:
            publish.seed_recovery("1/1", "d" * 64, approved, target, api)
        self.assertIsNone(commit.call_args.args[3]["current"])
        self.assertIsNone(commit.call_args.args[3]["previous"])
        deploy.assert_not_called()

    def test_bootstrap_recovery_verifies_its_distinct_destination(self):
        fallback = {"kind": "composition", "marker": {"manifest_sha256": "f" * 64}}
        with mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "live_marker", return_value={"manifest_sha256": "a" * 64}), \
             mock.patch.object(publish, "deploy", return_value="92"), \
             mock.patch.object(publish, "_wait_for_live") as verify:
            result = publish._recover(self.record, {"kind": "legacy", "index_sha256": "e" * 64},
                7, self.api, "unhealthy", "e" * 40, "91", recovery_identity=fallback)
        self.assertEqual(result["status"], "restored")
        verify.assert_called_once_with(fallback)

    def test_failed_first_cutover_preserves_seed_roster_for_a_retry(self):
        work, record, plan, commit, restore = self.transaction()
        record["bootstrap"] = self.approval()
        selected = {"releases": {"0.9.0": {"identity": "newly retained source"}}}
        (work / "payload/selection.json").write_bytes(site.canonical(selected))
        record["payload_files"] = site.inventory(work / "payload")
        record["payload_files"].pop("composition.json")
        (work / "payload/composition.json").write_bytes(site.canonical(record))
        with mock.patch.object(publish.store, "commit", side_effect=commit) as save, \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "deploy", side_effect=ValueError("rejected before cutover")), \
             mock.patch.object(publish, "_recover", return_value={"status": "unchanged"}), \
             self.assertRaisesRegex(ValueError, "inspect result.json"):
            publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
        self.assertEqual(save.call_count, 1)
        self.assertEqual(save.call_args.args[3]["releases"], plan["current"]["releases"])
        self.assertEqual(site.read_json(work / "result.json")["status"], "unchanged")

    def test_only_healthy_bootstrap_recovery_activates_its_pointer_truthfully(self):
        for failed_activation in (False, True):
            with self.subTest(failed_activation=failed_activation):
                work, record, plan, commit, restore = self.transaction()
                record["bootstrap"] = self.approval()
                (work / "payload/composition.json").write_bytes(site.canonical(record))
                commits = ["e" * 40, ValueError("lost response") if failed_activation else "f" * 40]
                with mock.patch.object(publish.store, "commit", side_effect=commits) as save, \
                     mock.patch.object(publish.store, "restore", side_effect=restore), \
                     mock.patch.object(publish, "deploy", side_effect=ValueError("unhealthy")), \
                     mock.patch.object(publish, "_recover", return_value={"status": "restored"}), \
                     self.assertRaisesRegex(ValueError, "inspect result.json"):
                    publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
                result = site.read_json(work / "result.json")
                self.assertEqual(result["status"], "recovery-required" if failed_activation else "recovered-to-bootstrap")
                self.assertEqual(save.call_args.args[3]["current"], "a" * 64)
                self.assertIsNone(save.call_args.args[3]["previous"])
                import shutil
                shutil.rmtree(work)

    def test_health_wait_allows_public_propagation_without_entering_recovery(self):
        work, record, plan, commit, restore = self.transaction()
        with mock.patch.object(publish.store, "commit", side_effect=commit), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "deploy", return_value="91"), \
             mock.patch.object(publish, "_verify_live", side_effect=[ValueError("old site"), None]), \
             mock.patch.object(publish.time, "sleep") as pause, \
             mock.patch.object(publish, "_recover", return_value={"status": "recovery-required"}) as recover:
            result = publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
        self.assertEqual(result["status"], "published")
        pause.assert_called_once_with(5)
        recover.assert_not_called()

    def test_health_wait_handles_temporary_network_errors(self):
        pause = mock.Mock()
        with mock.patch.object(publish, "_live_identity", side_effect=[OSError("offline"), False, True]) as check:
            publish._wait_for_live(self.prior, wait=pause)
        self.assertEqual(check.call_count, 3)
        self.assertEqual(pause.call_count, 2)

    def test_health_wait_stops_at_the_bounded_propagation_limit(self):
        self.assertGreater(publish.LIVE_PROPAGATION_SECONDS, 600)
        clock = [0.0]
        def advance(seconds):
            clock[0] += seconds
        pause = mock.Mock(side_effect=advance)
        with mock.patch.object(publish.time, "monotonic", side_effect=lambda: clock[0]), \
             mock.patch.object(publish, "_live_identity", return_value=False) as check, \
             self.assertRaisesRegex(ValueError, "public site did not converge"):
            publish._wait_for_live(self.prior, wait=pause)
        self.assertEqual(check.call_count, publish.LIVE_PROPAGATION_ATTEMPTS)
        self.assertEqual(pause.call_count, publish.LIVE_PROPAGATION_ATTEMPTS - 1)
        self.assertGreater(clock[0], 600)

    def test_health_wait_converges_after_cdn_ttl_expires(self):
        clock = [0.0]
        def advance(seconds):
            clock[0] += seconds
        pause = mock.Mock(side_effect=advance)
        with mock.patch.object(publish.time, "monotonic", side_effect=lambda: clock[0]), \
             mock.patch.object(publish, "_live_identity",
                               side_effect=lambda *args, **kwargs: clock[0] >= 605) as check:
            publish._wait_for_live(self.prior, wait=pause)
        self.assertGreaterEqual(clock[0], 605)
        self.assertEqual(check.call_count, 122)
        self.assertEqual(pause.call_count, 121)

    def test_slow_health_check_exhausts_elapsed_budget_without_more_attempts(self):
        clock = [0.0]
        def slow_check(expected, **kwargs):
            clock[0] += publish.LIVE_PROPAGATION_SECONDS + 1
            return False
        with mock.patch.object(publish.time, "monotonic", side_effect=lambda: clock[0]), \
             mock.patch.object(publish, "_live_identity", side_effect=slow_check) as check, \
             self.assertRaisesRegex(ValueError, "public site did not converge"):
            pause = mock.Mock()
            publish._wait_for_live(self.prior, wait=pause)
        self.assertEqual(check.call_count, 1)
        pause.assert_not_called()

    def test_expired_health_budget_stops_before_a_network_request(self):
        with mock.patch.object(publish.time, "monotonic", return_value=121), \
             mock.patch.object(publish, "_https_response") as request, \
             self.assertRaisesRegex(ValueError, "deadline"):
            publish._live_file("index.html", deadline=120)
        request.assert_not_called()

    def test_live_read_checks_deadline_between_chunks(self):
        clock = [0.0]
        response = mock.Mock()
        def slow_chunk(size):
            clock[0] += 121
            return b"partial"
        response.read1.side_effect = slow_chunk
        with mock.patch.object(publish.time, "monotonic", side_effect=lambda: clock[0]), \
             self.assertRaisesRegex(ValueError, "deadline"):
            publish._read_body(response, 100, deadline=120)
        self.assertEqual(response.read1.call_count, 1)

    def test_network_requests_reject_other_schemes_and_embedded_credentials(self):
        for url in ("file:///secret", "http://example.test/", "https://user:secret@example.test/",
                    "https://example.test:444/", "https://example.test/#fragment"):
            with self.subTest(url=url), mock.patch.object(publish.urllib.request, "build_opener") as opener:
                with self.assertRaisesRegex(ValueError, "direct HTTPS"):
                    publish._https_response(url, {})
                opener.assert_not_called()

    def test_network_requests_refuse_redirects_and_keep_authorization_at_origin(self):
        with self.assertRaisesRegex(ValueError, "redirects"):
            publish._NoRedirects().redirect_request(None, None, 302, "Found", {}, "https://other.test/")
        opener = mock.Mock()
        with mock.patch.object(publish.urllib.request, "build_opener", return_value=opener) as build:
            publish._https_response("https://example.test/path?audience=pages", {"Authorization": "Bearer token"})
        self.assertIsInstance(build.call_args.args[0], publish._NoRedirects)
        self.assertEqual(opener.open.call_args.args[0].full_url, "https://example.test/path?audience=pages")
        self.assertEqual(opener.open.call_args.kwargs, {"timeout": 30})

    def automatic_environment(self, name="jwmcglynn/donner-svg"):
        event = self.root / "event.json"
        event.write_bytes(site.canonical({"workflow_run": {"id": 123, "run_attempt": 1}}))
        return {"GITHUB_REPOSITORY": name, "GITHUB_REPOSITORY_ID": "161747980", "GITHUB_REF": "refs/heads/main",
                "GITHUB_EVENT_NAME": "workflow_run", "GITHUB_SHA": "b" * 40,
                "GITHUB_WORKFLOW_REF": name + "/.github/workflows/deploy_docs.yaml@refs/heads/main",
                "GITHUB_RUN_ID": "456", "GITHUB_RUN_ATTEMPT": "1", "GITHUB_EVENT_PATH": str(event)}

    def test_automatic_source_is_verified_through_github_not_webhook_claims(self):
        run = {"id": 123, "run_attempt": 1, "repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"},
               "head_repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"}, "path": publish.WORKFLOW,
               "event": "push", "head_branch": "main", "head_sha": "c" * 40,
               "status": "completed", "conclusion": "success"}
        with mock.patch.dict(os.environ, self.automatic_environment()), \
             mock.patch.object(publish, "github_json", return_value=run) as fetch:
            self.assertEqual(publish._automatic_trigger()["source_commit"], "c" * 40)
            self.assertTrue(fetch.call_args.args[0].endswith("/123/attempts/1"))
        for change in ({"event": "pull_request"}, {"event": "workflow_run"},
                       {"head_branch": "feature"}, {"conclusion": "failure"},
                       {"head_repository": {"id": 1, "full_name": "jwmcglynn/donner-svg"}},
                       {"head_repository": None}, {"repository": {"id": 1}}, {"run_attempt": 2}):
            with self.subTest(change=change), mock.patch.dict(os.environ, self.automatic_environment()), \
                 mock.patch.object(publish, "github_json", return_value={**run, **change}), \
                 self.assertRaises(ValueError):
                publish._automatic_trigger()

    def test_automatic_context_cannot_select_an_environment_from_another_workflow(self):
        for name in ("jwmcglynn/donner", "jwmcglynn/donner-svg"):
            with mock.patch.dict(os.environ, self.automatic_environment(name)):
                self.assertEqual(publish.store.deployment_environment(), "github-pages-main")
        good = self.automatic_environment()
        for key, value in (("GITHUB_WORKFLOW_REF", "fork/donner/evil.yml@refs/heads/main"),
                           ("GITHUB_REF", "refs/pull/1/merge"),
                           # The workflow ref then names another repository name than the context.
                           ("GITHUB_REPOSITORY", "jwmcglynn/donner"),
                           ("GITHUB_REPOSITORY_ID", "1"), ("GITHUB_REPOSITORY_ID", "")):
            with self.subTest(key=key), mock.patch.dict(os.environ, {**good, key: value}), self.assertRaises(ValueError):
                publish.store.deployment_environment()

    def test_automatic_source_order_requires_ancestry_and_skips_old_or_identical_sources(self):
        old, new = "a" * 40, "b" * 40
        with mock.patch.object(publish, "github_json") as fetch:
            self.assertFalse(publish._source_order(old, old))
            fetch.assert_not_called()
        with mock.patch.object(publish, "github_json", return_value={"status": "behind"}):
            self.assertFalse(publish._source_order(old, new))
        with mock.patch.object(publish, "github_json", return_value={"status": "ahead", "merge_base_commit": {"sha": old}}):
            self.assertTrue(publish._source_order(old, new))
        for reply in ({"status": "diverged"}, {"status": "ahead", "merge_base_commit": {"sha": "c" * 40}}):
            with mock.patch.object(publish, "github_json", return_value=reply), self.assertRaisesRegex(ValueError, "does not descend"):
                publish._source_order(old, new)

    def test_automatic_preparation_never_initializes_the_store(self):
        self.api.tip.return_value = None
        with mock.patch.object(publish, "_automatic_trigger", return_value={}), \
             mock.patch.object(publish, "prepare") as prepare, \
             mock.patch.object(publish.store, "commit") as commit:
            publish.prepare_auto(self.root / "unused", self.api)
        prepare.assert_not_called()
        commit.assert_not_called()

    def test_newer_automatic_source_still_assembles_if_an_earlier_publication_advances(self):
        from tools import docs_fixture
        inputs = self.root / "inputs"
        inputs.mkdir()
        release = docs_fixture.source(inputs, "release")
        development = docs_fixture.source(inputs, "main")
        objects = inputs / "objects-payload"
        objects.mkdir()
        descriptor = publish.store.split_archive(release[0], objects)
        state = {"schema": 1, "current": "e" * 64, "previous": None,
                 "releases": {"0.8.0": {"identity": release[1], "archive": descriptor}}}
        self.api.tip.return_value = "a" * 40
        self.api.file.side_effect = lambda commit, name: (site.canonical(state) if name == "index.json"
                                                        else (objects / name).read_bytes())
        work = self.root / "auto-interleaving"
        def restore(api, snapshot, target, output):
            path = output / "site/_docs"
            path.mkdir(parents=True)
            manifest = {"versions": {"main": {"identity": {"source_commit": "c" * 40}}}}
            (path / "versions.json").write_bytes(site.canonical(manifest))
            self.api.tip.return_value = "b" * 40
            return {}, {}
        with mock.patch.dict(os.environ, self.automatic_environment()), \
             mock.patch.object(publish, "_automatic_trigger", return_value={"run_id": 123, "attempt": 1,
                                                                           "source_commit": "d" * 40}), \
             mock.patch.object(publish, "_restore_composition", side_effect=restore), \
             mock.patch.object(publish, "_verify_current_roster"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish, "main_source", return_value=development):
            publish.prepare_auto(work, self.api)
        selected = site.read_json(work / "candidate/payload/selection.json")
        self.assertEqual(selected["base_snapshot_commit"], "a" * 40)
        self.assertEqual(self.api.tip.return_value, "b" * 40)
        site.verify_site(work / "candidate/site")
        self.api.call.assert_not_called()

    def automatic_selection(self):
        identity = {"version": "0.8.0", "source_commit": "c" * 40}
        releases = {"0.8.0": {"identity": identity, "archive": {"sha256": "d" * 64}}}
        current = {"schema": 1, "releases": releases, "current": "e" * 64, "previous": None}
        selected = {"releases": releases, "bootstrap": None, "base_snapshot_commit": "a" * 40,
                    "previous_composition": "f" * 64,
                    "source_inputs": {"0.8.0": identity, "main": {"source_commit": "b" * 40}}}
        record = {"bootstrap": None, "base_snapshot_commit": "a" * 40, "previous_composition": "f" * 64}
        manifest = {"versions": {"0.8.0": {"identity": identity}, "main": {"identity": {"source_commit": "a" * 40}}}}
        return current, selected, record, manifest

    def test_automatic_scope_cannot_add_change_or_activate_a_pending_release(self):
        import copy
        current, selected, record, manifest = self.automatic_selection()
        publish._automatic_scope(record, selected, current, manifest)
        bad_selected = copy.deepcopy(selected)
        bad_selected["releases"]["0.9.0"] = {"identity": {}}
        with self.assertRaisesRegex(ValueError, "release roster"):
            publish._automatic_scope(record, bad_selected, current, manifest)
        with self.assertRaisesRegex(ValueError, "pending manual release"):
            publish._automatic_scope(record, selected, current, {"versions": {"main": {}}})
        with self.assertRaisesRegex(ValueError, "cannot bootstrap"):
            publish._automatic_scope({**record, "bootstrap": self.approval()}, selected, current, manifest)

    def test_automatic_handoff_cannot_fetch_a_different_inprogress_run(self):
        with mock.patch.dict(os.environ, self.automatic_environment()), \
             mock.patch.object(publish, "github_json", return_value={"id": 455}), \
             mock.patch.object(publish, "_auto_artifact") as download, \
             self.assertRaisesRegex(ValueError, "not this trusted workflow run"):
            publish._fetch_auto_composition("a" * 64, self.root)
        download.assert_not_called()

    def test_pages_api_target_is_bound_to_the_manual_or_automatic_environment(self):
        for event, expected in (("workflow_dispatch", "github-pages"), ("workflow_run", "github-pages-main")):
            api = mock.Mock()
            api.call.side_effect = [{"id": "91", "page_url": publish.SITE_URL}, {"status": "succeed"}]
            with mock.patch.dict(os.environ, {**self.automatic_environment(), "GITHUB_EVENT_NAME": event}), \
                 mock.patch.object(publish, "_oidc_token", return_value="fixture-token"):
                self.assertEqual(publish.deploy(7, "b" * 40, api), "91")
            self.assertEqual(api.call.call_args_list[0].args[2]["environment"], expected)
            api.require_protection.assert_called_once()

    def test_pages_build_version_is_the_exact_execution_commit(self):
        commit = "b" * 40
        for artifact_id in (7, 8):
            with self.subTest(artifact_id=artifact_id):
                api = mock.Mock()
                api.call.side_effect = [
                    {"id": commit, "page_url": publish.SITE_URL}, {"status": "succeed"}]
                receipt = self.root / (str(artifact_id) + ".json")
                with mock.patch.object(publish, "_oidc_token", return_value="fixture-token"):
                    self.assertEqual(publish.deploy(artifact_id, commit, api, receipt=receipt), commit)
                request = api.call.call_args_list[0].args[2]
                self.assertEqual(request["pages_build_version"], commit)
                self.assertEqual(request["artifact_id"], artifact_id)
                self.assertEqual(site.read_json(receipt), {
                    "deployment_id": commit, "artifact_id": artifact_id,
                    "execution_commit": commit, "run_id": 123, "attempt": 1})

    def test_pages_rejects_a_non_commit_build_version_before_credentials_or_requests(self):
        for commit in ("b" * 40 + "-7", "main", "b" * 39, None):
            with self.subTest(commit=commit):
                api = mock.Mock()
                with mock.patch.object(publish, "_oidc_token") as token, \
                     self.assertRaisesRegex(ValueError, "invalid Pages execution commit"):
                    publish.deploy(7, commit, api)
                token.assert_not_called()
                api.call.assert_not_called()

    def test_wrong_pages_url_preserves_the_known_request_identity_before_failure(self):
        api = mock.Mock()
        api.call.return_value = {"id": "91", "page_url": "https://other.test/"}
        receipt = self.root / "receipt.json"
        with mock.patch.object(publish, "_oidc_token", return_value="fixture-token"), \
             self.assertRaisesRegex(ValueError, "unexpected site URL"):
            publish.deploy(7, "b" * 40, api, receipt=receipt)
        self.assertEqual(site.read_json(receipt)["deployment_id"], "91")

    def test_automatic_preflight_rebinds_only_the_operational_plan_to_the_fresh_snapshot(self):
        current, selected, record, manifest = self.automatic_selection()
        work = self.root / "auto-preflight"
        def fetch(expected, output):
            (output / "payload").mkdir()
            (output / "payload/selection.json").write_bytes(site.canonical(selected))
            return record
        def previous(api, snapshot, prior, output):
            self.assertEqual(snapshot, "b" * 40)
            (output / "previous-pages").mkdir()
            (output / "previous-pages/artifact.tar").write_bytes(b"verified current complete site")
            path = output / "prior-proof/site/_docs"
            path.mkdir(parents=True)
            (path / "versions.json").write_bytes(site.canonical(manifest))
            return {}, self.prior
        self.api.tip.return_value = "b" * 40
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish, "_live_identity", return_value=True):
            publish.preflight_auto("c" * 64, work, self.api)
        plan = site.read_json(work / "preflight.json")
        self.assertEqual(plan["snapshot"], "b" * 40)
        self.assertEqual(plan["prior"], current["current"])
        self.assertEqual(plan["record"]["base_snapshot_commit"], "a" * 40)
        self.assertEqual(plan["record"]["previous_composition"], "f" * 64)
        self.assertTrue(plan["automatic"])

    def test_automatic_preflight_recognizes_only_the_exact_live_incoming_candidate(self):
        current, selected, record, manifest = self.automatic_selection()
        record.update(archive_sha256="e" * 64, manifest_sha256="9" * 64)
        marker = {"schema": 1, "manifest_sha256": record["manifest_sha256"],
                  "files": {"index.html": "8" * 64}}
        candidate_identity = {"kind": "composition", "marker": marker}

        def fetch(expected, output):
            (output / "payload").mkdir()
            (output / "payload/selection.json").write_bytes(site.canonical(selected))
            (output / "site").mkdir()
            (output / "site/docs-site.json").write_bytes(site.canonical(marker))
            return record

        def previous(api, snapshot, prior, output):
            (output / "previous-pages").mkdir()
            (output / "previous-pages/artifact.tar").write_bytes(b"verified prior")
            path = output / "prior-proof/site/_docs"
            path.mkdir(parents=True)
            (path / "versions.json").write_bytes(site.canonical(manifest))
            return {}, self.prior

        work = self.root / "live-incoming"
        self.api.tip.return_value = "b" * 40
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish, "_verify_retained_live_candidate",
                               return_value=candidate_identity) as retained, \
             mock.patch.object(
                 publish, "_live_identity",
                 side_effect=lambda identity: identity == candidate_identity,
             ) as live, mock.patch.object(publish.store, "commit") as commit:
            publish.preflight_auto("c" * 64, work, self.api)
        plan = publish._read_preflight_plan(work)
        self.assertTrue(plan["candidate_live"])
        self.assertEqual(live.call_args_list,
                         [mock.call(self.prior), mock.call(candidate_identity)])
        retained.assert_called_once()
        commit.assert_not_called()

        unrelated = self.root / "unrelated-live"
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "_verify_retained_live_candidate") as retained, \
             mock.patch.object(publish.store, "commit") as commit, \
             self.assertRaisesRegex(ValueError, "current durable composition is not the live site"):
            publish.preflight_auto("c" * 64, unrelated, self.api)
        commit.assert_not_called()
        retained.assert_not_called()

        stale = self.root / "stale-live"
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=False), \
             mock.patch.object(publish, "_live_identity", return_value=True) as live, \
             mock.patch.object(publish, "_verify_retained_live_candidate") as retained, \
             mock.patch.object(publish.store, "commit") as commit:
            publish.preflight_auto("c" * 64, stale, self.api)
        self.assertFalse((stale / "preflight.json").exists())
        live.assert_called_once_with(self.prior)
        retained.assert_not_called()
        commit.assert_not_called()

        stale_mismatch = self.root / "stale-mismatch"
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=False), \
             mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "_verify_retained_live_candidate") as retained, \
             mock.patch.object(publish.store, "commit") as commit, \
             self.assertRaisesRegex(ValueError, "stale automatic candidate"):
            publish.preflight_auto("c" * 64, stale_mismatch, self.api)
        retained.assert_not_called()
        commit.assert_not_called()

    def test_retained_live_candidate_requires_exact_archive_marker_and_source(self):
        current, selected, record, manifest = self.automatic_selection()
        record.update(archive_sha256="e" * 64, manifest_sha256="9" * 64)
        current["current"] = record["previous_composition"]
        marker = {"schema": 1, "manifest_sha256": record["manifest_sha256"],
                  "files": {"index.html": "8" * 64}}
        identity = {"kind": "composition", "marker": marker}
        retained_record = dict(record)
        retained_selected = dict(selected)
        with mock.patch.object(
                 publish, "_restore_composition",
                 return_value=(retained_record, retained_selected),
             ), mock.patch.object(publish, "_resolve_pending_origin") as origin, \
             mock.patch.object(publish, "_automatic_scope") as scope, \
             mock.patch.object(publish, "_verify_retained_auto_source") as source, \
             mock.patch.object(publish, "_verify_retained_release") as release, \
             mock.patch.object(publish.site, "verify_site", return_value=marker):
            restored = publish._verify_retained_live_candidate(
                self.api, "a" * 40, record, selected, current, manifest, identity,
                self.root / "known-retained")
        self.assertEqual(restored, identity)
        origin.assert_called_once_with(retained_record)
        scope.assert_called_once()
        source.assert_called_once_with(retained_selected["source_inputs"]["main"])
        release.assert_called_once()

        cases = [
            ({**retained_record, "manifest_sha256": "7" * 64}, retained_selected, marker,
             "retained live candidate differs"),
            ({**retained_record, "previous_composition": "4" * 64}, retained_selected, marker,
             "is stale"),
            (retained_record,
             {**retained_selected, "source_inputs": {"main": {"source_commit": "6" * 40}}},
             marker, "source differs"),
            (retained_record, retained_selected,
             {**marker, "files": {"index.html": "5" * 64}}, "marker differs"),
        ]
        for index, (stored_record, stored_selection, stored_marker, message) in enumerate(cases):
            with self.subTest(message=message), mock.patch.object(
                     publish, "_restore_composition",
                     return_value=(stored_record, stored_selection),
                 ), mock.patch.object(publish, "_resolve_pending_origin"), \
                 mock.patch.object(publish, "_automatic_scope"), \
                 mock.patch.object(publish, "_verify_retained_auto_source"), \
                 mock.patch.object(publish, "_verify_retained_release"), \
                 mock.patch.object(publish.site, "verify_site", return_value=stored_marker), \
                 self.assertRaisesRegex(ValueError, message):
                publish._verify_retained_live_candidate(
                    self.api, "a" * 40, record, selected, current, manifest, identity,
                    self.root / f"rejected-retained-{index}")

    def test_retention_and_activation_use_the_fresh_automatic_plan_cas(self):
        work, record, plan, commit, restore = self.transaction()
        plan.update(snapshot="c" * 40, automatic=True)
        selected = {"releases": {}, "source_inputs": {"main": {}}}
        (work / "payload/selection.json").write_bytes(site.canonical(selected))
        record["payload_files"] = site.inventory(work / "payload")
        record["payload_files"].pop("composition.json")
        (work / "payload/composition.json").write_bytes(site.canonical(record))
        path = work / "prior-proof/site/_docs"
        path.mkdir(parents=True)
        (path / "versions.json").write_text('{}')
        with mock.patch.dict(os.environ, self.automatic_environment()), \
             mock.patch.object(publish, "_automatic_scope"), mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish.store, "commit", side_effect=["e" * 40, "f" * 40]) as save, \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "deploy", return_value="91"), \
             mock.patch.object(publish, "_verify_live"):
            result = publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
        self.assertEqual(result["status"], "published")
        self.assertEqual(save.call_args_list[0].args[1], "c" * 40)
        self.assertEqual(save.call_args_list[1].args[1], "e" * 40)
        self.assertEqual(save.call_args_list[1].args[3]["previous"], plan["prior"])

    def test_known_live_candidate_activates_without_retain_or_another_pages_post(self):
        import copy
        work, record, plan, commit, restore = self.transaction()
        plan.update(snapshot="c" * 40, automatic=True, candidate_live=True)
        selected = {"releases": {}, "source_inputs": {"main": {}}}
        (work / "payload/selection.json").write_bytes(site.canonical(selected))
        record["payload_files"] = site.inventory(work / "payload")
        record["payload_files"].pop("composition.json")
        (work / "payload/composition.json").write_bytes(site.canonical(record))
        path = work / "prior-proof/site/_docs"
        path.mkdir(parents=True)
        (path / "versions.json").write_text('{}')
        saved = []

        def save(api, expected, folder, state):
            saved.append(copy.deepcopy(state))
            return "e" * 40

        marker = site.read_json(work / "site/docs-site.json")
        candidate_identity = {"kind": "composition", "marker": marker}

        # Preflight and promotion share the job workspace. The second proof must be fresh.
        proof = work / "retained-live-candidate"
        site.empty(proof)
        (proof / "preflight-proof").write_text("retained")

        def check_again(*args):
            site.empty(args[-1])
            return candidate_identity

        with mock.patch.dict(os.environ, self.automatic_environment()), \
             mock.patch.object(publish, "_automatic_scope"), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_verify_retained_live_candidate",
                               side_effect=check_again) as retained, \
             mock.patch.object(publish, "_retain_composition") as retain, \
             mock.patch.object(publish.store, "commit", side_effect=save), \
             mock.patch.object(publish.store, "restore") as restore, \
             mock.patch.object(publish, "_live_identity", return_value=True) as live, \
             mock.patch.object(publish, "deploy", return_value="unexpected-second-post") as deploy, \
             mock.patch.object(publish, "_wait_for_live") as wait, \
             mock.patch.object(publish, "_write_control",
                               wraps=publish._write_control) as write_control:
            result = publish._retain_and_deploy(
                record, plan, 9, work, self.api, candidate_id=11)
        self.assertEqual(result["status"], "published")
        self.assertEqual(len(saved), 1)
        self.assertEqual(saved[0]["current"], record["archive_sha256"])
        self.assertEqual(saved[0]["previous"], plan["prior"])
        self.assertNotIn("pending", saved[0])
        retained.assert_called_once()
        self.assertEqual((proof / "preflight-proof").read_text(), "retained")
        retain.assert_not_called()
        restore.assert_not_called()
        live.assert_called_once_with(candidate_identity)
        deploy.assert_not_called()
        wait.assert_not_called()
        self.assertEqual(write_control.call_args.args[0], work / "result.json")

    def test_sha_timeout_activates_the_exact_live_retained_candidate(self):
        import copy
        work, record, plan, commit, restore = self.transaction()
        plan.update(snapshot="c" * 40, automatic=True)
        selected = {"releases": {}, "source_inputs": {"main": {}}}
        (work / "payload/selection.json").write_bytes(site.canonical(selected))
        record["payload_files"] = site.inventory(work / "payload")
        record["payload_files"].pop("composition.json")
        (work / "payload/composition.json").write_bytes(site.canonical(record))
        path = work / "prior-proof/site/_docs"
        path.mkdir(parents=True)
        (path / "versions.json").write_text('{}')
        saved = []

        def save(api, expected, folder, state):
            saved.append(copy.deepcopy(state))
            return ("e" if len(saved) == 1 else "f") * 40

        def timeout(artifact_id, execution_commit, api, wait=None, receipt=None,
                    before_post=None):
            before_post()
            receipt.write_bytes(site.canonical({
                "deployment_id": execution_commit,
                "artifact_id": artifact_id,
                "execution_commit": execution_commit,
                "run_id": int(os.environ["GITHUB_RUN_ID"]),
                "attempt": int(os.environ["GITHUB_RUN_ATTEMPT"]),
            }))
            raise ValueError("Pages deployment timeout")

        marker = site.read_json(work / "site/docs-site.json")
        candidate_identity = {"kind": "composition", "marker": marker}
        with mock.patch.dict(os.environ, self.automatic_environment()), \
             mock.patch.object(publish, "_automatic_scope"), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish.store, "commit", side_effect=save), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(
                 publish, "_live_identity",
                 side_effect=lambda identity: identity == candidate_identity,
             ) as live, mock.patch.object(publish, "deploy", side_effect=timeout):
            result = publish._retain_and_deploy(
                record, plan, 9, work, self.api, candidate_id=11)
        self.assertEqual(result["status"], "published")
        self.assertEqual(saved[0]["pending"], record["archive_sha256"])
        self.assertEqual(saved[1]["current"], record["archive_sha256"])
        self.assertNotIn("pending", saved[1])
        live.assert_called_once_with(candidate_identity)
        self.api.call.assert_not_called()

    def test_promote_rechecks_an_exact_live_candidate_before_verified_retention(self):
        work = self.root / "promote-live-candidate"
        work.mkdir()
        marker = {"schema": 1, "manifest_sha256": "b" * 64,
                  "files": {"index.html": "c" * 64}}
        (work / "site").mkdir()
        (work / "site/docs-site.json").write_bytes(site.canonical(marker))
        record = {"archive_sha256": "a" * 64, "manifest_sha256": "b" * 64,
                  "base_snapshot_commit": "d" * 40}
        current = {"current": "e" * 64, "releases": {}}
        plan = {"record": record, "current": current, "snapshot": "d" * 40,
                "prior_identity": self.prior, "candidate_live": True, "automatic": True}
        publish._write_preflight_plan(work, plan)
        candidate_identity = {"kind": "composition", "marker": marker}
        with mock.patch.dict(os.environ, {"VERIFIED_CANDIDATE_ARTIFACT_ID": "11"}), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(
                 publish, "_live_identity",
                 side_effect=lambda identity: identity == candidate_identity,
             ) as live, mock.patch.object(publish, "_verified_previous"), \
             mock.patch.object(publish, "_verified_candidate"), \
             mock.patch.object(publish.site, "verify_site"), \
             mock.patch.object(publish.bcr_source, "digest", return_value=record["archive_sha256"]), \
             mock.patch.object(publish, "_retain_and_deploy",
                               return_value={"status": "published"}) as retain:
            self.assertEqual(publish.promote(work, 9, self.api)["status"], "published")
        self.assertEqual(live.call_args_list,
                         [mock.call(self.prior), mock.call(candidate_identity)])
        retain.assert_called_once()

        with mock.patch.dict(os.environ, {"VERIFIED_CANDIDATE_ARTIFACT_ID": "11"}), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "_verified_previous") as previous, \
             mock.patch.object(publish, "_retain_and_deploy") as retain, \
             self.assertRaisesRegex(ValueError, "live site changed after preflight"):
            publish.promote(work, 9, self.api)
        previous.assert_not_called()
        retain.assert_not_called()

    def test_pages_health_checks_detect_changed_version_index(self):
        marker = {"manifest_sha256": "a" * 64}
        with mock.patch.object(publish, "live_marker", return_value=marker), \
             mock.patch.object(publish, "_live_file", return_value=b'{}'), self.assertRaisesRegex(ValueError, "version manifest differs"):
            publish._verify_live("a" * 64, marker)


    def composed_for(self, base, name="composed"):
        """A folder with a site manifest for the address `base`."""
        folder = self.root / name
        (folder / "_docs").mkdir(parents=True)
        (folder / "_docs/versions.json").write_bytes(site.canonical({"base": base}))
        return folder

    def test_only_an_empty_new_address_replaces_the_live_prior(self):
        empty = {}
        rows = (("/donner/", empty, True), ("/donner/", {"index.html": b"other site"}, False),
                ("/donner/", {"docs-site.json": b"{}"}, False),
                ("/donner-svg/", empty, False), ("/elsewhere/", empty, False))
        for number, (base, served, expected) in enumerate(rows):
            def read(url, limit, *, deadline, allow_not_found, check_prefix):
                self.assertTrue(allow_not_found)
                return served.get(url.removeprefix("https://jwmcglynn.github.io/donner-svg/"))
            prior = self.composed_for(base, f"prior-{number}")
            with self.subTest(base=base, served=served), \
                 mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner-svg"), \
                 mock.patch.object(publish, "SITE_URL",
                                   "https://jwmcglynn.github.io/donner-svg/"), \
                 mock.patch.object(publish, "_read_site_url", side_effect=read):
                self.assertIs(publish._awaits_first_publication(prior), expected)

    def test_the_empty_address_is_no_reason_before_the_rename_or_after_an_error(self):
        prior = self.composed_for("/donner/")
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner"), \
             mock.patch.object(publish, "_read_site_url", return_value=None):
            self.assertFalse(publish._awaits_first_publication(prior))
            self.assertFalse(publish._awaits_first_publication(self.root / "missing"))
        unavailable = publish.urllib.error.HTTPError("", 503, "Service Unavailable", {}, None)
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner-svg"), \
             mock.patch.object(publish, "_site_pause"), \
             mock.patch.object(publish, "_https_response", side_effect=unavailable), \
             self.assertRaises(publish.urllib.error.HTTPError):
            publish._awaits_first_publication(prior)

    def renamed_preflights(self, name):
        """Run both preflights against a prior composed for the old address; return their plans."""
        current, selected, record, manifest = self.automatic_selection()
        record.update(archive_sha256="e" * 64, manifest_sha256="9" * 64,
                      previous_composition=current["current"])
        selected["previous_composition"] = current["current"]

        def fetch(expected, output):
            (output / "payload").mkdir()
            (output / "payload/selection.json").write_bytes(site.canonical(selected))
            (output / "site").mkdir()
            (output / "site/docs-site.json").write_bytes(
                site.canonical({"manifest_sha256": "9" * 64}))
            return record

        def previous(api, snapshot, prior, output):
            (output / "previous-pages").mkdir()
            (output / "previous-pages/artifact.tar").write_bytes(b"prior")
            path = output / "prior-proof/site/_docs"
            path.mkdir(parents=True)
            (path / "versions.json").write_bytes(site.canonical({**manifest, "base": "/donner/"}))
            return {}, self.prior

        automatic, manual = self.root / (name + "-automatic"), self.root / (name + "-manual")
        manual.mkdir()
        self.api.tip.return_value = "b" * 40
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish, "_live_identity", return_value=False):
            publish.preflight_auto("c" * 64, automatic, self.api)
            publish._preflight_record(record, current["current"], manual, self.api)
        return current, [automatic, manual]

    def test_the_first_publication_after_a_rename_passes_every_step(self):
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner-svg",
                             VERIFIED_CANDIDATE_ARTIFACT_ID="11"), \
             mock.patch.object(publish, "_read_site_url", return_value=None) as read:
            current, folders = self.renamed_preflights("empty")
            for work in folders:
                self.assertNotIn("candidate_live", publish._read_preflight_plan(work))

                def promote():
                    with mock.patch.object(publish.store, "index", return_value=current), \
                         mock.patch.object(publish, "_live_identity", return_value=False), \
                         mock.patch.object(publish, "_verified_previous"), \
                         mock.patch.object(publish, "_verified_candidate"), \
                         mock.patch.object(publish.site, "verify_site"), \
                         mock.patch.object(publish.bcr_source, "digest", return_value="e" * 64), \
                         mock.patch.object(publish, "_retain_and_deploy") as deploy:
                        try:
                            publish.promote(work, 9, self.api)
                        finally:
                            self.assertEqual(deploy.called, read.return_value is None)

                promote()
                read.return_value = b"something else"
                with self.assertRaisesRegex(ValueError, "live site changed after preflight"):
                    promote()
                read.return_value = None
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner-svg"), \
             mock.patch.object(publish, "_read_site_url", return_value=b"something else"), \
             self.assertRaisesRegex(ValueError, "current durable composition is not the live site"):
            self.renamed_preflights("occupied")

    def test_rollback_still_needs_the_live_prior_after_a_rename(self):
        prior = self.composed_for("/donner/", "rollback/prior-proof/site").parents[1]
        plan = {"rollback": True, "snapshot": "a" * 40, "current": {}, "record":
                {"archive_sha256": "e" * 64}, "prior": "f" * 64, "prior_identity": self.prior}
        publish._write_preflight_plan(prior, plan)
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner-svg"), \
             mock.patch.object(publish, "_read_site_url", return_value=None), \
             mock.patch.object(publish.store, "index", return_value={}), \
             mock.patch.object(publish, "_verified_previous"), \
             mock.patch.object(publish, "_verified_candidate"), \
             mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "deploy") as deploy, \
             self.assertRaisesRegex(ValueError, "live site changed after preflight"):
            publish.rollback(prior, 11, 9, self.api)
        deploy.assert_not_called()

    def test_rollback_preflight_still_needs_the_live_prior_after_a_rename(self):
        current = {"current": "f" * 64}

        def restore(api, snapshot, target, output):
            (output / "pages").mkdir(parents=True)
            (output / "pages/artifact.tar").write_bytes(b"site")
            base = "/donner/" if target == "f" * 64 else "/donner-svg/"
            self.composed_for(base, output.relative_to(self.root) / "site")
            return {}, {}

        missing = publish.urllib.error.HTTPError("", 404, "Not Found", {}, None)
        prior = {"manifest_sha256": "a" * 64, "files": {}}
        with mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner-svg"), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_restore_composition", side_effect=restore), \
             mock.patch.object(publish.site, "verify_site", return_value=prior), \
             mock.patch.object(publish, "_https_response", side_effect=missing):
            work = self.root / "rollback-preflight"
            with self.assertRaisesRegex(ValueError, "live site differs from prior"):
                publish.rollback_preflight("b" * 64, "c" * 40, "f" * 64, work, self.api)
            # The same state is the one that a publication accepts.
            self.assertTrue(publish._awaits_first_publication(work / "prior-proof/site"))
        self.assertFalse((work / "preflight.json").exists())

    def test_an_abandoned_publication_is_cleared_while_the_new_address_is_empty(self):
        for served in (None, b"something else"):
            work = self.root / ("cleared" if served is None else "occupied")
            self.composed_for("/donner/", work.name + "/prior/site")
            current = {"current": "f" * 64, "pending": "a" * 64}
            with self.subTest(served=served), \
                 mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/donner-svg"), \
                 mock.patch.object(publish, "_read_site_url", return_value=served), \
                 mock.patch.object(publish, "_pending_attempt_blocks", return_value=[]), \
                 mock.patch.object(publish.site, "verify_site", return_value={}), \
                 mock.patch.object(publish, "_verify_live",
                                   side_effect=ValueError("live composition differs")), \
                 mock.patch.object(publish.store, "index", return_value=current), \
                 mock.patch.object(publish, "_activate", return_value="b" * 40) as activate:
                def clear():
                    return publish._reconcile_abandoned_pending(
                        self.api, "a" * 40, current, "a" * 64, {}, self.record, [], work)
                if served is None:
                    self.assertEqual(clear(), ("b" * 40, {"current": "f" * 64}))
                else:
                    with self.assertRaisesRegex(ValueError, "live composition differs"):
                        clear()
                    activate.assert_not_called()

    def test_publication_needs_a_site_composed_for_the_current_address(self):
        record = {"artifact_id": 7, "artifact_digest": "sha256:" + "1" * 64, "run_id": 123,
                  "workflow_commit": "b" * 40, "archive_sha256": "2" * 64,
                  "manifest_sha256": "3" * 64}
        meta = {"name": "github-pages", "expired": False, "digest": record["artifact_digest"],
                "workflow_run": {"id": 123, "head_sha": "b" * 40}}
        for number, (base, name) in enumerate((
                ("/donner-svg/", "donner-svg"), ("/donner/", "donner"),
                ("/donner/", "donner-svg"), ("/donner-svg/", "donner"))):
            work = self.root / f"fetched-{number}"

            def unpack(archive, output):
                self.composed_for(base, work.name + "/site")

            with self.subTest(base=base, name=name), \
                 mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/" + name), \
                 mock.patch.object(publish, "github_json", return_value=meta), \
                 mock.patch.object(publish.candidate, "_download_checked"), \
                 mock.patch.object(publish.candidate, "_extract_verified"), \
                 mock.patch.object(publish, "attestation"), \
                 mock.patch.object(publish.site, "unpack", side_effect=unpack), \
                 mock.patch.object(publish.site, "verify_site"):
                if base == "/" + name + "/":
                    publish._fetch_pages(record, work)
                else:
                    with self.assertRaisesRegex(ValueError, "composed for another address"):
                        publish._fetch_pages(record, work)

    def test_rollback_needs_a_target_composed_for_the_current_address(self):
        current = {"current": "f" * 64}
        for number, (target_base, prior_base, name) in enumerate((
                ("/donner-svg/", "/donner-svg/", "donner-svg"),
                ("/donner-svg/", "/donner/", "donner-svg"),
                ("/donner/", "/donner-svg/", "donner-svg"),
                ("/donner/", "/donner/", "donner-svg"),
                ("/donner/", "/donner/", "donner"),
                ("/donner-svg/", "/donner/", "donner"))):
            work = self.root / f"rollback-{number}"

            def restore(api, snapshot, composition, output):
                (output / "pages").mkdir(parents=True)
                (output / "pages/artifact.tar").write_bytes(composition.encode())
                self.composed_for(target_base if composition == "b" * 64 else prior_base,
                                  output.relative_to(self.root) / "site")
                return {"archive_sha256": composition}, {}

            with self.subTest(target=target_base, prior=prior_base, name=name), \
                 mock.patch.dict(os.environ, GITHUB_REPOSITORY="jwmcglynn/" + name), \
                 mock.patch.object(publish.store, "index", return_value=current), \
                 mock.patch.object(publish.store, "commit") as commit, \
                 mock.patch.object(publish, "_restore_composition", side_effect=restore), \
                 mock.patch.object(publish.site, "verify_site", return_value={}), \
                 mock.patch.object(publish, "_live_identity", return_value=True), \
                 mock.patch.object(publish, "deploy") as deploy:
                def admit():
                    publish.rollback_preflight("b" * 64, "c" * 40, "f" * 64, work, self.api)
                if target_base == "/" + name + "/":
                    admit()
                    self.assertEqual(publish._read_preflight_plan(work)["record"],
                                     {"archive_sha256": "b" * 64})
                    self.assertEqual((work / "pages/artifact.tar").read_bytes(), b"b" * 64)
                else:
                    with self.assertRaisesRegex(ValueError, "compose it again and publish"):
                        admit()
                    # The workflow uploads and deploys only what lies beside the plan.
                    self.assertEqual([path.name for path in work.iterdir()], ["target"])
                deploy.assert_not_called()
                commit.assert_not_called()

    def root_layouts(self):
        """One composition with root redirects and with a full root copy, as older ones have."""
        from tools import docs_fixture
        inputs = self.root / "inputs"
        inputs.mkdir()
        sources = {"0.8.0": docs_fixture.source(inputs, "release"),
                   "main": docs_fixture.source(inputs, "main")}
        redirects, copied = inputs / "redirects", inputs / "copied"
        marker = site.compose(sources, "0.8.0", redirects)
        shutil.copytree(redirects, copied)
        shutil.copytree(copied / "0.8.0", copied, dirs_exist_ok=True)
        (copied / "docs-site.json").unlink()
        (copied / "docs-site.json").write_bytes(
            site.canonical({**marker, "files": site.inventory(copied)}))
        return sources, {site.pack(folder, inputs / (folder.name + ".tar")): folder
                         for folder in (copied, redirects)}

    def test_root_redirects_and_an_older_root_copy_can_replace_each_other(self):
        sources, folders = self.root_layouts()
        copied, redirects = folders
        self.assertNotEqual((folders[copied] / "index.html").read_bytes(),
                            (folders[redirects] / "index.html").read_bytes())
        live = {}

        def not_live(seconds):
            self.fail("the live site was not recognized")

        def read(url, limit, **options):
            return (live["folder"] / url.removeprefix(publish.SITE_URL)).read_bytes()

        def restore(api, snapshot, target, output):
            (output / "pages").mkdir(parents=True)
            archive = output / "pages/artifact.tar"
            shutil.copyfile(folders[target].with_suffix(".tar"), archive)
            site.unpack(archive, output / "site")
            site.verify_site(output / "site")
            return record, {}

        for name, prior, target in (("forward", copied, redirects), ("back", redirects, copied)):
            manifest = site.read_json(folders[target] / "docs-site.json")["manifest_sha256"]
            record = {"base_snapshot_commit": "a" * 40, "previous_composition": prior,
                      "archive_sha256": target, "manifest_sha256": manifest, "bootstrap": None}
            releases = {"0.8.0": {"identity": sources["0.8.0"][1]}}
            current = {"current": prior, "releases": releases}
            selected = {"base_snapshot_commit": "a" * 40, "previous_composition": prior,
                        "bootstrap": None, "releases": releases,
                        "source_inputs": {key: value[1] for key, value in sources.items()}}

            def fetch(expected, output):
                (output / "payload").mkdir()
                (output / "payload/selection.json").write_bytes(site.canonical(selected))
                return record

            def publish_manually(work):
                work.mkdir()
                publish._preflight_record(record, prior, work, self.api)

            preflights = {
                "manual": publish_manually,
                "automatic": lambda work: publish.preflight_auto("c" * 64, work, self.api),
                "rollback": lambda work: publish.rollback_preflight(
                    target, "a" * 40, prior, work, self.api)}
            for kind, preflight in preflights.items():
                work = self.root / (name + "-" + kind)
                live["folder"] = folders[prior]
                with self.subTest(direction=name, kind=kind), \
                     mock.patch.object(publish.store, "index", return_value=current), \
                     mock.patch.object(publish, "_restore_composition", side_effect=restore), \
                     mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
                     mock.patch.object(publish, "_verify_auto_source"), \
                     mock.patch.object(publish, "_source_order", return_value=True), \
                     mock.patch.object(publish, "_read_site_url", side_effect=read):
                    preflight(work)
                    before = publish._read_preflight_plan(work)["prior_identity"]
                    site.validate_pages_archive(work / "previous-pages/artifact.tar")
                    after = {"kind": "composition",
                             "marker": site.read_json(folders[target] / "docs-site.json")}
                    self.assertFalse(publish._live_identity(after))
                    live["folder"] = folders[target]
                    publish._wait_for_live(after, wait=not_live)
                    self.assertFalse(publish._live_identity(before))
                    # Recovery puts the prior archive back and waits for the same identity.
                    live["folder"] = folders[prior]
                    publish._wait_for_live(before, wait=not_live)

    def pending_fixture(self):
        work, record, selected, durable, approved, api, current = self.recovery_fixture()
        candidate = record["archive_sha256"]
        current.update(current="f" * 64, pending=candidate)
        selected.update(base_snapshot_commit="a" * 40, previous_composition="f" * 64)
        record.update(run_id=456, attempt=1, base_snapshot_commit="a" * 40,
                      previous_composition="f" * 64)
        source = selected["source_inputs"]["main"]
        manifest = {"versions": {"0.8.0": {"identity": source}, "main": {"identity": source}}}
        origin = {"id": 456, "run_attempt": 1, "path": publish.WORKFLOW, "event": "workflow_run",
                  "head_branch": "main", "head_sha": record["workflow_commit"], "status": "completed",
                  "conclusion": "success", "repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"}}
        marker = site.verify_site(work / "site")
        def restore(api, snapshot, target, output):
            path = output / "site/_docs"
            path.mkdir(parents=True)
            (path / "versions.json").write_bytes(site.canonical(manifest))
            return record, selected
        return current, record, origin, marker, restore

    def pending_result(self, current, record, phase, *, attempt=1, artifact_id=11):
        return {"evidence_schema": publish.PUBLICATION_EVIDENCE_SCHEMA,
                "deployment_phase": phase, "candidate": record["archive_sha256"],
                "prior": current["current"], "snapshot_commit": "a" * 40,
                "run_id": record["run_id"], "attempt": attempt,
                "artifact_id": artifact_id, "execution_commit": record["workflow_commit"]}

    def test_next_run_finishes_verified_healthy_pending_activation_without_deploying(self):
        current, record, origin, marker, restore = self.pending_fixture()
        with mock.patch.object(publish, "_restore_composition", side_effect=restore), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_verify_retained_auto_source"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish.site, "verify_site", return_value=marker), \
             mock.patch.object(publish, "_verify_live") as live, \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_activate", return_value="b" * 40) as activate, \
             mock.patch.object(publish, "deploy") as deploy, \
             mock.patch.object(publish, "_write_control",
                               wraps=publish._write_control) as write_control:
            snapshot, state = publish._reconcile_pending(self.api, "a" * 40, current, self.root / "next")
        self.assertEqual(snapshot, "b" * 40)
        self.assertEqual(state["current"], record["archive_sha256"])
        self.assertEqual(state["previous"], current["current"])
        self.assertNotIn("pending", state)
        self.assertEqual(state["releases"], current["releases"])
        live.assert_called_once_with(record["manifest_sha256"], marker)
        activate.assert_called_once()
        deploy.assert_not_called()
        self.assertEqual(write_control.call_args.args[0], self.root / "recovery.json")

    def test_pending_recovery_rejects_manual_origin_or_unverified_live_candidate(self):
        for event in ("workflow_dispatch", "workflow_run"):
            with self.subTest(event=event):
                current, record, origin, marker, restore = self.pending_fixture()
                origin["event"] = event
                with mock.patch.object(publish, "_restore_composition", side_effect=restore), \
                     mock.patch.object(publish, "github_json", return_value=origin), \
                     mock.patch.object(publish, "_verify_retained_auto_source"), \
                     mock.patch.object(publish, "_verify_retained_release"), \
                     mock.patch.object(publish, "_source_order", return_value=True), \
                     mock.patch.object(publish.site, "verify_site", return_value=marker), \
                     mock.patch.object(publish, "_verify_live", side_effect=ValueError("live composition differs")), \
                     mock.patch.object(publish, "_activate") as activate, \
                     self.assertRaises(ValueError):
                    publish._reconcile_pending(self.api, "a" * 40, current, self.root / ("next-" + event))
                activate.assert_not_called()
                self.api.call.assert_not_called()
                # The fixture uses a fixed directory; keep independent cases in fresh setup.
                if event == "workflow_dispatch":
                    import shutil
                    shutil.rmtree(self.root / "recovery")

    def _abandoned_pending_mocks(self, current, record, marker, restore, evidence_files):
        prior_record = {**record, "archive_sha256": current["current"], "manifest_sha256": "9" * 64}
        prior_marker = {**marker, "manifest_sha256": prior_record["manifest_sha256"]}

        def restore_pair(api, snapshot, target, output):
            restored_record, selected = restore(api, snapshot, target, output)
            return (prior_record, selected) if target == current["current"] else (restored_record, selected)

        def verify_site_pair(site_dir, expected_manifest):
            return prior_marker if expected_manifest == prior_record["manifest_sha256"] else marker

        def verify_live_pair(expected_manifest, expected_marker):
            if expected_manifest != prior_record["manifest_sha256"]:
                raise ValueError("live composition differs")

        def fetch_evidence(run_id, attempt, work):
            evidence = work / "evidence"
            evidence.mkdir(parents=True, exist_ok=True)
            for name, payload in evidence_files.items():
                (evidence / name).write_bytes(site.canonical(payload))
            return evidence

        return restore_pair, verify_site_pair, verify_live_pair, fetch_evidence

    def test_pending_recovery_clears_abandoned_failed_pending_when_prior_is_still_live(self):
        current, record, origin, marker, restore = self.pending_fixture()
        current["previous"] = "e" * 64
        preflight = {"automatic": True, "record": record, "prior": current["current"]}

        # 1. Positive pre-POST evidence, with no request intent or deployment receipt.
        origin_pre = {**origin, "conclusion": "failure"}
        pre_post = self.pending_result(current, record, "pre-post")
        restore_pair, verify_site_pair, verify_live_pair, fetch_evidence = self._abandoned_pending_mocks(
            current, record, marker, restore,
            {"preflight.json": preflight, "result.json": pre_post})
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json", return_value=origin_pre), \
             mock.patch.object(publish, "_fetch_pending_evidence", side_effect=fetch_evidence), \
             mock.patch.object(publish, "_verify_retained_auto_source"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish.site, "verify_site", side_effect=verify_site_pair), \
             mock.patch.object(publish, "_verify_live", side_effect=verify_live_pair) as live, \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_activate", return_value="d" * 40) as activate, \
             mock.patch.object(publish, "_write_control",
                               wraps=publish._write_control) as write_control:
            snapshot, state = publish._reconcile_pending(self.api, "a" * 40, current, self.root / "abandoned-pre")
        self.assertEqual(snapshot, "d" * 40)
        self.assertEqual(state["current"], current["current"])
        self.assertEqual(state["previous"], current["previous"])
        self.assertEqual(state["releases"], current["releases"])
        self.assertNotIn("pending", state)
        self.assertEqual(live.call_count, 2)
        activate.assert_called_once()
        self.assertEqual(write_control.call_args.args[0], self.root / "recovery.json")
        self.assertEqual(site.read_json(self.root / "recovery.json"), {
            "status": "cleared",
            "abandoned_candidate": record["archive_sha256"],
            "current": current["current"],
            "snapshot_commit": "d" * 40,
        })

        # 2. Terminal failed Pages deployment on rerun attempt 2.
        origin_first = {**origin, "conclusion": "failure"}
        origin_rerun = {**origin, "run_attempt": 2, "conclusion": "cancelled"}
        receipt = {"deployment_id": "dep-123", "artifact_id": 11,
                   "execution_commit": record["workflow_commit"],
                   "run_id": record["run_id"], "attempt": 2}
        request = self.pending_result(current, record, "request-accepted", attempt=2)
        restore_pair, verify_site_pair, verify_live_pair, _ = self._abandoned_pending_mocks(
            current, record, marker, restore,
            {"preflight.json": preflight, "candidate-deployment.json": receipt,
             "result.json": request})

        def fetch_evidence(run_id, attempt, work):
            files = ({"preflight.json": preflight, "result.json": pre_post}
                     if attempt == 1 else
                     {"preflight.json": preflight, "candidate-deployment.json": receipt,
                      "result.json": request})
            evidence = work / "evidence"
            evidence.mkdir(parents=True, exist_ok=True)
            for name, payload in files.items():
                (evidence / name).write_bytes(site.canonical(payload))
            return evidence

        self.api.call.return_value = {"status": "deployment_failed"}
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json",
                               side_effect=[{"run_attempt": 2}, origin_first, origin_rerun]), \
             mock.patch.object(publish, "_fetch_pending_evidence", side_effect=fetch_evidence) as fetched, \
             mock.patch.object(publish, "_verify_retained_auto_source"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish.site, "verify_site", side_effect=verify_site_pair), \
             mock.patch.object(publish, "_verify_live", side_effect=verify_live_pair), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_activate", return_value="e" * 40):
            snapshot, state = publish._reconcile_pending(self.api, "a" * 40, current, self.root / "abandoned-rerun")
        self.assertEqual(snapshot, "e" * 40)
        self.assertNotIn("pending", state)
        self.assertEqual(fetched.call_args.args[1], 2)

    def test_terminal_attempts_are_bound_to_their_own_pending_commits(self):
        current, record, origin, _, _ = self.pending_fixture()
        prior = {key: value for key, value in current.items() if key != "pending"}
        active = "e" * 40
        first = "b" * 40
        stage_parent = "c" * 40
        origins = [({**origin, "run_attempt": attempt, "conclusion": "failure"}, attempt)
                   for attempt in (1, 2)]

        def evidence(run_id, attempt, work):
            folder = work / "evidence"
            folder.mkdir(parents=True)
            plan = {"automatic": True, "record": record, "prior": current["current"],
                    "current": prior, "snapshot": stage_parent if attempt == 1 else "d" * 40}
            result = self.pending_result(current, record, "request-accepted",
                                         attempt=attempt, artifact_id=10 + attempt)
            result.update(snapshot_commit="d" * 40 if attempt == 1 else active,
                          pending_snapshot_commit=first if attempt == 1 else active)
            receipt = {"deployment_id": f"deployment-{attempt}", "artifact_id": 10 + attempt,
                       "attempt": attempt, "execution_commit": record["workflow_commit"],
                       "run_id": run_id}
            for name, data in (("preflight", plan), ("result", result),
                               ("candidate-deployment", receipt)):
                (folder / (name + ".json")).write_bytes(site.canonical(data))
            return folder

        def metadata(path):
            if path.endswith(f"/commits/{first}"):
                return {"sha": first, "parents": [{"sha": stage_parent}]}
            self.assertTrue(path.endswith(f"/compare/{first}...{active}"))
            return {"status": "ahead", "merge_base_commit": {"sha": first}}

        def stored(api, commit):
            self.assertIn(commit, (stage_parent, first))
            return current if commit == first else prior

        self.api.call.return_value = {"status": "deployment_failed"}
        with mock.patch.object(publish, "_fetch_pending_evidence", side_effect=evidence), \
             mock.patch.object(publish, "github_json", side_effect=metadata), \
             mock.patch.object(publish.store, "read_index", side_effect=stored) as read_index:
            blocks = publish._pending_attempt_blocks(
                self.api, record, current, active, origins, self.root / "history")
        self.assertEqual(blocks, [])
        read_index.assert_any_call(self.api, first)
        self.assertEqual(self.api.call.call_args_list, [
            mock.call(publish.store.REPO + f"/pages/deployments/deployment-{attempt}")
            for attempt in (1, 2)])

    def test_historical_evidence_cannot_authorize_a_different_pending_publication(self):
        prior = {"current": "f" * 64, "previous": None, "schema": 1, "releases": {}}
        current = {**prior, "pending": "a" * 64}
        historical, parent, snapshot = "b" * 40, "c" * 40, "e" * 40
        result = {"snapshot_commit": "d" * 40, "pending_snapshot_commit": historical}
        publish._write_preflight_plan(self.root, {"current": prior, "snapshot": parent})
        commit = {"sha": historical, "parents": [{"sha": parent}]}
        related = {"status": "ahead", "merge_base_commit": {"sha": historical}}
        cases = [
            (False, commit, related, current, "latest request"),
            (True, {**commit, "parents": []}, related, current, "unexpected parent"),
            (True, commit, {**related, "status": "diverged"}, current, "outside"),
            (True, commit, related, {**current, "pending": "e" * 64}, "index does not match"),
        ]
        for earlier, metadata, comparison, archived, message in cases:
            with self.subTest(message=message), \
                 mock.patch.object(publish, "github_json", side_effect=[metadata, comparison]), \
                 mock.patch.object(publish.store, "read_index", side_effect=[prior, archived]), \
                 self.assertRaisesRegex(ValueError, message):
                publish._verified_retention_commit(
                    self.api, self.root, result, current, snapshot, historical=earlier)

    def test_pending_recovery_rejects_ambiguous_or_in_flight_abandoned_pending(self):
        current, record, origin, marker, restore = self.pending_fixture()
        preflight = {"automatic": True, "record": record, "prior": current["current"]}
        receipt = {"deployment_id": "dep-123", "artifact_id": 11,
                   "execution_commit": record["workflow_commit"],
                   "run_id": record["run_id"], "attempt": 1}
        pre_post = self.pending_result(current, record, "pre-post")
        intent = self.pending_result(current, record, "request-intent")
        accepted = self.pending_result(current, record, "request-accepted")
        cases = [
            ("success", {"preflight.json": preflight, "result.json": pre_post},
             None, "terminal failure conclusion"),
            ("cancelled", {"preflight.json": preflight, "result.json": intent},
             None, "intent but no bound response"),
            ("failure", {"preflight.json": preflight, "result.json": {"status": "recovery-required"}},
             None, "stage evidence differs"),
            ("failure", {"preflight.json": preflight, "candidate-deployment.json": receipt,
                         "result.json": accepted},
             "building", "terminal failed state"),
            ("failure", {"preflight.json": preflight, "candidate-deployment.json": receipt,
                         "result.json": accepted},
             "succeed", "terminal failed state"),
        ]
        for idx, (conclusion, files, deploy_state, message) in enumerate(cases):
            with self.subTest(conclusion=conclusion, deploy_state=deploy_state):
                origin_case = {**origin, "conclusion": conclusion}
                restore_pair, verify_site_pair, verify_live_pair, fetch_evidence = self._abandoned_pending_mocks(
                    current, record, marker, restore, files)
                self.api.call.return_value = {"status": deploy_state} if deploy_state else {}
                with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
                     mock.patch.object(publish, "github_json", return_value=origin_case), \
                     mock.patch.object(publish, "_fetch_pending_evidence", side_effect=fetch_evidence), \
                     mock.patch.object(publish, "_verify_retained_auto_source"), \
                     mock.patch.object(publish, "_verify_retained_release"), \
                     mock.patch.object(publish, "_source_order", return_value=True), \
                     mock.patch.object(publish.site, "verify_site", side_effect=verify_site_pair), \
                     mock.patch.object(publish, "_verify_live", side_effect=verify_live_pair), \
                     mock.patch.object(publish, "_activate") as activate, \
                     self.assertRaisesRegex(ValueError, message):
                    publish._reconcile_pending(self.api, "a" * 40, current, self.root / f"reject-{idx}")
                activate.assert_not_called()

    def test_sha_pending_with_live_prior_records_recovery_required_without_writes(self):
        current, record, origin, marker, restore = self.pending_fixture()
        origin = {**origin, "conclusion": "failure"}
        preflight = {"automatic": True, "record": record, "prior": current["current"]}
        receipt = {"deployment_id": record["workflow_commit"], "artifact_id": 11,
                   "execution_commit": record["workflow_commit"]}
        result = {"candidate": record["archive_sha256"], "prior": current["current"],
                  "snapshot_commit": "a" * 40, "status": "recovery-required"}
        restore_pair, verify_site_pair, verify_live_pair, fetch_evidence = (
            self._abandoned_pending_mocks(
                current, record, marker, restore,
                {"preflight.json": preflight, "candidate-deployment.json": receipt,
                 "result.json": result}))
        self.api.call.return_value = {"status": ""}
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_fetch_pending_evidence", side_effect=fetch_evidence), \
             mock.patch.object(publish, "_verify_retained_auto_source"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish.site, "verify_site", side_effect=verify_site_pair), \
             mock.patch.object(publish, "_verify_live", side_effect=verify_live_pair), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish.store, "commit") as commit, \
             mock.patch.object(publish, "deploy") as deploy, \
             self.assertRaisesRegex(ValueError, "SHA Pages request remains ambiguous"):
            publish._reconcile_pending(self.api, "a" * 40, current, self.root / "sha-pending")
        commit.assert_not_called()
        deploy.assert_not_called()
        recovery = site.read_json(self.root / "recovery.json")
        self.assertEqual(recovery["status"], "recovery-required")
        self.assertEqual(recovery["reason"], "ambiguous-sha-pages-handle")
        self.assertEqual(recovery["candidate"], record["archive_sha256"])
        self.assertEqual(recovery["current"], current["current"])
        self.assertEqual(recovery["snapshot_commit"], "a" * 40)
        self.assertEqual(recovery["run_id"], record["run_id"])
        self.assertEqual(recovery["attempt"], record["attempt"])
        self.assertEqual(recovery["deployment_id"], record["workflow_commit"])

    def _reconcile_stale_sha_pending(self, name, *, started="2026-12-12T18:59:46Z", status="",
                                     origin_changes=None, shared_handle=False,
                                     prior_live=True, listing=None, archive=b""):
        """Runs reconciliation for a legacy SHA-handle pending request whose run ended earlier.

        With `listing` (an artifact listing, or an error to raise for it) the evidence comes
        through the real artifact fetch, and `archive` is what the download returns.
        Returns the raised error (or the reconciled state), the activation mock and recovery.json.
        """
        shutil.rmtree(self.root / "recovery", ignore_errors=True)  # The fixture's fixed directory.
        current, record, origin, marker, restore = self.pending_fixture()
        origin = {**origin, "conclusion": "failure", "updated_at": "2026-12-11T18:59:46Z",
                  **(origin_changes or {})}
        preflight = {"automatic": True, "record": record, "prior": current["current"]}
        receipt = {"deployment_id": record["workflow_commit"], "artifact_id": 11,
                   "execution_commit": record["workflow_commit"]}
        result = {"candidate": record["archive_sha256"], "prior": current["current"],
                  "snapshot_commit": "a" * 40, "status": "recovery-required"}
        restore_pair, verify_site_pair, verify_live_pair, fetch_evidence = (
            self._abandoned_pending_mocks(
                current, record, marker, restore,
                {"preflight.json": preflight, "candidate-deployment.json": receipt,
                 "result.json": result}))

        def restore_prior(api, snapshot, target, output):
            restored, selected = restore_pair(api, snapshot, target, output)
            if target == current["current"]:
                restored = {**restored, "workflow_commit": (
                    record["workflow_commit"] if shared_handle else "9" * 40)}
                if shared_handle is None:
                    del restored["workflow_commit"]
            return restored, selected

        def metadata(path):
            if path.endswith("/actions/runs/123/attempts/1"):
                if isinstance(started, Exception):
                    raise started
                return {"run_started_at": started} if started else {}
            if "/artifacts?" in path:
                if isinstance(listing, Exception):
                    raise listing
                return listing
            return origin

        def verify_live(expected_manifest, expected_marker):
            if not prior_live:
                raise ValueError("live composition differs")
            verify_live_pair(expected_manifest, expected_marker)

        if isinstance(status, Exception):
            self.api.call.side_effect = status
        else:
            self.api.call.side_effect = None
            self.api.call.return_value = {"status": status}
        work = self.root / name
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_prior), \
             mock.patch.object(publish, "github_json", side_effect=metadata), \
             mock.patch.object(publish, "_fetch_pending_evidence",
                               **({"side_effect": fetch_evidence} if listing is None
                                  else {"wraps": publish._fetch_pending_evidence})), \
             mock.patch.object(publish, "download",
                               side_effect=lambda _, output: output.write_bytes(archive)), \
             mock.patch.object(publish, "_verify_retained_auto_source"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish.site, "verify_site", side_effect=verify_site_pair), \
             mock.patch.object(publish, "_verify_live", side_effect=verify_live), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_activate", return_value="d" * 40) as activate, \
             mock.patch.object(publish, "deploy") as deploy:
            try:
                outcome = publish._reconcile_pending(self.api, "a" * 40, current, work / "attempt")
            except ValueError as error:
                outcome = error
        self.api.call.side_effect = None
        deploy.assert_not_called()
        recovery = (site.read_json(work / "recovery.json")
                    if (work / "recovery.json").exists() else None)
        return outcome, activate, recovery, current, record

    def test_sha_pending_clears_once_its_pages_request_window_has_closed(self):
        cases = (("untracked", "", False),
                 ("failed", "deployment_failed", False),
                 # The verified live prior was published under the same build version.
                 ("shared-handle", "succeed", True))
        for name, status, shared_handle in cases:
            with self.subTest(name):
                outcome, activate, recovery, current, record = self._reconcile_stale_sha_pending(
                    "closed-" + name, status=status, shared_handle=shared_handle)
                expected = {key: value for key, value in current.items() if key != "pending"}
                self.assertEqual(outcome, ("d" * 40, expected))
                activate.assert_called_once()
                self.assertEqual(activate.call_args.args[1], "a" * 40)
                self.assertEqual(activate.call_args.args[3], expected)
                self.assertEqual(recovery, {
                    "status": "cleared",
                    "abandoned_candidate": record["archive_sha256"],
                    "current": current["current"],
                    "snapshot_commit": "d" * 40,
                    "proof": "pages-request-window-closed",
                    "unproven_reason": "ambiguous-sha-pages-handle",
                    "request_window_closed": "2026-12-12T18:59:46Z",
                    "pages_status": status,
                })

    @staticmethod
    def _evidence_archive(*members):
        data = io.BytesIO()
        with zipfile.ZipFile(data, "w") as zipped:
            for name, payload in members:
                zipped.writestr(name, payload if isinstance(payload, bytes)
                                else site.canonical(payload))
        return data.getvalue()

    @staticmethod
    def _evidence_listing(archive, *, count=1, **changes):
        entry = {"name": "docs-automatic-evidence-1", "expired": False, "id": 21,
                 "digest": "sha256:" + hashlib.sha256(archive).hexdigest(), **changes}
        return {"artifacts": [entry] * count, "total_count": count}

    def test_expired_attempt_evidence_does_not_wedge_a_closed_pages_request_window(self):
        # GitHub's complete listing shows that no evidence can be retrieved: expired, or none.
        absent = (("expired", self._evidence_listing(b"", expired=True)),
                  ("never-uploaded", {"artifacts": [], "total_count": 0}))
        for name, listing in absent:
            with self.subTest(name=name):
                outcome, activate, recovery, _, _ = self._reconcile_stale_sha_pending(
                    "closed-" + name, listing=listing)
                self.assertEqual(outcome[0], "d" * 40)
                self.assertNotIn("pending", outcome[1])
                activate.assert_called_once()
                self.assertEqual(recovery["proof"], "pages-request-window-closed")
                self.assertEqual(recovery["unproven_reason"],
                                 "pending-attempt-evidence-unreadable")
        outcome, activate, recovery, _, _ = self._reconcile_stale_sha_pending(
            "open-no-evidence", listing=absent[0][1], started="2026-12-12T18:59:45Z")
        self.assertIsInstance(outcome, publish.PendingRecoveryBlocked)
        activate.assert_not_called()
        self.assertEqual(recovery["reason"], "pending-attempt-evidence-unreadable")

    def test_closed_window_clears_from_fetched_evidence_that_names_only_the_build_version(self):
        _, record, _, _, _ = self.pending_fixture()
        handle = record["workflow_commit"]
        archive = self._evidence_archive(
            ("preflight.json", {"automatic": True}),
            ("candidate-deployment.json", {"deployment_id": handle, "execution_commit": handle}),
            ("result.json", {"status": "recovery-required"}))
        outcome, activate, recovery, _, _ = self._reconcile_stale_sha_pending(
            "fetched", listing=self._evidence_listing(archive), archive=archive)
        self.assertEqual(outcome[0], "d" * 40)
        activate.assert_called_once()
        self.assertEqual(recovery["proof"], "pages-request-window-closed")

    def test_closed_window_stays_blocked_while_attempt_evidence_is_not_known_in_full(self):
        # A failed listing, download or extraction may hide a retained deployment handle.
        result = ("result.json", {"status": "recovery-required"})
        whole = self._evidence_archive(
            result, ("candidate-deployment.json", {"deployment_id": "deployment-7"}))
        # The second member is refused after the first has been written.
        partial = self._evidence_archive(result, ("unsafe name.json", {}))
        cases = (
            ("listing-unreadable", OSError("listing read failed"), whole),
            ("listing-truncated", {**self._evidence_listing(whole), "total_count": 101}, whole),
            ("listing-expiry-malformed", self._evidence_listing(whole, expired=None), whole),
            ("listing-name-malformed", {"artifacts": [{"expired": False}], "total_count": 1},
             whole),
            ("two-artifacts-one-name", self._evidence_listing(whole, count=2), whole),
            ("artifact-identity-invalid", self._evidence_listing(whole, id=0), whole),
            ("digest-mismatch", self._evidence_listing(b"other"), whole),
            ("download-empty", self._evidence_listing(whole), b""),
            ("archive-corrupt", self._evidence_listing(b"not a zip"), b"not a zip"),
            ("extraction-partial", self._evidence_listing(partial), partial),
        )
        for name, listing, archive in cases:
            with self.subTest(name=name):
                outcome, activate, recovery, _, _ = self._reconcile_stale_sha_pending(
                    name, listing=listing, archive=archive)
                self.assertIsInstance(outcome, publish.PendingRecoveryBlocked)
                activate.assert_not_called()
                self.assertEqual(
                    (recovery["status"], recovery["reason"], recovery["attempt"]),
                    ("recovery-required", "pending-attempt-evidence-unreadable", 1))
                self.assertNotIn("request_window_closes", recovery)
                # Nothing from an incomplete extraction is left where evidence is read.
                self.assertFalse((self.root / name / "attempt/attempt-1/evidence").exists())

    def test_sha_pending_stays_blocked_while_its_pages_request_could_still_cut_over(self):
        cases = (
            ("window-open", {"started": "2026-12-12T18:59:45Z"}),
            ("this-run-time-missing", {"started": None}),
            ("this-run-unreadable", {"started": OSError("run read failed")}),
            ("in-flight", {"status": "syncing_files"}),
            ("attempt-error", {"status": "deployment_attempt_error"}),
            ("success-without-prior-handle", {"status": "succeed", "shared_handle": None}),
            ("startup-failure", {"origin_changes": {"conclusion": "startup_failure"}}),
            ("unexplained-success", {"status": "succeed"}),
            ("unknown-status", {"status": "queued"}),
            ("status-missing", {"status": None}),
            ("status-unreadable", {"status": OSError("status read failed")}),
            ("run-succeeded", {"origin_changes": {"conclusion": "success"}}),
            ("completion-time-missing", {"origin_changes": {"updated_at": None}}),
            ("completion-time-malformed", {"origin_changes": {"updated_at": "2026-12-11 18:59"}}),
        )
        for name, changes in cases:
            with self.subTest(name):
                outcome, activate, recovery, current, record = self._reconcile_stale_sha_pending(
                    "open-" + name, **changes)
                self.assertIsInstance(outcome, publish.PendingRecoveryBlocked)
                activate.assert_not_called()
                self.assertEqual(recovery["status"], "recovery-required")
                self.assertEqual(recovery["candidate"], record["archive_sha256"])
                self.assertNotIn("proof", recovery)
                # Only a window that is still open names when it closes.
                self.assertEqual(recovery.get("request_window_closes"),
                                 "2026-12-12T18:59:46Z" if name == "window-open" else None)

    def test_closed_window_stays_blocked_while_any_attempt_retains_an_unfailed_handle(self):
        # Each case: Pages status of the rerun's handle, how the rerun's retained files differ, and
        # the recovery reason (None when the pending record clears).
        blocked = "pages-request-not-terminal-failure"
        cases = (
            ("active", "updating_pages", {}, blocked),
            ("failed", "deployment_failed", {}, None),
            # The handle counts even when the attempt's other evidence is missing or invalid.
            ("active-without-result", "updating_pages", {"result.json": None}, blocked),
            ("succeeded-without-result", "succeed", {"result.json": None}, blocked),
            ("failed-without-result", "deployment_failed", {"result.json": None}, None),
            ("active-with-unbound-receipt", "updating_pages",
             {"candidate-deployment.json": {"deployment_id": "deployment-7"}}, blocked),
            ("active-handle-in-result-only", "updating_pages",
             {"candidate-deployment.json": None,
              "result.json": {"deployment_id": "deployment-7"}}, blocked),
            ("status-unreadable", OSError("status read failed"), {"result.json": None},
             "pages-status-unreadable"),
            ("status-empty", "", {"result.json": None}, "pages-status-malformed"),
            ("handle-invalid", "deployment_failed",
             {"candidate-deployment.json": {"deployment_id": 7}}, "deployment-receipt-mismatch"),
            ("receipt-unreadable", "deployment_failed",
             {"candidate-deployment.json": b"{"}, "pending-attempt-evidence-unreadable"),
        )
        for name, state, changes, reason in cases:
            with self.subTest(name=name):
                shutil.rmtree(self.root / "recovery", ignore_errors=True)
                current, record, origin, marker, restore = self.pending_fixture()
                handle = record["workflow_commit"]
                origin = {**origin, "conclusion": "failure", "updated_at": "2026-12-11T18:59:46Z"}
                preflight = {"automatic": True, "record": record, "prior": current["current"]}
                # Attempt 1 left a legacy SHA receipt; the rerun holds a bound non-SHA handle.
                first = {"preflight.json": preflight,
                         "candidate-deployment.json": {
                             "deployment_id": handle, "artifact_id": 11,
                             "execution_commit": handle},
                         "result.json": {"status": "recovery-required"}}
                rerun = {"preflight.json": preflight,
                         "candidate-deployment.json": {
                             "deployment_id": "deployment-7", "artifact_id": 11,
                             "execution_commit": handle, "run_id": record["run_id"],
                             "attempt": 2},
                         "result.json": self.pending_result(
                             current, record, "request-accepted", attempt=2),
                         **changes}
                restore_pair, verify_site_pair, verify_live_pair, _ = (
                    self._abandoned_pending_mocks(current, record, marker, restore, {}))

                def restore_prior(api, snapshot, target, output):
                    restored, selected = restore_pair(api, snapshot, target, output)
                    if target == current["current"]:
                        restored = {**restored, "workflow_commit": "9" * 40}
                    return restored, selected

                def fetch_evidence(run_id, attempt, work):
                    evidence = work / "evidence"
                    evidence.mkdir(parents=True, exist_ok=True)
                    for filename, payload in (first if attempt == 1 else rerun).items():
                        if payload is not None:
                            (evidence / filename).write_bytes(
                                payload if isinstance(payload, bytes) else site.canonical(payload))
                    return evidence

                def metadata(path):
                    if path.endswith("/actions/runs/123/attempts/1"):
                        return {"run_started_at": "2026-12-13T00:00:00Z"}
                    if path.endswith("/actions/runs/456"):
                        return {"run_attempt": 2}
                    return {**origin, "run_attempt": int(path.rsplit("/", 1)[-1])}

                def pages_status(endpoint):
                    if not endpoint.endswith("/deployment-7"):
                        return {"status": ""}
                    if isinstance(state, Exception):
                        raise state
                    return {"status": state}

                self.api.call.side_effect = pages_status
                work = self.root / ("rerun-" + name)
                with mock.patch.object(publish, "_restore_composition", side_effect=restore_prior), \
                     mock.patch.object(publish, "github_json", side_effect=metadata), \
                     mock.patch.object(publish, "_fetch_pending_evidence",
                                       side_effect=fetch_evidence), \
                     mock.patch.object(publish, "_verify_retained_auto_source"), \
                     mock.patch.object(publish, "_verify_retained_release"), \
                     mock.patch.object(publish, "_source_order", return_value=True), \
                     mock.patch.object(publish.site, "verify_site",
                                       side_effect=verify_site_pair), \
                     mock.patch.object(publish, "_verify_live", side_effect=verify_live_pair), \
                     mock.patch.object(publish.store, "index", return_value=current), \
                     mock.patch.object(publish, "_activate", return_value="d" * 40) as activate:
                    try:
                        outcome = publish._reconcile_pending(
                            self.api, "a" * 40, current, work / "attempt")
                    except ValueError as error:
                        outcome = error
                self.api.call.side_effect = None
                recovery = site.read_json(work / "recovery.json")
                if reason is None:
                    self.assertEqual(outcome[0], "d" * 40)
                    activate.assert_called_once()
                    self.assertEqual(recovery["proof"], "pages-request-window-closed")
                    continue
                self.assertIsInstance(outcome, publish.PendingRecoveryBlocked)
                activate.assert_not_called()
                self.assertEqual(recovery["status"], "recovery-required")
                # The record names the attempt and handle that keep it blocked.
                self.assertEqual((recovery["reason"], recovery["attempt"]), (reason, 2))
                if reason == blocked:
                    self.assertEqual(
                        (recovery["deployment_id"], recovery["unbound_pages_status"]),
                        ("deployment-7", state))

    def test_closed_pages_request_window_never_clears_pending_unless_the_prior_is_live(self):
        outcome, activate, recovery, _, _ = self._reconcile_stale_sha_pending(
            "prior-not-live", prior_live=False)
        self.assertIsInstance(outcome, ValueError)
        self.assertNotIsInstance(outcome, publish.PendingRecoveryBlocked)
        self.assertIn("live composition differs", str(outcome))
        activate.assert_not_called()
        self.assertIsNone(recovery)

    def test_pages_request_window_is_measured_from_the_last_attempt(self):
        first = {"conclusion": "failure", "updated_at": "2026-12-11T18:59:46Z"}
        rerun = {"conclusion": "cancelled", "updated_at": "2026-12-14T08:00:00Z"}
        origins = [(first, 1), (rerun, 2)]
        self.assertEqual(publish._pending_window_end(origins).isoformat(),
                         "2026-12-15T08:00:00+00:00")
        record, prior = {"workflow_commit": "b" * 40}, {"workflow_commit": "c" * 40}

        def block(evidence):
            failure = publish.PendingRecoveryBlocked(
                "blocked", reason="missing-positive-pre-post-evidence", attempt=2)
            failure.evidence = evidence
            return failure

        self.api.call.return_value = {"status": ""}
        work = self.root / "window"
        (work / "attempt-1/evidence").mkdir(parents=True)
        with mock.patch.object(publish, "github_json",
                               return_value={"run_started_at": "2026-12-16T00:00:00Z"}):
            proof = publish._closed_request_window(
                self.api, record, prior, origins, [block("absent")], work)
            self.assertEqual(
                (proof["request_window_closed"], proof["unproven_reason"]),
                ("2026-12-15T08:00:00Z", "missing-positive-pre-post-evidence"))
            # Evidence that is not known in full, or was fetched but is not there, blocks.
            for evidence in (None, "fetched", "unknown"):
                with self.subTest(evidence=evidence), \
                     self.assertRaises(publish.PendingRecoveryBlocked) as raised:
                    publish._closed_request_window(
                        self.api, record, prior, origins, [block(evidence)], work)
                self.assertEqual((raised.exception.reason, raised.exception.attempt),
                                 ("pending-attempt-evidence-unreadable", 2))
            # With no unproven attempt, or no attempt at all, there is nothing to conclude.
            for attempts, blocks in ((origins, []), ([], [block("absent")])):
                with self.subTest(attempts=len(attempts), blocks=len(blocks)), \
                     self.assertRaisesRegex(ValueError, "no unproven pending attempt"):
                    publish._closed_request_window(
                        self.api, record, prior, attempts, blocks, work)

    def test_unreadable_non_sha_status_records_recovery_required_without_writes(self):
        current, record, origin, marker, restore = self.pending_fixture()
        cases = (({}, "pages-status-malformed"),
                 ({"status": None}, "pages-status-malformed"),
                 (OSError("status read failed"), "pages-status-unreadable"))
        for index, (response, reason) in enumerate(cases):
            with self.subTest(reason=reason, response=type(response).__name__):
                work = self.root / f"status-{index}"
                origin = {**origin, "conclusion": "failure"}
                preflight = {"automatic": True, "record": record,
                             "prior": current["current"]}
                receipt = {"deployment_id": "deployment-7", "artifact_id": 11,
                           "execution_commit": record["workflow_commit"],
                           "run_id": record["run_id"], "attempt": record["attempt"]}
                result = self.pending_result(current, record, "request-accepted")
                restore_pair, verify_site_pair, verify_live_pair, fetch_evidence = (
                    self._abandoned_pending_mocks(
                        current, record, marker, restore,
                        {"preflight.json": preflight, "candidate-deployment.json": receipt,
                         "result.json": result}))
                self.api.call.side_effect = response if isinstance(response, Exception) else None
                if not isinstance(response, Exception):
                    self.api.call.return_value = response
                with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
                     mock.patch.object(publish, "github_json", return_value=origin), \
                     mock.patch.object(publish, "_fetch_pending_evidence",
                                       side_effect=fetch_evidence), \
                     mock.patch.object(publish, "_verify_retained_auto_source"), \
                     mock.patch.object(publish, "_verify_retained_release"), \
                     mock.patch.object(publish, "_source_order", return_value=True), \
                     mock.patch.object(publish.site, "verify_site",
                                       side_effect=verify_site_pair), \
                     mock.patch.object(publish, "_verify_live", side_effect=verify_live_pair), \
                     mock.patch.object(publish.store, "index", return_value=current), \
                     mock.patch.object(publish.store, "commit") as commit, \
                     mock.patch.object(publish, "deploy") as deploy, \
                     self.assertRaises(ValueError):
                    publish._reconcile_pending(
                        self.api, "a" * 40, current, work / "attempt")
                commit.assert_not_called()
                deploy.assert_not_called()
                recovery = site.read_json(work / "recovery.json")
                self.assertEqual(recovery["reason"], reason)
                self.assertEqual(recovery["deployment_id"], "deployment-7")
                self.api.call.side_effect = None
                self.api.call.reset_mock()

    def test_pending_archive_is_downloaded_into_its_own_attempt_directory(self):
        import hashlib
        import io
        import zipfile

        current, record, _, _, _ = self.pending_fixture()
        plan = {"automatic": True, "record": record, "prior": current["current"]}
        content = io.BytesIO()
        with zipfile.ZipFile(content, "w") as archive:
            archive.writestr("preflight.json", site.canonical(plan))
        payload = content.getvalue()
        artifact = {"name": "docs-automatic-evidence-1", "id": 23, "expired": False,
                    "digest": "sha256:" + hashlib.sha256(payload).hexdigest()}

        def serve(argv, stream):
            self.assertEqual(argv[-1], f"{publish.store.REPO}/actions/artifacts/23/zip")
            stream.write(payload)

        with mock.patch.object(publish, "github_json", return_value={"artifacts": [artifact], "total_count": 1}), \
             mock.patch.object(publish, "_gh", side_effect=serve):
            evidence = publish._pending_attempt_evidence(record, current, 1, self.root)
        self.assertEqual(evidence, self.root / "attempt-1/evidence")
        self.assertEqual(publish._read_preflight_plan(evidence), plan)

    def test_malformed_pending_origin_records_recovery_without_mutation(self):
        current, record, origin, _, restore = self.pending_fixture()
        responses_to_reject = ([[]], [origin, "invalid"], [origin, {**origin, "repository": None}],
                               [origin, {**origin, "run_attempt": True}],
                               [origin, {**origin, "run_attempt": 1.0}],
                               [origin, {**origin, "id": float(origin["id"])}])
        for index, responses in enumerate(responses_to_reject):
            with self.subTest(index=index), \
                 mock.patch.object(publish, "_restore_composition", side_effect=restore), \
                 mock.patch.object(publish, "github_json", side_effect=responses), \
                 mock.patch.object(publish.store, "commit") as commit, \
                 mock.patch.object(publish, "deploy") as deploy, \
                 self.assertRaises(ValueError):
                publish._reconcile_pending(self.api, "a" * 40, current, self.root / f"origin-{index}/attempt")
            commit.assert_not_called()
            deploy.assert_not_called()
            recovery = site.read_json(self.root / f"origin-{index}/recovery.json")
            self.assertEqual(recovery["reason"], "pending-origin-evidence-unreadable")
            self.assertEqual(recovery["attempt"], record["attempt"])

    def test_malformed_pending_artifacts_record_recovery_without_mutation(self):
        current, record, origin, marker, restore = self.pending_fixture()
        origin["conclusion"] = "failure"
        pair, verify, live, _ = self._abandoned_pending_mocks(current, record, marker, restore, {})
        entry = {"name": "docs-automatic-evidence-1", "expired": False}
        complete = {**entry, "id": 21, "digest": "sha256:" + "a" * 64}
        bad_responses = [
            {}, {"artifacts": None}, {"artifacts": [None], "total_count": 1},
            {"artifacts": [entry], "total_count": 1},
            {"artifacts": [complete], "total_count": True},
            {"artifacts": [complete], "total_count": 1.0},
            {"artifacts": [complete], "total_count": 2},
        ]
        for index, response in enumerate(bad_responses):
            with self.subTest(index=index), \
                 mock.patch.object(publish, "_restore_composition", side_effect=pair), \
                 mock.patch.object(publish, "github_json", side_effect=[origin, origin, response]), \
                 mock.patch.object(publish, "_verify_retained_auto_source"), \
                 mock.patch.object(publish, "_verify_retained_release"), \
                 mock.patch.object(publish, "_source_order", return_value=True), \
                 mock.patch.object(publish.site, "verify_site", side_effect=verify), \
                 mock.patch.object(publish, "_verify_live", side_effect=live), \
                 mock.patch.object(publish, "download") as download, \
                 mock.patch.object(publish.store, "commit") as commit, \
                 mock.patch.object(publish, "deploy") as deploy, \
                 self.assertRaises(publish.PendingRecoveryBlocked):
                publish._reconcile_pending(self.api, "a" * 40, current, self.root / f"listing-{index}/attempt")
            download.assert_not_called()
            commit.assert_not_called()
            deploy.assert_not_called()
            recovery = site.read_json(self.root / f"listing-{index}/recovery.json")
            self.assertEqual(recovery["reason"], "pending-attempt-evidence-unreadable")
            self.assertEqual(recovery["attempt"], 1)

    def test_unreadable_pending_origin_records_recovery_required_without_writes(self):
        current, record, _, _, restore = self.pending_fixture()
        with mock.patch.object(publish, "_restore_composition", side_effect=restore), \
             mock.patch.object(publish, "github_json", side_effect=OSError("attempt read failed")), \
             mock.patch.object(publish.store, "commit") as commit, \
             mock.patch.object(publish, "deploy") as deploy, \
             self.assertRaisesRegex(OSError, "attempt read failed"):
            publish._reconcile_pending(self.api, "a" * 40, current, self.root / "origin-error")
        commit.assert_not_called()
        deploy.assert_not_called()
        recovery = site.read_json(self.root / "recovery.json")
        self.assertEqual(recovery["reason"], "pending-origin-evidence-unreadable")
        self.assertEqual(recovery["attempt"], record["attempt"])

    def test_later_pre_post_rerun_cannot_erase_an_earlier_ambiguous_sha_request(self):
        current, record, origin, marker, restore = self.pending_fixture()
        preflight = {"automatic": True, "record": record, "prior": current["current"]}
        sha_receipt = {"deployment_id": record["workflow_commit"], "artifact_id": 11,
                       "execution_commit": record["workflow_commit"]}
        first_result = {"candidate": record["archive_sha256"], "prior": current["current"],
                        "snapshot_commit": "a" * 40, "status": "recovery-required"}
        second_result = self.pending_result(current, record, "pre-post", attempt=2)
        restore_pair, verify_site_pair, verify_live_pair, _ = self._abandoned_pending_mocks(
            current, record, marker, restore, {})

        def fetch_evidence(run_id, attempt, work):
            files = ({"preflight.json": preflight, "candidate-deployment.json": sha_receipt,
                      "result.json": first_result} if attempt == 1 else
                     {"preflight.json": preflight, "result.json": second_result})
            evidence = work / "evidence"
            evidence.mkdir(parents=True)
            for name, payload in files.items():
                (evidence / name).write_bytes(site.canonical(payload))
            return evidence

        origins = [{**origin, "run_attempt": attempt, "conclusion": "failure"}
                   for attempt in (1, 2)]
        self.api.call.return_value = {"status": ""}
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json",
                               side_effect=[{"run_attempt": 2}, *origins]), \
             mock.patch.object(publish, "_fetch_pending_evidence", side_effect=fetch_evidence), \
             mock.patch.object(publish, "_verify_retained_auto_source"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish.site, "verify_site", side_effect=verify_site_pair), \
             mock.patch.object(publish, "_verify_live", side_effect=verify_live_pair), \
             mock.patch.object(publish.store, "commit") as commit, \
             self.assertRaisesRegex(ValueError, "SHA Pages request remains ambiguous"):
            publish._reconcile_pending(self.api, "a" * 40, current, self.root / "rerun-sha")
        commit.assert_not_called()
        recovery = site.read_json(self.root / "recovery.json")
        self.assertEqual(recovery["reason"], "ambiguous-sha-pages-handle")
        self.assertEqual(recovery["attempt"], 1)

    def test_lost_activation_response_is_reconciled_only_for_exact_index_child(self):
        desired = {"schema": 1, "current": "a" * 64, "previous": "b" * 64, "releases": {}}
        self.api.tip.return_value = "c" * 40
        commit = {"parents": [{"sha": "e" * 40}], "files": [{"filename": "index.json"}]}
        with mock.patch.object(publish.store, "commit", side_effect=ValueError("response lost")), \
             mock.patch.object(publish.store, "read_index", return_value=desired), \
             mock.patch.object(publish, "github_json", return_value=commit):
            self.assertEqual(publish._activate(self.api, "e" * 40, self.root, desired), "c" * 40)
            commit["files"].append({"filename": "unrelated.json"})
            with self.assertRaisesRegex(ValueError, "unrelated"):
                publish._activate(self.api, "e" * 40, self.root, desired)

    def test_terminal_automatic_recovery_clears_pending_without_redeploying(self):
        import copy
        original_root = self.root
        for outcome in ("unchanged", "restored"):
            with self.subTest(outcome=outcome):
                self.root = original_root / outcome
                self.root.mkdir()
                work, record, plan, commit, restore = self.transaction()
                plan.update(snapshot="c" * 40, automatic=True)
                (work / "payload/selection.json").write_bytes(site.canonical(
                    {"releases": {}, "source_inputs": {"main": {}}}))
                record["payload_files"] = site.inventory(work / "payload")
                record["payload_files"].pop("composition.json")
                path = work / "prior-proof/site/_docs"
                path.mkdir(parents=True)
                (path / "versions.json").write_text('{}')
                saved = []
                def save(api, expected, folder, state):
                    saved.append(copy.deepcopy(state))
                    return "e" * 40
                with mock.patch.dict(os.environ, self.automatic_environment()), \
                     mock.patch.object(publish, "_automatic_scope"), \
                     mock.patch.object(publish, "_verify_auto_source"), \
                     mock.patch.object(publish.store, "commit", side_effect=save), \
                     mock.patch.object(publish.store, "restore", side_effect=restore), \
                     mock.patch.object(publish, "deploy", side_effect=ValueError("failed")) as deploy, \
                     mock.patch.object(publish, "_recover", return_value={"status": outcome}), \
                     self.assertRaisesRegex(ValueError, "promotion did not publish"):
                    publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
                self.assertEqual(saved[0]["pending"], record["archive_sha256"])
                self.assertEqual(saved[1], plan["current"])
                self.assertEqual(site.read_json(work / "result.json")["status"], outcome)
                self.assertEqual(publish._reconcile_pending(self.api, "e" * 40, saved[1], work / "next"),
                                 ("e" * 40, plan["current"]))
                self.assertEqual(deploy.call_count, 1)
        self.root = original_root

    def test_manual_publish_and_rollback_reject_unfinished_automatic_publication(self):
        current = {"current": "f" * 64, "pending": "a" * 64}
        with mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_live_identity") as live:
            with self.assertRaisesRegex(ValueError, "unfinished publication"):
                publish._preflight_record({"base_snapshot_commit": "c" * 40}, "f" * 64, self.root, self.api)
            with self.assertRaisesRegex(ValueError, "unfinished publication"):
                publish.rollback_preflight("b" * 64, "c" * 40, "f" * 64, self.root / "rollback", self.api)
        live.assert_not_called()

    def test_pending_recovery_refuses_concurrent_index_advance(self):
        current, record, origin, marker, restore = self.pending_fixture()
        with mock.patch.object(publish, "_restore_composition", side_effect=restore), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_verify_retained_auto_source"), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish.site, "verify_site", return_value=marker), \
             mock.patch.object(publish, "_verify_live"), \
             mock.patch.object(publish.store, "index", side_effect=ValueError("snapshot branch advanced")), \
             mock.patch.object(publish, "_activate") as activate, self.assertRaisesRegex(ValueError, "advanced"):
            publish._reconcile_pending(self.api, "a" * 40, current, self.root / "concurrent")
        activate.assert_not_called()

    def test_retained_source_verification_does_not_depend_on_the_new_trigger(self):
        source = {"source_commit": "a" * 40, "run_id": 123, "attempt": 1}
        run = {"id": 123, "run_attempt": 1, "head_sha": "a" * 40,
               "repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"},
               "head_repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"},
               "event": "push", "head_branch": "main", "status": "completed", "conclusion": "success",
               "path": ".github/workflows/build_docs.yaml"}
        with mock.patch.object(publish, "github_json", side_effect=[run, {"object": {"sha": "a" * 40}}]), \
             mock.patch.object(publish, "_automatic_trigger", side_effect=AssertionError("new trigger")) as trigger:
            publish._verify_retained_auto_source(source)
        trigger.assert_not_called()
        for change in ({"event": "workflow_dispatch"}, {"conclusion": "failure"}, {"head_sha": "b" * 40}):
            with self.subTest(change=change), mock.patch.object(publish, "github_json", return_value={**run, **change}), \
                 self.assertRaises(ValueError):
                publish._verify_retained_auto_source(source)

    def test_failed_pending_cleanup_keeps_truthful_recovery_required_receipt(self):
        result = {"candidate": "a" * 64, "snapshot_commit": "e" * 40}
        plan = {"automatic": True, "prior_identity": self.prior, "current": {"current": "b" * 64}}
        with mock.patch.object(publish, "_recover", return_value={"status": "restored"}), \
             mock.patch.object(publish, "_candidate_identity", return_value={}), \
             mock.patch.object(publish, "_activate", side_effect=ValueError("HTTP 422")):
            publish._failed_publication({}, plan, 9, self.root, self.api, "failed", "e" * 40, {}, result)
        self.assertEqual(result["status"], "recovery-required")
        self.assertEqual(result["snapshot_commit"], "e" * 40)
        self.assertIn("pending publication cleanup unconfirmed", result["recovery_error"])
        self.assertIn("HTTP 422", result["recovery_error"])

    def test_preflight_and_promote_handle_large_valid_site_markers(self):
        # A valid docs-site.json marker (~8.5 MB, under site.MAX_FILE = 16 MiB) used to overflow
        # site.MAX_FILE when preflight_auto duplicated prior_identity into recovery_identity.
        large_files = {f"main/page_{i:05d}.html": "a" * 64 for i in range(95_000)}
        large_marker = {"schema": 1, "manifest_sha256": "b" * 64, "files": large_files}
        large_prior = {"kind": "composition", "marker": large_marker}
        self.assertLess(len(site.canonical(large_marker)), site.MAX_FILE)
        self.assertGreater(len(site.canonical({"a": large_prior, "b": large_prior})), site.MAX_FILE)

        work = self.root / "large-auto"
        current = {"schema": 1, "releases": {}, "current": "f" * 64, "previous": None}
        record = {
            "archive_sha256": "e" * 64,
            "manifest_sha256": "b" * 64,
            "base_snapshot_commit": "a" * 40,
            "previous_composition": "f" * 64,
        }

        def fetch(expected, folder):
            (folder / "payload").mkdir(parents=True)
            (folder / "payload/selection.json").write_bytes(site.canonical({
                "base_snapshot_commit": "a" * 40,
                "previous_composition": "f" * 64,
                "releases": {},
                "source_inputs": {"main": {"source_commit": "c" * 40, "run_id": 1, "attempt": 1}},
                "bootstrap": None,
            }))
            (folder / "pages").mkdir()
            (folder / "pages/artifact.tar").write_bytes(b"candidate")
            return record

        def previous(api, snapshot, prior, folder):
            (folder / "prior-proof/site/_docs").mkdir(parents=True)
            (folder / "prior-proof/site/_docs/versions.json").write_bytes(site.canonical(
                {"versions": {"main": {"identity": {"source_commit": "d" * 40}}}}))
            (folder / "previous-pages").mkdir()
            (folder / "previous-pages/artifact.tar").write_bytes(b"prior")
            return large_marker, large_prior

        self.api.tip.return_value = "b" * 40
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_automatic_scope"), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish, "_live_identity", return_value=True):
            publish.preflight_auto("c" * 64, work, self.api)

        with mock.patch.dict(os.environ, {"VERIFIED_CANDIDATE_ARTIFACT_ID": "11"}), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_live_identity", return_value=True), \
             mock.patch.object(publish, "_verified_previous"), \
             mock.patch.object(publish, "_verified_candidate"), \
             mock.patch.object(publish.site, "verify_site"), \
             mock.patch.object(publish.bcr_source, "digest", return_value="e" * 64), \
             mock.patch.object(publish, "_retain_and_deploy", return_value={"status": "published"}) as deploy:
            result = publish.promote(work, 9, self.api)

        self.assertEqual(result["status"], "published")
        deploy.assert_called_once()
        # Verify recovery_identity is not duplicated when identical to prior_identity.
        written_plan = site.read_json(work / "preflight.json", maximum=publish.store.MAX_CONTROL)
        self.assertNotIn("recovery_identity", written_plan)

        # Also verify promote and rollback accept a control-sized preflight.json (> MAX_FILE, <= MAX_CONTROL).
        oversized_plan = {
            **written_plan,
            "recovery_identity": large_prior,
            "rollback": True,
        }
        oversized_bytes = site.canonical(oversized_plan)
        self.assertGreater(len(oversized_bytes), site.MAX_FILE)
        self.assertLessEqual(len(oversized_bytes), publish.store.MAX_CONTROL)
        (work / "preflight.json").write_bytes(oversized_bytes)
        with mock.patch.dict(os.environ, {"VERIFIED_CANDIDATE_ARTIFACT_ID": "11"}), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_live_identity", return_value=True), \
             mock.patch.object(publish, "_verified_previous"), \
             mock.patch.object(publish, "_verified_candidate"), \
             mock.patch.object(publish.site, "verify_site"), \
             mock.patch.object(publish.bcr_source, "digest", return_value="e" * 64), \
             mock.patch.object(publish, "_retain_and_deploy", return_value={"status": "published"}):
            self.assertEqual(publish.promote(work, 9, self.api)["status"], "published")

        (work / "site").mkdir()
        (work / "site/docs-site.json").write_bytes(site.canonical({"manifest_sha256": "b" * 64}))
        with mock.patch.dict(os.environ, {"GITHUB_SHA": "d" * 40}), \
             mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_verified_previous"), \
             mock.patch.object(publish, "_verified_candidate"), \
             mock.patch.object(publish, "_live_identity", return_value=True), \
             mock.patch.object(publish, "deploy", return_value="dep-1"), \
             mock.patch.object(publish, "_wait_for_live"), \
             mock.patch.object(publish.store, "commit", return_value="e" * 40):
            rollback_result = publish.rollback(work, 11, 9, self.api)
        self.assertEqual(rollback_result["status"], "published")

    def test_preflight_plan_enforces_max_control_and_rejects_symlinks(self):
        oversized_dir = self.root / "oversized-write"
        oversized_dir.mkdir()
        with mock.patch.object(publish.store, "MAX_CONTROL", 32):
            with self.assertRaisesRegex(ValueError, "preflight plan is oversized"):
                publish._write_preflight_plan(oversized_dir, {"payload": "x" * 64})
        self.assertFalse((oversized_dir / "preflight.json").exists())

        oversized_read_dir = self.root / "oversized-read"
        oversized_read_dir.mkdir()
        (oversized_read_dir / "preflight.json").write_bytes(site.canonical({"payload": "x" * 64}))
        with mock.patch.object(publish.store, "MAX_CONTROL", 32):
            with self.assertRaisesRegex(ValueError, "missing, linked or oversized JSON file"):
                publish._read_preflight_plan(oversized_read_dir)

        symlink_dir = self.root / "symlink-read"
        symlink_dir.mkdir()
        target = self.root / "real-plan.json"
        target.write_bytes(site.canonical({"ok": True}))
        (symlink_dir / "preflight.json").symlink_to(target)
        with self.assertRaisesRegex(ValueError, "missing, linked or oversized JSON file"):
            publish._read_preflight_plan(symlink_dir)

    def test_preflight_record_deduplicates_non_bootstrap_and_keeps_bootstrap_recovery(self):
        current = {"schema": 1, "releases": {}, "current": "f" * 64, "previous": None}
        record = {
            "archive_sha256": "e" * 64,
            "base_snapshot_commit": "a" * 40,
            "previous_composition": "f" * 64,
            "bootstrap": None,
        }
        normal_work = self.root / "preflight-normal"
        normal_work.mkdir()

        def previous(api, snapshot, prior, folder):
            (folder / "previous-pages").mkdir()
            (folder / "previous-pages/artifact.tar").write_bytes(b"prior")
            return {}, self.prior

        with mock.patch.object(publish.store, "index", return_value=current), \
             mock.patch.object(publish, "_previous", side_effect=previous), \
             mock.patch.object(publish, "_live_identity", return_value=True):
            publish._preflight_record(record, "f" * 64, normal_work, self.api, bootstrap=None)
        normal_plan = publish._read_preflight_plan(normal_work)
        self.assertEqual(normal_plan["prior_identity"], self.prior)
        self.assertNotIn("recovery_identity", normal_plan)

        bootstrap = {
            "recovery_archive_sha256": "1" * 64,
            "observed_index_sha256": "2" * 64,
            "approve_initial_release_recovery": True,
        }
        boot_current = {"schema": 1, "releases": {}, "current": None, "previous": None}
        boot_record = {
            "archive_sha256": "e" * 64,
            "base_snapshot_commit": "a" * 40,
            "previous_composition": None,
            "bootstrap": bootstrap,
        }
        boot_work = self.root / "preflight-bootstrap"
        boot_work.mkdir()
        recovery_identity = {"kind": "composition", "marker": {"manifest_sha256": "3" * 64}}

        def bootstrap_recovery(api, snapshot, cur, approved, folder):
            (folder / "pages").mkdir(parents=True)
            (folder / "pages/artifact.tar").write_bytes(b"boot-recovery")
            return recovery_identity

        with mock.patch.object(publish.store, "index", return_value=boot_current), \
             mock.patch.object(publish, "_bootstrap_recovery", side_effect=bootstrap_recovery), \
             mock.patch.object(publish, "_live_identity", return_value=True):
            publish._preflight_record(boot_record, None, boot_work, self.api, bootstrap=bootstrap)
        boot_plan = publish._read_preflight_plan(boot_work)
        self.assertEqual(boot_plan["prior_identity"],
                         {"kind": "legacy", "index_sha256": bootstrap["observed_index_sha256"]})
        self.assertEqual(boot_plan["recovery_identity"], recovery_identity)

    def test_site_reads_retry_transient_timeouts_and_5xx_with_bounded_backoff(self):
        class _FakeResponse:
            def __init__(self, body: bytes, url: str = publish.SITE_URL + "index.html"):
                self._body = body
                self._url = url
                self._pos = 0

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

            def geturl(self):
                return self._url

            def read(self, size: int = -1):
                chunk = self._body[self._pos:] if size < 0 else self._body[self._pos:self._pos + size]
                self._pos += len(chunk)
                return chunk

            def read1(self, size: int = -1):
                return self.read(size)

        pauses = []
        marker_payload = site.canonical({"manifest_sha256": "a" * 64, "files": {}})
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=[
                TimeoutError("The read operation timed out"),
                publish.urllib.error.HTTPError(publish.SITE_URL + "docs-site.json", 503, "Service Unavailable", {}, None),
                _FakeResponse(marker_payload, publish.SITE_URL + "docs-site.json"),
            ],
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=pauses.append):
            marker = publish.live_marker()
        self.assertEqual(marker, {"manifest_sha256": "a" * 64, "files": {}})
        self.assertEqual(opener.call_count, 3)
        self.assertEqual(pauses, [1.0, 2.0])

        file_pauses = []
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=[
                TimeoutError("The read operation timed out"),
                publish.urllib.error.HTTPError(
                    publish.SITE_URL + "index.html", 429, "Too Many Requests", {}, None),
                _FakeResponse(b"<html>ok</html>", publish.SITE_URL + "index.html"),
            ],
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=file_pauses.append):
            self.assertEqual(publish._live_file("index.html"), b"<html>ok</html>")
        self.assertEqual(opener.call_count, 3)
        self.assertEqual(file_pauses, [1.0, 2.0])

        class _MidBodyTimeoutResponse(_FakeResponse):
            def read(self, size: int = -1):
                raise TimeoutError("mid-body read timed out")

        body_pauses = []
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=[
                _MidBodyTimeoutResponse(b"", publish.SITE_URL + "index.html"),
                _FakeResponse(b"<html>recovered</html>", publish.SITE_URL + "index.html"),
            ],
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=body_pauses.append):
            self.assertEqual(publish._live_file("index.html"), b"<html>recovered</html>")
        self.assertEqual(opener.call_count, 2)
        self.assertEqual(body_pauses, [1.0])

    def test_site_reads_fail_closed_after_retry_budget_or_non_transient_error(self):
        pauses = []
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=TimeoutError("The read operation timed out"),
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=pauses.append), \
             self.assertRaisesRegex(TimeoutError, "timed out"):
            publish.live_marker()
        self.assertEqual(opener.call_count, publish.SITE_READ_ATTEMPTS)
        self.assertEqual(pauses, [1.0, 2.0])

        not_found_pauses = []
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=publish.urllib.error.HTTPError(
                publish.SITE_URL + "docs-site.json", 404, "Not Found", {}, None),
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=not_found_pauses.append):
            self.assertIsNone(publish.live_marker())
        self.assertEqual(opener.call_count, 1)
        self.assertEqual(not_found_pauses, [])

        redirect_pauses = []
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=ValueError("HTTPS redirects are not allowed"),
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=redirect_pauses.append), \
             self.assertRaisesRegex(ValueError, "redirects"):
            publish._live_file("index.html")
        self.assertEqual(opener.call_count, 1)
        self.assertEqual(redirect_pauses, [])

        forbidden_pauses = []
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=publish.urllib.error.HTTPError(
                publish.SITE_URL + "index.html", 403, "Forbidden", {}, None),
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=forbidden_pauses.append), \
             self.assertRaises(publish.urllib.error.HTTPError):
            publish._live_file("index.html")
        self.assertEqual(opener.call_count, 1)
        self.assertEqual(forbidden_pauses, [])

        deadline_pauses = []
        short_deadline = publish.time.monotonic() + 0.5
        with mock.patch.object(
            publish,
            "_https_response",
            side_effect=TimeoutError("The read operation timed out"),
        ) as opener, mock.patch.object(publish, "_site_pause", side_effect=deadline_pauses.append), \
             self.assertRaisesRegex(TimeoutError, "timed out"):
            publish.live_marker(deadline=short_deadline)
        self.assertEqual(opener.call_count, 1)
        self.assertEqual(deadline_pauses, [])

    def test_automatic_handoff_recovers_prior_attempt_on_failed_job_rerun(self):
        env = {**self.automatic_environment(), "GITHUB_RUN_ATTEMPT": "2"}
        commit = env["GITHUB_SHA"]
        run_id = int(env["GITHUB_RUN_ID"])
        run_attempt_2 = {
            "id": run_id,
            "run_attempt": 2,
            "path": publish.WORKFLOW,
            "event": "workflow_run",
            "head_branch": "main",
            "head_sha": commit,
            "repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"},
            "status": "in_progress",
        }
        run_attempt_1 = {**run_attempt_2, "run_attempt": 1, "status": "completed"}
        artifacts = {
            "artifacts": [
                {"id": 101, "name": "docs-site-payload-1", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 102, "name": "docs-site-attestation-1", "expired": False, "digest": "sha256:" + "2" * 64},
            ]
        }
        record = {
            "run_id": run_id,
            "attempt": 1,
            "workflow_commit": commit,
            "payload_files": {"selection.json": site.digest(b"{}")},
            "archive_sha256": "c" * 64,
        }
        record_bytes = site.canonical(record)
        expected = site.digest(record_bytes)

        def fake_github_json(url: str):
            if url.endswith(f"/runs/{run_id}/attempts/2"):
                return run_attempt_2
            if url.endswith(f"/runs/{run_id}/attempts/1"):
                return run_attempt_1
            if f"/runs/{run_id}/artifacts" in url:
                return artifacts
            raise AssertionError(f"unexpected URL: {url}")

        def fake_auto_artifact(name: str, work: Path, output: Path, artifacts=None):
            output.mkdir(parents=True, exist_ok=True)
            if name == "docs-site-payload-1":
                (output / "composition.json").write_bytes(record_bytes)
                (output / "selection.json").write_bytes(b"{}")
            elif name == "docs-site-attestation-1":
                (output / "bundle.json").write_bytes(b"{}")
            else:
                raise AssertionError(f"unexpected artifact name: {name}")

        work = self.root / "auto-rerun"
        work.mkdir()
        with mock.patch.dict(os.environ, env), \
             mock.patch.object(publish, "github_json", side_effect=fake_github_json), \
             mock.patch.object(publish, "_auto_artifact", side_effect=fake_auto_artifact), \
             mock.patch.object(publish, "_bundle_attestation") as attest, \
             mock.patch.object(publish, "_fetch_pages") as fetch_pages:
            fetched = publish._fetch_auto_composition(expected, work)
        self.assertEqual(fetched, record)
        attest.assert_called_once()
        fetch_pages.assert_called_once()

        both_artifacts = {
            "artifacts": [
                {"id": 101, "name": "docs-site-payload-1", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 102, "name": "docs-site-attestation-1", "expired": False, "digest": "sha256:" + "2" * 64},
                {"id": 201, "name": "docs-site-payload-2", "expired": False, "digest": "sha256:" + "3" * 64},
                {"id": 202, "name": "docs-site-attestation-2", "expired": False, "digest": "sha256:" + "4" * 64},
            ]
        }
        record_attempt_2 = {**record, "attempt": 2}
        record_attempt_2_bytes = site.canonical(record_attempt_2)
        expected_2 = site.digest(record_attempt_2_bytes)

        def fake_github_json_current(url: str):
            if url.endswith(f"/runs/{run_id}/attempts/2"):
                return run_attempt_2
            if f"/runs/{run_id}/artifacts" in url:
                return both_artifacts
            raise AssertionError(f"unexpected URL: {url}")

        def fake_auto_artifact_current(name: str, work: Path, output: Path, artifacts=None):
            output.mkdir(parents=True, exist_ok=True)
            if name == "docs-site-payload-2":
                (output / "composition.json").write_bytes(record_attempt_2_bytes)
                (output / "selection.json").write_bytes(b"{}")
            elif name == "docs-site-attestation-2":
                (output / "bundle.json").write_bytes(b"{}")
            else:
                raise AssertionError(f"unexpected artifact name: {name}")

        work_current = self.root / "auto-rerun-current"
        work_current.mkdir()
        with mock.patch.dict(os.environ, env), \
             mock.patch.object(publish, "github_json", side_effect=fake_github_json_current), \
             mock.patch.object(publish, "_auto_artifact", side_effect=fake_auto_artifact_current), \
             mock.patch.object(publish, "_bundle_attestation") as attest_2, \
             mock.patch.object(publish, "_fetch_pages") as fetch_pages_2:
            fetched_2 = publish._fetch_auto_composition(expected_2, work_current)
        self.assertEqual(fetched_2, record_attempt_2)
        attest_2.assert_called_once()
        fetch_pages_2.assert_called_once()

    def test_automatic_handoff_rejects_untrusted_prior_attempt_or_future_attempt_artifacts(self):
        env = {**self.automatic_environment(), "GITHUB_RUN_ATTEMPT": "2"}
        commit = env["GITHUB_SHA"]
        run_id = int(env["GITHUB_RUN_ID"])
        run_attempt_2 = {
            "id": run_id,
            "run_attempt": 2,
            "path": publish.WORKFLOW,
            "event": "workflow_run",
            "head_branch": "main",
            "head_sha": commit,
            "repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"},
            "status": "in_progress",
        }

        future_artifacts = {
            "artifacts": [
                {"id": 201, "name": "docs-site-payload-3", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 202, "name": "docs-site-attestation-3", "expired": False, "digest": "sha256:" + "2" * 64},
            ]
        }
        with mock.patch.dict(os.environ, env), \
             mock.patch.object(publish, "github_json", side_effect=[run_attempt_2, future_artifacts]), \
             self.assertRaisesRegex(ValueError, "missing or ambiguous"):
            publish._fetch_auto_composition("a" * 64, self.root / "future-rerun")

        prior_artifacts = {
            "artifacts": [
                {"id": 101, "name": "docs-site-payload-1", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 102, "name": "docs-site-attestation-1", "expired": False, "digest": "sha256:" + "2" * 64},
            ]
        }
        wrong_commit_attempt_1 = {**run_attempt_2, "run_attempt": 1, "head_sha": "9" * 40}
        with mock.patch.dict(os.environ, env), \
             mock.patch.object(
                 publish,
                 "github_json",
                 side_effect=[run_attempt_2, prior_artifacts, wrong_commit_attempt_1],
             ), \
             self.assertRaisesRegex(ValueError, "not this trusted workflow run"):
            publish._fetch_auto_composition("a" * 64, self.root / "wrong-commit-rerun")

        partial_current_artifacts = {
            "artifacts": [
                {"id": 101, "name": "docs-site-payload-1", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 102, "name": "docs-site-attestation-1", "expired": False, "digest": "sha256:" + "2" * 64},
                {"id": 201, "name": "docs-site-payload-2", "expired": False, "digest": "sha256:" + "3" * 64},
            ]
        }
        with mock.patch.dict(os.environ, env), \
             mock.patch.object(publish, "github_json", side_effect=[run_attempt_2, partial_current_artifacts]), \
             self.assertRaisesRegex(ValueError, "missing or ambiguous"):
            publish._fetch_auto_composition("a" * 64, self.root / "partial-current-rerun")

        duplicate_prior_artifacts = {
            "artifacts": [
                {"id": 101, "name": "docs-site-payload-1", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 103, "name": "docs-site-payload-1", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 102, "name": "docs-site-attestation-1", "expired": False, "digest": "sha256:" + "2" * 64},
            ]
        }
        with mock.patch.dict(os.environ, env), \
             mock.patch.object(publish, "github_json", side_effect=[run_attempt_2, duplicate_prior_artifacts]), \
             self.assertRaisesRegex(ValueError, "missing or ambiguous"):
            publish._fetch_auto_composition("a" * 64, self.root / "duplicate-prior-rerun")

        zero_attempt_artifacts = {
            "artifacts": [
                {"id": 100, "name": "docs-site-payload-0", "expired": False, "digest": "sha256:" + "1" * 64},
                {"id": 101, "name": "docs-site-attestation-0", "expired": False, "digest": "sha256:" + "2" * 64},
            ]
        }
        with mock.patch.dict(os.environ, env), \
             mock.patch.object(publish, "github_json", side_effect=[run_attempt_2, zero_attempt_artifacts]), \
             self.assertRaisesRegex(ValueError, "missing or ambiguous"):
            publish._fetch_auto_composition("a" * 64, self.root / "zero-attempt-rerun")


    def _manual_release_transaction(self):
        import copy
        work, record, plan, _, restore = self.transaction()
        rel_080 = {
            "version": "0.8.0", "source_commit": "1" * 40,
            "run_id": 100, "attempt": 1, "archive_sha256": "2" * 64,
        }
        rel_081 = {
            "version": "0.8.1", "source_commit": "3" * 40,
            "run_id": 101, "attempt": 1, "archive_sha256": "4" * 64,
        }
        main_prior = {
            "version": "0.8.0", "source_commit": "5" * 40,
            "run_id": 102, "attempt": 1, "archive_sha256": "6" * 64,
        }
        main_next = {
            "version": "0.8.1", "source_commit": "7" * 40,
            "run_id": 103, "attempt": 1, "archive_sha256": "8" * 64,
        }
        prior_releases = {"0.8.0": {"identity": rel_080, "archive": {"sha256": "2" * 64}}}
        next_releases = {
            **prior_releases,
            "0.8.1": {"identity": rel_081, "archive": {"sha256": "4" * 64}},
        }
        selected = {
            "base_snapshot_commit": "a" * 40,
            "previous_composition": plan["prior"],
            "releases": next_releases,
            "source_inputs": {"0.8.0": rel_080, "0.8.1": rel_081, "main": main_next},
            "bootstrap": None,
        }
        (work / "payload/selection.json").write_bytes(site.canonical(selected))
        record.update(
            run_id=456, attempt=1, previous_composition=plan["prior"], bootstrap=None,
            payload_files={k: v for k, v in site.inventory(work / "payload").items()
                           if k != "composition.json"},
        )
        (work / "payload/composition.json").write_bytes(site.canonical(record))
        plan["current"] = {
            "schema": 1, "releases": copy.deepcopy(prior_releases),
            "current": plan["prior"], "previous": None,
        }
        prior_manifest = {
            "versions": {"0.8.0": {"identity": rel_080}, "main": {"identity": main_prior}},
            "stable": "0.8.0",
        }
        candidate_manifest = {
            "versions": {
                "0.8.0": {"identity": rel_080},
                "0.8.1": {"identity": rel_081},
                "main": {"identity": main_next},
            },
            "stable": "0.8.1",
        }
        origin = {
            "id": 456, "run_attempt": 1, "path": publish.WORKFLOW, "event": "workflow_dispatch",
            "head_branch": "main", "head_sha": record["workflow_commit"],
            "status": "completed", "conclusion": "success",
            "repository": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"},
        }
        marker = site.verify_site(work / "site")
        prior_record = {**record, "archive_sha256": plan["prior"], "manifest_sha256": "9" * 64}

        def restore_pair(api, snapshot, target, output):
            (output / "pages").mkdir(parents=True, exist_ok=True)
            (output / "pages/artifact.tar").write_bytes(b"pages")
            path = output / "site/_docs"
            path.mkdir(parents=True, exist_ok=True)
            if target == record["archive_sha256"]:
                (path / "versions.json").write_bytes(site.canonical(candidate_manifest))
                return record, selected
            (path / "versions.json").write_bytes(site.canonical(prior_manifest))
            return prior_record, {**selected, "releases": prior_releases}

        return (work, record, plan, selected, origin, marker, restore, restore_pair,
                prior_manifest, candidate_manifest)

    def test_manual_sha_timeout_recovers_on_next_run_without_losing_releases(self):
        import copy
        (work, record, plan, selected, origin, marker, restore, restore_pair,
         _, candidate_manifest) = self._manual_release_transaction()
        saved = []

        def save(api, expected, folder, state):
            saved.append(copy.deepcopy(state))
            return ("e" if len(saved) == 1 else "f") * 40

        def sha_timeout(artifact_id, execution_commit, api, wait=None, receipt=None,
                        before_post=None):
            before_post()
            receipt.write_bytes(site.canonical({
                "deployment_id": execution_commit,
                "artifact_id": artifact_id,
                "execution_commit": execution_commit,
                "run_id": int(os.environ["GITHUB_RUN_ID"]),
                "attempt": int(os.environ["GITHUB_RUN_ATTEMPT"]),
            }))
            raise ValueError("Pages deployment timeout")

        with mock.patch.object(publish.store, "commit", side_effect=save), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "_live_identity", return_value=False), \
             mock.patch.object(publish, "deploy", side_effect=sha_timeout), \
             self.assertRaisesRegex(ValueError, "inspect result.json"):
            publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)

        self.assertEqual(len(saved), 1)
        self.assertEqual(saved[0]["pending"], record["archive_sha256"])
        self.assertEqual(saved[0]["current"], plan["prior"])
        self.assertEqual(saved[0]["releases"], plan["current"]["releases"])
        result = site.read_json(work / "result.json")
        self.assertEqual(result["status"], "recovery-required")
        self.assertEqual(result["pending_snapshot_commit"], "e" * 40)

        # Once the site becomes healthy, reconciliation activates it with the new release roster.
        def verify_site_pair(site_dir, expected_manifest):
            return marker if expected_manifest == record["manifest_sha256"] else {"manifest_sha256": expected_manifest}

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_verify_retained_release") as verify_release, \
             mock.patch.object(publish.site, "verify_site", side_effect=verify_site_pair), \
             mock.patch.object(publish, "_verify_live") as verify_live, \
             mock.patch.object(publish.store, "index", return_value=saved[0]), \
             mock.patch.object(publish, "_activate", return_value="f" * 40) as activate, \
             mock.patch.object(publish, "deploy") as deploy:
            snapshot, activated = publish._reconcile_pending(
                self.api, "e" * 40, saved[0], work / "next")

        self.assertEqual(snapshot, "f" * 40)
        self.assertEqual(activated["current"], record["archive_sha256"])
        self.assertEqual(activated["previous"], plan["prior"])
        self.assertEqual(activated["releases"], selected["releases"])
        self.assertIn("0.8.1", activated["releases"])
        self.assertNotIn("pending", activated)
        self.assertEqual(verify_release.call_count, 2)
        verify_live.assert_called_once_with(record["manifest_sha256"], marker)
        activate.assert_called_once()
        self.assertEqual(activate.call_args.args[3], activated)
        deploy.assert_not_called()
        self.assertEqual(site.read_json(work / "recovery.json"), {
            "status": "activated",
            "candidate": record["archive_sha256"],
            "prior": plan["prior"],
            "snapshot_commit": "f" * 40,
        })

        # After activation, subsequent manual, automatic, and rollback preflights all proceed.
        def previous_ok(api, snap, prior, output):
            (output / "previous-pages").mkdir(parents=True, exist_ok=True)
            (output / "previous-pages/artifact.tar").write_bytes(b"prior")
            path = output / "prior-proof/site/_docs"
            path.mkdir(parents=True, exist_ok=True)
            (path / "versions.json").write_bytes(site.canonical(candidate_manifest))
            return marker, {"kind": "composition", "marker": marker}

        next_manual = {
            **record, "base_snapshot_commit": "f" * 40,
            "previous_composition": activated["current"],
        }
        (work / "next-manual").mkdir()
        with mock.patch.object(publish.store, "index", return_value=activated), \
             mock.patch.object(publish, "_previous", side_effect=previous_ok), \
             mock.patch.object(publish, "_live_identity", return_value=True):
            publish._preflight_record(
                next_manual, activated["current"], work / "next-manual", self.api)
            self.assertEqual(
                publish._read_preflight_plan(work / "next-manual")["current"]["releases"],
                selected["releases"])

        with mock.patch.object(publish.store, "index", return_value=activated), \
             mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "_require_current_address"), \
             mock.patch.object(publish, "_previous", side_effect=previous_ok), \
             mock.patch.object(publish, "_live_identity", return_value=True):
            publish.rollback_preflight(
                plan["prior"], "f" * 40, activated["current"], work / "next-rollback", self.api)
            self.assertEqual(
                publish._read_preflight_plan(work / "next-rollback")["current"]["releases"],
                selected["releases"])

        auto_record = {
            **record, "archive_sha256": "d" * 64, "base_snapshot_commit": "f" * 40,
            "previous_composition": activated["current"],
        }
        auto_selected = {
            **selected, "base_snapshot_commit": "f" * 40,
            "previous_composition": activated["current"],
            "source_inputs": {**selected["source_inputs"], "main": {
                "version": "0.8.1", "source_commit": "c" * 40,
                "run_id": 200, "attempt": 1, "archive_sha256": "d" * 64,
            }},
        }

        def fetch_auto(expected, output):
            (output / "payload").mkdir(parents=True, exist_ok=True)
            (output / "payload/selection.json").write_bytes(site.canonical(auto_selected))
            return auto_record

        self.api.tip.return_value = "f" * 40
        with mock.patch.object(publish, "_fetch_auto_composition", side_effect=fetch_auto), \
             mock.patch.object(publish.store, "index", return_value=activated), \
             mock.patch.object(publish, "_previous", side_effect=previous_ok), \
             mock.patch.object(publish, "_verify_auto_source"), \
             mock.patch.object(publish, "_source_order", return_value=True), \
             mock.patch.object(publish, "_live_identity", return_value=True):
            publish.preflight_auto("c" * 64, work / "next-auto", self.api)
            self.assertEqual(
                publish._read_preflight_plan(work / "next-auto")["current"]["releases"],
                selected["releases"])

    def test_healthy_manual_publication_with_failed_activation_recovers_with_releases(self):
        import copy
        (work, record, plan, selected, origin, marker, restore, restore_pair,
         _, _) = self._manual_release_transaction()
        saved = []

        def commit_then_fail(api, expected, folder, state):
            saved.append(copy.deepcopy(state))
            if len(saved) == 1:
                return "e" * 40
            raise ValueError("HTTP 500")

        with mock.patch.object(publish.store, "commit", side_effect=commit_then_fail), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(publish, "deploy", return_value="91"), \
             mock.patch.object(publish, "_wait_for_live"), \
             self.assertRaisesRegex(ValueError, "inspect result.json"):
            publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)

        self.assertEqual(saved[0]["pending"], record["archive_sha256"])
        self.assertEqual(saved[0]["releases"], plan["current"]["releases"])
        result = site.read_json(work / "result.json")
        self.assertEqual(result["status"], "recovery-required")
        self.assertIn("snapshot activation unconfirmed", result["error"])

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish.site, "verify_site", return_value=marker), \
             mock.patch.object(publish, "_verify_live"), \
             mock.patch.object(publish.store, "index", return_value=saved[0]), \
             mock.patch.object(publish, "_activate", return_value="f" * 40), \
             mock.patch.object(publish, "deploy") as deploy:
            snapshot, activated = publish._reconcile_pending(
                self.api, "e" * 40, saved[0], work / "next")

        self.assertEqual(snapshot, "f" * 40)
        self.assertEqual(activated["current"], record["archive_sha256"])
        self.assertEqual(activated["releases"], selected["releases"])
        self.assertNotIn("pending", activated)
        deploy.assert_not_called()

    def test_manual_pending_unmatched_live_site_and_invalid_state_are_refused(self):
        (work, record, plan, selected, origin, marker, _, restore_pair,
         prior_manifest, _) = self._manual_release_transaction()
        pending_state = {**plan["current"], "pending": record["archive_sha256"]}

        # Unmatched live site is refused without activating or calling Pages.
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_verify_retained_release"), \
             mock.patch.object(publish.site, "verify_site", return_value=marker), \
             mock.patch.object(publish, "_verify_live", side_effect=ValueError("live composition differs")), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaises(publish.PendingRecoveryBlocked):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "unmatched")
        activate.assert_not_called()
        self.api.call.assert_not_called()
        recovery = site.read_json(work / "recovery.json")
        self.assertEqual(recovery["status"], "recovery-required")
        self.assertEqual(recovery["reason"], "pending-manual-live-mismatch")

        # Failed workflow_dispatch origin is refused.
        failed_origin = {**origin, "conclusion": "failure"}
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json", return_value=failed_origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "successful trusted-main manual attempt"):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "failed-origin")
        activate.assert_not_called()

        # Dropping an existing release is refused.
        dropped_selected = {
            **selected,
            "releases": {"0.8.1": selected["releases"]["0.8.1"]},
            "source_inputs": {
                "0.8.1": selected["source_inputs"]["0.8.1"],
                "main": selected["source_inputs"]["main"],
            },
        }

        def restore_dropped(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            return (rec, dropped_selected) if target == record["archive_sha256"] else (rec, sel)

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_dropped), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "existing release"):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "dropped-release")
        activate.assert_not_called()

        # Candidate manifest differing from signed selection is refused.
        def restore_mismatched_manifest(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            if target == record["archive_sha256"]:
                (output / "site/_docs/versions.json").write_bytes(site.canonical(prior_manifest))
            return rec, sel

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_mismatched_manifest), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "pending manual manifest differs"):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "bad-manifest")
        activate.assert_not_called()

        # Bootstrap manual pending record is refused.
        def restore_bootstrap(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            if target == record["archive_sha256"]:
                return {**rec, "bootstrap": self.approval()}, sel
            return rec, sel

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_bootstrap), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "cannot bootstrap"):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "bootstrap-pending")
        activate.assert_not_called()

        # Stale previous_composition is refused.
        def restore_stale_previous(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            if target == record["archive_sha256"]:
                return ({**rec, "previous_composition": "0" * 64},
                        {**sel, "previous_composition": "0" * 64})
            return rec, sel

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_stale_previous), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "assembly provenance differs"):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "stale-previous")
        activate.assert_not_called()

        # Malformed releases shape raises ValueError cleanly before indexing.
        def restore_malformed_releases(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            if target == record["archive_sha256"]:
                return rec, {**sel, "releases": "not-a-dict"}
            return rec, sel

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_malformed_releases), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "invalid releases"):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "bad-releases-type")
        activate.assert_not_called()

        # Prior manifest release identity differing from snapshot index releases is refused.
        def restore_drifted_prior_manifest(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            if target != record["archive_sha256"]:
                drifted = {
                    "versions": {
                        "0.8.0": {"identity": {"version": "0.8.0", "source_commit": "0" * 40}},
                        "main": prior_manifest["versions"]["main"],
                    }
                }
                (output / "site/_docs/versions.json").write_bytes(site.canonical(drifted))
            return rec, sel

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_drifted_prior_manifest), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "prior manifest differs from snapshot index"):
            publish._reconcile_pending(self.api, "e" * 40, pending_state, work / "drifted-prior")
        activate.assert_not_called()

    def test_terminal_manual_recovery_clears_pending_without_redeploying(self):
        import copy
        original_root = self.root
        for outcome in ("unchanged", "restored"):
            with self.subTest(outcome=outcome):
                self.root = original_root / outcome
                self.root.mkdir()
                (work, record, plan, _, _, _, restore, _, _, _) = self._manual_release_transaction()
                saved = []

                def save(api, expected, folder, state):
                    saved.append(copy.deepcopy(state))
                    return "e" * 40

                with mock.patch.object(publish.store, "commit", side_effect=save), \
                     mock.patch.object(publish.store, "restore", side_effect=restore), \
                     mock.patch.object(publish, "deploy", side_effect=ValueError("failed")) as deploy, \
                     mock.patch.object(publish, "_recover", return_value={"status": outcome}), \
                     self.assertRaisesRegex(ValueError, "promotion did not publish"):
                    publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
                self.assertEqual(saved[0]["pending"], record["archive_sha256"])
                self.assertEqual(saved[0]["releases"], plan["current"]["releases"])
                self.assertEqual(saved[1], plan["current"])
                self.assertEqual(site.read_json(work / "result.json")["status"], outcome)
                self.assertEqual(deploy.call_count, 1)
        self.root = original_root

    def test_manual_pending_after_rollback_preserves_retained_release_roster(self):
        (work, record, plan, selected, origin, marker, _, restore_pair,
         prior_manifest, _) = self._manual_release_transaction()
        # Simulate state after rollback() to an older composition: snapshot index retains 0.8.1,
        # while the live prior manifest only contains 0.8.0.
        rolled_back_state = {
            **plan["current"],
            "releases": selected["releases"],
            "pending": record["archive_sha256"],
        }
        with mock.patch.object(publish, "_restore_composition", side_effect=restore_pair), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_verify_retained_release") as verify_release, \
             mock.patch.object(publish.site, "verify_site", return_value=marker), \
             mock.patch.object(publish, "_verify_live"), \
             mock.patch.object(publish.store, "index", return_value=rolled_back_state), \
             mock.patch.object(publish, "_activate", return_value="f" * 40) as activate, \
             mock.patch.object(publish, "deploy") as deploy:
            snapshot, activated = publish._reconcile_pending(
                self.api, "e" * 40, rolled_back_state, work / "after-rollback")
        self.assertEqual(snapshot, "f" * 40)
        self.assertEqual(activated["current"], record["archive_sha256"])
        self.assertEqual(activated["releases"], selected["releases"])
        self.assertNotIn("pending", activated)
        self.assertEqual(verify_release.call_count, 2)
        activate.assert_called_once()
        deploy.assert_not_called()

        # Dropping a retained-only release (present in current["releases"] after rollback, absent
        # from the rolled-back prior manifest) must still be refused.
        retained_dropped_selected = {
            **selected,
            "releases": {"0.8.0": selected["releases"]["0.8.0"]},
            "source_inputs": {
                "0.8.0": selected["source_inputs"]["0.8.0"],
                "main": selected["source_inputs"]["main"],
            },
        }

        def restore_dropped_retained(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            return (rec, retained_dropped_selected) if target == record["archive_sha256"] else (rec, sel)

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_dropped_retained), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "removed an existing snapshot release"):
            publish._reconcile_pending(
                self.api, "e" * 40, rolled_back_state, work / "drop-retained")
        activate.assert_not_called()

        # A prior manifest release missing from or differing from current["releases"] is refused.
        def restore_extra_prior(api, snapshot, target, output):
            rec, sel = restore_pair(api, snapshot, target, output)
            if target != record["archive_sha256"]:
                extra = {
                    **prior_manifest,
                    "versions": {
                        **prior_manifest["versions"],
                        "0.8.2": {"identity": {"version": "0.8.2"}},
                    },
                }
                (output / "site/_docs/versions.json").write_bytes(site.canonical(extra))
            return rec, sel

        with mock.patch.object(publish, "_restore_composition", side_effect=restore_extra_prior), \
             mock.patch.object(publish, "github_json", return_value=origin), \
             mock.patch.object(publish, "_activate") as activate, \
             self.assertRaisesRegex(ValueError, "prior manifest differs from snapshot index"):
            publish._reconcile_pending(
                self.api, "e" * 40, rolled_back_state, work / "extra-prior")
        activate.assert_not_called()

    def test_manual_sha_timeout_activates_immediately_when_candidate_already_live(self):
        import copy
        (work, record, plan, selected, _, marker, restore, _, _, _) = self._manual_release_transaction()
        saved = []

        def save(api, expected, folder, state):
            saved.append(copy.deepcopy(state))
            return ("e" if len(saved) == 1 else "f") * 40

        def sha_timeout(artifact_id, execution_commit, api, wait=None, receipt=None,
                        before_post=None):
            before_post()
            receipt.write_bytes(site.canonical({
                "deployment_id": execution_commit,
                "artifact_id": artifact_id,
                "execution_commit": execution_commit,
                "run_id": int(os.environ["GITHUB_RUN_ID"]),
                "attempt": int(os.environ["GITHUB_RUN_ATTEMPT"]),
            }))
            raise ValueError("Pages deployment timeout")

        candidate_identity = {"kind": "composition", "marker": marker}
        with mock.patch.object(publish.store, "commit", side_effect=save), \
             mock.patch.object(publish.store, "restore", side_effect=restore), \
             mock.patch.object(
                 publish, "_live_identity",
                 side_effect=lambda identity: identity == candidate_identity,
             ) as live, \
             mock.patch.object(publish, "deploy", side_effect=sha_timeout):
            result = publish._retain_and_deploy(record, plan, 9, work, self.api, candidate_id=11)
        self.assertEqual(result["status"], "published")
        self.assertEqual(saved[0]["pending"], record["archive_sha256"])
        self.assertEqual(saved[1]["current"], record["archive_sha256"])
        self.assertEqual(saved[1]["releases"], selected["releases"])
        self.assertNotIn("pending", saved[1])
        live.assert_called_once_with(candidate_identity)
        self.api.call.assert_not_called()


if __name__ == "__main__":
    unittest.main()
