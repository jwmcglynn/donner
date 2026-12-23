"""Hosted browser evidence is tied to its test label, package and declared output."""
import contextlib
import io
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from zipfile import ZipFile

from editor_wasm_evidence import BUDGETS, HOSTED, RESIDENCY, selected_browsers, stage
from hosted_editor_selection import PACKAGE_ROOTS, select


class HostedEvidenceTest(unittest.TestCase):
    def setUp(self):
        self.temporary = TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name).resolve()
        self.destination = self.root / "evidence"

    def event(self, label, status="PASSED"):
        package, name = label[2:].split(":")
        logs = self.root / "config/testlogs" / package / name
        archives = logs / "test.outputs"
        archives.mkdir(parents=True, exist_ok=True)
        (logs / "test.log").write_text("Editor browser cases passed: 3\n")
        archive = archives / "outputs.zip"
        with ZipFile(archive, "w") as output:
            output.writestr("playwright/fixture/gpu-residency-accounting.json", b"{}")
        return {"id": {"testResult": {"label": label}}, "testResult": {
            "status": status, "testActionOutput": [
                {"name": "test.log", "uri": (logs / "test.log").as_uri()},
                {"name": "test.outputs__outputs.zip", "uri": archive.as_uri()},
            ]}}

    def test_all_projects_have_separate_outputs_and_case_counts(self):
        stream = (json.dumps(self.event(label)) for label in HOSTED)
        stage(stream, self.root, self.destination)
        self.assertEqual(len(list(self.destination.glob("*/outputs.zip"))), 7)
        self.assertEqual([p.read_text() for p in self.destination.glob("*/case-count.txt")], ["3\n"] * 7)
        with self.assertRaisesRegex(ValueError, "Missing hosted browser evidence"):
            stage([], self.root, self.destination)

    def test_browser_subset_requires_exact_positive_evidence(self):
        first, other = sorted(HOSTED)[:2]
        event = json.dumps(self.event(first))
        stage([event], self.root, self.destination, subset={first})
        counts = [p.read_text() for p in self.destination.glob("*/case-count.txt")]
        self.assertEqual(counts, ["3\n"])
        with self.assertRaisesRegex(ValueError, "Missing hosted browser evidence"):
            stage([], self.root, self.destination, subset={first})
        with self.assertRaisesRegex(ValueError, "Unexpected hosted browser result"):
            stage([event], self.root, self.destination, subset={other})

    def test_invalid_browser_selection_is_rejected(self):
        label = sorted(HOSTED)[0]
        for labels in (
            "",
            f"{label} {label}",
            "//donner/editor/wasm/tests:hosted_firefox_quarantine_report",
            "//tools/ci:hosted_editor_wasm_graph",
        ):
            with self.subTest(labels=labels):
                with self.assertRaisesRegex(ValueError, "Invalid hosted Editor Wasm"):
                    selected_browsers(labels)
        self.assertEqual(selected_browsers(label), {label})

    def test_selection_distinguishes_complete_unaffected_subset_and_full(self):
        browser = sorted(HOSTED)[0]
        audit = "//test:wasm_audit"
        roots = HOSTED | PACKAGE_ROOTS | {audit}
        controls = (
            ({"//unrelated:documentation"}, roots, ("unaffected", ())),
            ({browser}, roots, ("browser_subset", (browser,))),
            ({browser, audit}, roots, ("full", ())),
            (PACKAGE_ROOTS, roots, ("full", ())),
            ({browser}, roots - {browser}, ("full", ())),
        )
        for affected, graph, expected in controls:
            with self.subTest(affected=affected, graph=graph):
                self.assertEqual(select(affected, graph), expected)

    def test_failed_browser_without_attachments_retains_its_declared_log(self):
        label = sorted(HOSTED)[0]
        event = self.event(label, "FAILED")
        event["testResult"]["testActionOutput"] = event["testResult"]["testActionOutput"][:1]
        stage([json.dumps(event)], self.root, self.destination, complete=False)
        self.assertEqual(len(list(self.destination.glob("*/test.log"))), 1)

    def test_webgpu_accounting_cannot_be_replaced_by_a_case_count(self):
        label = sorted(RESIDENCY)[0]
        event = self.event(label)
        event["testResult"]["testActionOutput"] = event["testResult"]["testActionOutput"][:1]
        with self.assertRaisesRegex(ValueError, "Missing declared browser output archive"):
            stage([json.dumps(event)], self.root, self.destination)

    def test_rejects_another_targets_local_output(self):
        first, other = sorted(HOSTED)[:2]
        event = self.event(first)
        event["testResult"]["testActionOutput"] = self.event(other)["testResult"]["testActionOutput"]
        with self.assertRaisesRegex(ValueError, "Unexpected Bazel output"):
            stage([json.dumps(event)], self.root, self.destination, complete=False)

    def test_budget_report_captures_renderer_editor_and_asyncify_lines(self):
        targets = ("donner/editor/wasm:hosted_wasm_geode_package_size_tests",
                   "donner/svg/renderer/wasm:hosted_wasm_size_tests")
        for target in (name + suffix for name in targets for suffix in ("", "_report")):
            with self.subTest(target=target):
                label = "//" + target
                self.assertIn(label, BUDGETS)
                event = self.event(label)
                log = self.root / "config/testlogs" / target.replace(":", "/") / "test.log"
                log.write_text(
                    "unrelated log line\n"
                    "renderer-payload-budget metric=wasm_raw actual=100 limit=200 delta=-100\n"
                    "editor-payload-budget metric=wasm_raw actual=300 limit=400 delta=-100\n"
                    "editor-asyncify-payload-budget metric=wasm_raw actual=500 limit=600 delta=-100\n"
                    "editor-other-payload-budget metric=wasm_raw actual=700 limit=800 delta=-100\n"
                )
                captured = io.StringIO()
                with contextlib.redirect_stdout(captured):
                    stage([json.dumps(event)], self.root, self.destination, complete=False)
                self.assertEqual(
                    captured.getvalue().splitlines(),
                    [
                        "renderer-payload-budget metric=wasm_raw actual=100 limit=200 delta=-100",
                        "editor-payload-budget metric=wasm_raw actual=300 limit=400 delta=-100",
                        "editor-asyncify-payload-budget metric=wasm_raw actual=500 limit=600 delta=-100",
                    ],
                )

    def test_missing_size_log_keeps_browser_evidence_of_a_failed_run(self):
        size = self.event("//donner/editor/wasm:hosted_wasm_geode_package_size_tests", "FAILED")
        size["testResult"]["testActionOutput"] = []
        stream = [json.dumps(size), json.dumps(self.event(sorted(HOSTED)[0], "FAILED"))]
        captured = io.StringIO()
        with contextlib.redirect_stdout(captured):
            stage(stream, self.root, self.destination, complete=False)
        self.assertIn("no size report: KeyError('test.log')", captured.getvalue())
        self.assertEqual(len(list(self.destination.glob("*/test.log"))), 1)
        with self.assertRaisesRegex(KeyError, "test.log"):
            stage(stream, self.root, self.destination)

    def _layout_event(self, label, rel_log, rel_archive=None, *, status="PASSED",
                      run=1, shard=1, attempt=1, cases=3):
        package, name = label[2:].split(":")
        target_dir = self.root / "config/testlogs" / package / name
        log_path = target_dir / rel_log
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text(f"Editor browser cases passed: {cases}\n")
        outputs = [{"name": "test.log", "uri": log_path.as_uri()}]
        if rel_archive is not None:
            archive = target_dir / rel_archive
            archive.parent.mkdir(parents=True, exist_ok=True)
            with ZipFile(archive, "w") as output:
                output.writestr("playwright/fixture/gpu-residency-accounting.json", b"{}")
            outputs.append({"name": "test.outputs__outputs.zip", "uri": archive.as_uri()})
        return {
            "id": {"testResult": {"label": label, "run": run, "shard": shard, "attempt": attempt}},
            "testResult": {"status": status, "testActionOutput": outputs},
        }

    def test_sharded_multirun_and_retried_layouts_are_staged_and_validated(self):
        label = sorted(RESIDENCY)[0]
        short_name = label.split(":")[1].removeprefix("hosted_")
        # Sharded target: 2 shards with separate archives and summed case counts.
        shard1 = self._layout_event(
            label, "shard_1_of_2/test.log", "shard_1_of_2/test.outputs/outputs.zip",
            shard=1, cases=2)
        shard2 = self._layout_event(
            label, "shard_2_of_2/test.log", "shard_2_of_2/test.outputs/outputs.zip",
            shard=2, cases=5)
        stage([json.dumps(shard1), json.dumps(shard2)], self.root, self.destination, subset={label})
        self.assertEqual((self.destination / short_name / "case-count.txt").read_text(), "7\n")
        self.assertTrue((self.destination / short_name / "shard_1_of_2/outputs.zip").is_file())
        self.assertTrue((self.destination / short_name / "shard_2_of_2/outputs.zip").is_file())

        # Retried target: attempt 1 fails with test_attempts/, attempt 2 passes.
        retry_dest = self.root / "evidence-retry"
        attempt1 = self._layout_event(
            label, "test_attempts/attempt_1.log", "test_attempts/attempt_1.outputs/outputs.zip",
            status="FAILED", attempt=1, cases=0)
        attempt2 = self._layout_event(
            label, "test.log", "test.outputs/outputs.zip", status="PASSED", attempt=2, cases=4)
        stage([json.dumps(attempt1), json.dumps(attempt2)], self.root, retry_dest, subset={label})
        self.assertEqual((retry_dest / short_name / "case-count.txt").read_text(), "4\n")
        self.assertTrue((retry_dest / short_name / "outputs.zip").is_file())

        # Multi-run + combined shard/run layout.
        multirun_dest = self.root / "evidence-multirun"
        run1 = self._layout_event(
            label, "run_1_of_2/test.log", "run_1_of_2/test.outputs/outputs.zip", run=1, cases=3)
        run2 = self._layout_event(
            label, "run_2_of_2/test.log", "run_2_of_2/test.outputs/outputs.zip", run=2, cases=3)
        stage([json.dumps(run1), json.dumps(run2)], self.root, multirun_dest, subset={label})
        self.assertEqual((multirun_dest / short_name / "case-count.txt").read_text(), "6\n")

        # Partial failure with retried attempt layout.
        partial_dest = self.root / "evidence-partial"
        failed_attempt = self._layout_event(
            label, "shard_1_of_2_run_1_of_2/test_attempts/attempt_1.log",
            "shard_1_of_2_run_1_of_2/test_attempts/attempt_1.outputs/outputs.zip",
            status="FAILED", attempt=1, cases=0)
        stage([json.dumps(failed_attempt)], self.root, partial_dest, complete=False, subset={label})
        self.assertTrue((partial_dest / short_name / "test.log").is_file())
        self.assertTrue((partial_dest / short_name / "outputs.zip").is_file())

        # Unexpected non-Bazel intermediate directory is rejected.
        bad = self._layout_event(label, "arbitrary/test.log", "arbitrary/test.outputs/outputs.zip")
        with self.assertRaisesRegex(ValueError, "Unexpected Bazel output"):
            stage([json.dumps(bad)], self.root, self.root / "evidence-bad", complete=False, subset={label})

    def test_missing_shard_summary_mismatch_and_invalid_identity_fail_closed(self):
        label = sorted(RESIDENCY)[0]
        # Dropped shard: shard_1_of_2 without shard_2_of_2 must fail closed when complete=True.
        shard1 = self._layout_event(
            label, "shard_1_of_2/test.log", "shard_1_of_2/test.outputs/outputs.zip",
            shard=1, cases=2)
        with self.assertRaisesRegex(ValueError, "Incomplete shards/runs"):
            stage([json.dumps(shard1)], self.root, self.root / "evidence-dropped", subset={label})

        # testSummary declaring 2 shards when only 1 unsharded result is present fails closed.
        single = self._layout_event(label, "test.log", "test.outputs/outputs.zip", shard=1, cases=3)
        summary_two = {
            "id": {"testSummary": {"label": label}},
            "testSummary": {"overallStatus": "PASSED", "runCount": 1, "shardCount": 2},
        }
        with self.assertRaisesRegex(ValueError, "Incomplete shards/runs"):
            stage([json.dumps(single), json.dumps(summary_two)], self.root,
                  self.root / "evidence-summary-incomplete", subset={label})

        # Non-passing testSummary fails closed even if a shard result had status PASSED.
        summary_failed = {
            "id": {"testSummary": {"label": label}},
            "testSummary": {"overallStatus": "FAILED", "runCount": 1, "shardCount": 1},
        }
        with self.assertRaisesRegex(ValueError, "Hosted browser target did not pass"):
            stage([json.dumps(single), json.dumps(summary_failed)], self.root,
                  self.root / "evidence-summary-failed", subset={label})

        # Non-positive or non-integer run/shard/attempt identities are rejected.
        for field, bad_value in (("run", 0), ("shard", "../escape"), ("attempt", True)):
            with self.subTest(field=field, bad_value=bad_value):
                bad = self._layout_event(label, "test.log", "test.outputs/outputs.zip")
                bad["id"]["testResult"][field] = bad_value
                with self.assertRaisesRegex(ValueError, f"Invalid {field}"):
                    stage([json.dumps(bad)], self.root, self.root / "evidence-invalid-id", subset={label})


if __name__ == "__main__":
    unittest.main()
