"""Unit tests for tools/ci/collect_sanitizer_diagnostics.py."""

import json
import os
from pathlib import Path
import tempfile
import unittest

import collect_sanitizer_diagnostics as diag


def _bep_line(payload):
    return json.dumps(payload) + "\n"


def _test_result_event(label, status, outputs, *, shard=1, attempt=1, details=""):
    return {
        "id": {
            "testResult": {
                "label": label,
                "run": 1,
                "shard": shard,
                "attempt": attempt,
                "configuration": {"id": "cfg1"},
            }
        },
        "testResult": {
            "status": status,
            "statusDetails": details,
            "testAttemptDurationMillis": "1234",
            "executionInfo": {"strategy": "linux-sandbox", "cachedRemotely": False},
            "testActionOutput": outputs,
        },
    }


class CollectSanitizerDiagnosticsTest(unittest.TestCase):
    def test_parses_exit_127_and_timeout_and_inspects_runfiles_and_stages_logs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            workspace = root / "ws"
            diag_dir = root / "diag"
            stage_dir = root / "staged"
            phase_dir = diag_dir / "asan-main"
            phase_dir.mkdir(parents=True)

            # Create fake bazel-out testlogs and bin runfiles.
            out_cfg = root / "execroot/_main/bazel-out/k8-fastbuild"
            log_127 = out_cfg / "testlogs/donner/svg/renderer/tests/geode_test/test.log"
            log_127.parent.mkdir(parents=True)
            log_127.write_text(
                "line 1\n"
                "error while loading shared libraries: libfoo.so.1: cannot open shared object file\n"
                "Program exited with status 127\n",
                encoding="utf-8",
            )
            xml_127 = log_127.parent / "test.xml"
            xml_127.write_text("<testsuites/>", encoding="utf-8")

            log_timeout = out_cfg / "testlogs/donner/base/xml/xml_document_tests/shard_2_of_4/test.log"
            log_timeout.parent.mkdir(parents=True)
            log_timeout.write_text("Running tests...\n-- Test timed out at 60.0s --\n", encoding="utf-8")

            # Create .runfiles with one valid file and one broken symlink under _solib_k8.
            runfiles = out_cfg / "bin/donner/svg/renderer/tests/geode_test.runfiles"
            solib = runfiles / "_main/_solib_k8"
            solib.mkdir(parents=True)
            (solib / "libok.so.1").write_text("", encoding="utf-8")
            broken = solib / "libmissing.so.1"
            os.symlink("/nonexistent/libmissing.so.1", broken)

            bep = phase_dir / "bep.json"
            bep.write_text(
                _bep_line(_test_result_event("//donner/base:pass_test", "PASSED", []))
                + _bep_line(
                    _test_result_event(
                        "//donner/svg/renderer/tests:geode_test",
                        "FAILED",
                        [
                            {"name": "test.log", "uri": log_127.as_uri()},
                            {"name": "test.xml", "uri": xml_127.as_uri()},
                        ],
                    )
                )
                + _bep_line(
                    _test_result_event(
                        "//donner/base/xml:xml_document_tests",
                        "TIMEOUT",
                        [{"name": "test.log", "uri": log_timeout.as_uri()}],
                        shard=2,
                    )
                )
                + _bep_line(
                    {
                        "id": {"testSummary": {"label": "//donner/svg/renderer/tests:geode_test"}},
                        "testSummary": {"overallStatus": "FAILED"},
                    }
                )
                + _bep_line(
                    {
                        "id": {"buildFinished": {}},
                        "finished": {"exitCode": {"code": 3, "name": "TESTS_FAILED"}},
                    }
                ),
                encoding="utf-8",
            )

            summary_path, summary = diag.collect_diagnostics(
                diagnostics_dir=diag_dir,
                workspace_root=workspace,
                stage_testlogs=stage_dir,
            )

            self.assertEqual(summary_path, diag_dir / "summary.txt")
            self.assertTrue(summary_path.is_file())
            self.assertIn("=== Phase: asan-main ===", summary)
            self.assertIn("finished_exit_code: 3 (TESTS_FAILED)", summary)
            self.assertIn("//donner/svg/renderer/tests:geode_test status=FAILED [EXIT-127]", summary)
            self.assertIn("//donner/base/xml:xml_document_tests status=TIMEOUT", summary)
            self.assertNotIn("//donner/base:pass_test", summary)
            self.assertIn(f"BROKEN_SYMLINK {broken} -> /nonexistent/libmissing.so.1", summary)
            self.assertIn("libfoo.so.1", summary)
            self.assertIn("staged_files: 3", summary)

            self.assertTrue(
                (stage_dir / "donner/svg/renderer/tests/geode_test/test.log").is_file()
            )
            self.assertTrue(
                (stage_dir / "donner/svg/renderer/tests/geode_test/test.xml").is_file()
            )
            self.assertTrue(
                (stage_dir / "donner/base/xml/xml_document_tests/shard_2_of_4/test.log").is_file()
            )

    def test_handles_truncated_bep_on_step_timeout_and_falls_back_to_bazel_testlogs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            workspace = root / "ws"
            diag_dir = root / "diag"
            stage_dir = root / "staged"
            phase_dir = diag_dir / "ubsan-main"
            phase_dir.mkdir(parents=True)

            # Truncated BEP stream without buildFinished event.
            (phase_dir / "bep.json").write_text(
                '{"id": {"buildStarted": {}}, "started": {}}\n'
                '{"id": {"testResult": {"label": "//donner/base:truncated"\n',
                encoding="utf-8",
            )

            # Workspace bazel-testlogs fallback contains a regular file and a symlink (skipped).
            fallback_dir = workspace / "bazel-testlogs/donner/base/base_tests"
            fallback_dir.mkdir(parents=True)
            (fallback_dir / "test.log").write_text("fallback log\n", encoding="utf-8")
            os.symlink("/etc/hosts", fallback_dir / "test.xml")

            _, summary = diag.collect_diagnostics(
                diagnostics_dir=diag_dir,
                workspace_root=workspace,
                stage_testlogs=stage_dir,
            )

            self.assertIn("finished_exit_code: (missing - likely timed out or killed)", summary)
            self.assertIn("malformed_bep_lines: 1", summary)
            self.assertIn("staged_files: 1", summary)
            self.assertTrue((stage_dir / "donner/base/base_tests/test.log").is_file())
            self.assertFalse((stage_dir / "donner/base/base_tests/test.xml").exists())

    def test_preserves_partial_on_disk_testlogs_after_prior_bep_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            workspace = root / "ws"
            diag_dir = root / "diag"
            stage_dir = root / "staged"
            phase_dir = diag_dir / "ubsan-main"
            phase_dir.mkdir(parents=True)

            out_cfg = root / "execroot/_main/bazel-out/k8-fastbuild"
            bep_log = out_cfg / "testlogs/donner/base/failed_early/test.log"
            bep_log.parent.mkdir(parents=True)
            bep_log.write_text("from-bep-failure\n", encoding="utf-8")

            # Truncated BEP: one completed failure, then timeout before buildFinished.
            (phase_dir / "bep.json").write_text(
                _bep_line(
                    _test_result_event(
                        "//donner/base:failed_early",
                        "FAILED",
                        [{"name": "test.log", "uri": bep_log.as_uri()}],
                    )
                )
                + '{"id": {"testResult": {"label": "//donner/svg:slow_test"\n',
                encoding="utf-8",
            )

            # On-disk bazel-testlogs holds both a duplicate path and an in-flight partial log.
            dup_log = workspace / "bazel-testlogs/donner/base/failed_early/test.log"
            dup_log.parent.mkdir(parents=True)
            dup_log.write_text("older-workspace-copy\n", encoding="utf-8")

            partial_dir = workspace / "bazel-testlogs/donner/svg/slow_test"
            (partial_dir / "test.outputs").mkdir(parents=True)
            (partial_dir / "test.log").write_text("partial-before-timeout\n", encoding="utf-8")
            (partial_dir / "test.outputs/partial.txt").write_text("evidence\n", encoding="utf-8")

            _, summary = diag.collect_diagnostics(
                diagnostics_dir=diag_dir,
                workspace_root=workspace,
                stage_testlogs=stage_dir,
            )

            self.assertIn("staged_files: 3", summary)
            self.assertEqual(
                (stage_dir / "donner/base/failed_early/test.log").read_text(encoding="utf-8"),
                "from-bep-failure\n",
            )
            self.assertEqual(
                (stage_dir / "donner/svg/slow_test/test.log").read_text(encoding="utf-8"),
                "partial-before-timeout\n",
            )
            self.assertEqual(
                (stage_dir / "donner/svg/slow_test/test.outputs/partial.txt").read_text(
                    encoding="utf-8"
                ),
                "evidence\n",
            )

    def test_unstarted_phase_is_not_reported_as_a_timeout(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            diag_dir = root / "diag"
            (diag_dir / "asan-no-leaks").mkdir(parents=True)
            _, summary = diag.collect_diagnostics(diag_dir, root)
            self.assertIn("=== Phase: asan-no-leaks ===", summary)
            self.assertIn("finished_exit_code: (no BEP file)", summary)
            self.assertNotIn("timed out", summary)

    def test_handles_empty_diagnostics_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            diag_dir = root / "diag"
            summary_path, summary = diag.collect_diagnostics(
                diagnostics_dir=diag_dir,
                workspace_root=root,
            )
            self.assertTrue(summary_path.is_file())
            self.assertIn("No sanitizer phase directories found.", summary)


if __name__ == "__main__":
    unittest.main()
