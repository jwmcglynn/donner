"""Tests for the path-safe per-target proof retained with coverage reports."""

from contextlib import redirect_stderr
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))

import coverage_run_proof as proof


_REVISION = "a" * 40
_LABEL = "//donner/editor/repro:replay_resource_budget_tests"
_SECRET_URI = "file:///private/runner-host/secret-path/test.log"


class CoverageRunProofTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.bep = self.root / "bep.json"
        self.report = self.root / "filtered_report.dat"
        self.report.write_text(
            "SF:donner/editor/repro/ReplayResourceBudget.h\n"
            "DA:1,1\n"
            "DA:2,0\n"
            "BRDA:1,0,0,1\n"
            "BRDA:1,0,1,0\n"
            "end_of_record\n",
            encoding="utf-8",
        )
        self.write_bep()

    def write_bep(self, *, complete=True, status="PASSED"):
        events = [
            {
                "id": {"testSummary": {"label": _LABEL, "configuration": {"id": "abc123"}}},
                "testSummary": {"overallStatus": status, "passed": [{"uri": _SECRET_URI}]},
            },
            {
                "id": {
                    "targetConfigured": {
                        "label": "//donner/editor:platform_only_test",
                        "configuration": {"id": "abc123"},
                    }
                },
                "aborted": {"reason": "SKIPPED"},
            },
            {
                "id": {"buildFinished": {}},
                "finished": {"overallSuccess": True, "exitCode": {"name": "SUCCESS"}},
            },
        ]
        if complete:
            events.append({"id": {"buildMetrics": {}}, "lastMessage": True})
        self.bep.write_text(
            "".join(json.dumps(event) + "\n" for event in events), encoding="utf-8"
        )

    def make_proof(self, **changes):
        arguments = {
            "bep": self.bep,
            "report": self.report,
            "patterns": "//donner/...",
            "event": "workflow_dispatch",
            "ref": "refs/heads/release/v0.8.1",
            "revision": _REVISION,
        }
        arguments.update(changes)
        return proof.make_proof(**arguments)

    def run_cli(self):
        diagnostic = StringIO()
        with redirect_stderr(diagnostic):
            status = proof.main([
                "--bep", str(self.bep),
                "--report", str(self.report),
                "--patterns", "//donner/...",
                "--event", "workflow_dispatch",
                "--ref", "refs/heads/release/v0.8.1",
                "--revision", _REVISION,
                "--output", str(self.root / "coverage-proof.json"),
            ])
        return status, diagnostic.getvalue()

    def test_complete_release_proof_retains_status_and_line_universe_without_uris(self):
        result = self.make_proof()
        self.assertEqual(result["schema"], 2)
        self.assertEqual(result["scope"], "complete-release")
        self.assertEqual(result["event"], "workflow_dispatch")
        self.assertEqual(result["selection"], {"patterns": ["//donner/..."], "pattern_count": 1})
        self.assertEqual(result["test_statuses"], [
            {"label": _LABEL, "configuration": "abc123", "status": "PASSED"}
        ])
        self.assertEqual(result["skipped_targets"], [
            {
                "label": "//donner/editor:platform_only_test",
                "configuration": "abc123",
                "status": "SKIPPED",
            }
        ])
        self.assertEqual(result["report"]["source_files"], 1)
        self.assertEqual(result["report"]["executable_lines"], 2)
        self.assertEqual(result["report"]["fully_covered_lines"], 0)
        self.assertEqual(result["report"]["partial_lines"], 1)
        self.assertEqual(result["report"]["missed_lines"], 1)
        self.assertEqual(result["line_universe"], [
            {"source_file": "donner/editor/repro/ReplayResourceBudget.h", "lines": [1, 2]}
        ])
        self.assertEqual(result["file_coverage"], [{
            "source_file": "donner/editor/repro/ReplayResourceBudget.h",
            "executable_lines": 2,
            "fully_covered_lines": 0,
            "partial_lines": 1,
            "missed_lines": 1,
            "branches_hit": 1,
            "branches_found": 2,
        }])
        self.assertNotIn(_SECRET_URI, json.dumps(result))
        self.assertIn("Complete release tree", proof.summary_markdown(result))

    def test_rejects_runs_that_are_not_dispatched_on_the_release_branch(self):
        """Only the release branch's own dispatched run may prove this source's coverage."""
        cases = (
            {"event": "pull_request", "ref": "refs/pull/123/merge"},
            {"event": "push", "ref": "refs/heads/release/v0.8.1"},
            {"event": "schedule", "ref": "refs/heads/release/v0.8.1"},
            {"event": "workflow_dispatch", "ref": "refs/heads/main"},
            {"event": "schedule", "ref": "refs/heads/main"},
            {"event": "workflow_dispatch", "ref": "refs/tags/v0.8.1"},
            {"event": "workflow_dispatch", "ref": "refs/heads/release/v0.8.10"},
            {"event": "workflow_dispatch", "ref": "refs/heads/feature"},
            {"event": "schedule", "ref": "refs/heads/feature"},
        )
        for changes in cases:
            with self.subTest(**changes):
                with self.assertRaisesRegex(ValueError, "not a dispatched release branch run"):
                    self.make_proof(**changes)

    def test_rejects_incomplete_or_failed_bep(self):
        self.write_bep(complete=False)
        with self.assertRaisesRegex(ValueError, "complete successful"):
            self.make_proof()
        self.write_bep(status="FAILED")
        with self.assertRaisesRegex(ValueError, "failed or incomplete"):
            self.make_proof()

    def test_rejects_any_selection_other_than_the_complete_product_tree(self):
        for patterns in ("//donner/base/...", "//donner/... //tools/...", "//..."):
            with self.subTest(patterns=patterns):
                with self.assertRaisesRegex(
                    ValueError, "must select exactly the complete product target tree"
                ):
                    self.make_proof(patterns=patterns)
        with self.assertRaisesRegex(ValueError, "invalid pattern"):
            self.make_proof(patterns="")

    def test_rejects_private_lcov_paths_and_unsafe_labels(self):
        self.report.write_text(
            "SF:/private/runner-host/src.cc\nDA:1,1\nend_of_record\n", encoding="utf-8"
        )
        with self.assertRaisesRegex(ValueError, "non-public source path"):
            self.make_proof()

        self.report.write_text(
            "SF:donner/editor/repro/ReplayResourceBudget.h\nDA:1,1\nend_of_record\n",
            encoding="utf-8",
        )
        events = [json.loads(line) for line in self.bep.read_text().splitlines()]
        events[0]["id"]["testSummary"]["label"] = "//donner/evil\nsecret:target"
        self.bep.write_text(
            "".join(json.dumps(event) + "\n" for event in events), encoding="utf-8"
        )
        with self.assertRaisesRegex(ValueError, "invalid test summary"):
            self.make_proof()

    def test_cli_writes_a_report_and_summary_without_raw_bep_paths(self):
        artifact = self.root / "coverage-proof.json"
        summary = self.root / "summary.md"
        status = proof.main([
            "--bep", str(self.bep),
            "--report", str(self.report),
            "--patterns", "//donner/...",
            "--event", "workflow_dispatch",
            "--ref", "refs/heads/release/v0.8.1",
            "--revision", _REVISION,
            "--output", str(artifact),
            "--step-summary", str(summary),
        ])
        self.assertEqual(status, 0)
        self.assertEqual(json.loads(artifact.read_text())["test_counts"], {"PASSED": 1})
        self.assertNotIn(_SECRET_URI, artifact.read_text())
        self.assertIn("Processed LCOV universe: 1 source files", summary.read_text())

    def test_cli_reports_distinct_sanitized_validation_and_io_failures(self):
        self.write_bep(status="FAILED")
        status, diagnostic = self.run_cli()
        self.assertEqual(status, 1)
        self.assertIn("build-event stream contains a failed or incomplete test", diagnostic)
        self.assertNotIn(_SECRET_URI, diagnostic)

        self.write_bep(status="UNKNOWN")
        status, diagnostic = self.run_cli()
        self.assertEqual(status, 1)
        self.assertIn("build-event stream has an unknown test status", diagnostic)

        self.write_bep()
        self.report.write_text(self.report.read_text() * 2, encoding="utf-8")
        status, diagnostic = self.run_cli()
        self.assertEqual(status, 1)
        self.assertIn("filtered LCOV repeats a source file record", diagnostic)

        self.report.write_text(
            "SF:/private/runner-host/secret-path/source.cc\nDA:1,1\nend_of_record\n",
            encoding="utf-8",
        )
        status, diagnostic = self.run_cli()
        self.assertEqual(status, 1)
        self.assertIn("filtered LCOV contains a non-public source path", diagnostic)
        self.assertNotIn("/private/runner-host/secret-path", diagnostic)

        self.report.unlink()
        status, diagnostic = self.run_cli()
        self.assertEqual(status, 1)
        self.assertIn("filtered LCOV could not be read", diagnostic)
        self.assertNotIn(str(self.root), diagnostic)

    def test_cli_hides_unexpected_parser_error_detail(self):
        with patch.object(
            proof,
            "collect_lcov_metrics",
            side_effect=ValueError("unexpected parser detail /private/runner-host/secret-path"),
        ):
            status, diagnostic = self.run_cli()
        self.assertEqual(status, 1)
        self.assertIn("coverage data is malformed", diagnostic)
        self.assertNotIn("/private/runner-host/secret-path", diagnostic)


if __name__ == "__main__":
    unittest.main()
