"""Runs the Fuzz workflow phase script against a recording Bazel stand-in."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from python.runfiles import runfiles
from tools import test_timing
from tools.ci import fuzz_lane
from tools.test_executable_fixtures import ExecutableFixtureDirectory


def _result(label, cached_locally=False, cached_remotely=False, strategy="linux-sandbox"):
    result = {"status": "PASSED", "executionInfo": {"strategy": strategy}}
    if cached_locally:
        result["cachedLocally"] = True
    if cached_remotely:
        result["executionInfo"]["cachedRemotely"] = True
    return json.dumps({"id": {"testResult": {"label": label, "run": 1, "shard": 1,
                                             "attempt": 1}},
                       "testResult": result})


_STARTED = json.dumps({"id": {"started": {}}, "started": {"command": "test"}})
_SUMMARY = json.dumps({"id": {"testSummary": {"label": "//a:soak"}},
                       "testSummary": {"overallStatus": "PASSED"}})

# Records its arguments, writes the build events named by $EVENTS to its
# --build_event_json_file, and exits with $STATUS.
_BAZELISK = """\
import json, os, sys
with open(os.environ["CAPTURE"], "w", encoding="utf-8") as capture:
    json.dump([sys.argv[1:], os.getcwd()], capture)
for argument in sys.argv[1:]:
    if argument.startswith("--build_event_json_file="):
        with open(argument.split("=", 1)[1], "w", encoding="utf-8") as events:
            events.write(os.environ["EVENTS"])
sys.exit(int(os.environ["STATUS"]))
"""


class BuildEventTest(unittest.TestCase):
    def test_executed_results_pass(self):
        lines = [_STARTED, _result("//a:soak"), _result("//b:soak", strategy="remote"),
                 _SUMMARY, ""]
        self.assertEqual(fuzz_lane.test_results(lines), [("//a:soak", False), ("//b:soak", False)])
        self.assertEqual(fuzz_lane.problems(lines), [])

    def test_every_cache_kind_fails(self):
        # Bazel reports a disk cache hit as `cachedRemotely` with the strategy "disk cache hit".
        cases = {
            "action cache": _result("//a:soak", cached_locally=True),
            "disk cache": _result("//a:soak", cached_remotely=True, strategy="disk cache hit"),
            "remote cache": _result("//a:soak", cached_remotely=True, strategy="remote cache hit"),
        }
        for name, cached in cases.items():
            with self.subTest(cache=name):
                lines = [_STARTED, _result("//b:soak"), cached, cached]
                self.assertEqual(fuzz_lane.problems(lines),
                                 ["//a:soak was served from a cache instead of executing"])

    def test_no_results_fail(self):
        self.assertEqual(fuzz_lane.problems([_STARTED, ""]),
                         ["the phase reported no test results, so no soak ran"])

    def test_malformed_events_fail(self):
        with self.assertRaisesRegex(ValueError, "line 2 is not a build event"):
            fuzz_lane.problems([_STARTED, "{"])


class FuzzLaneScriptTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.script = Path(runfiles.Create().Rlocation("donner/tools/ci/fuzz_lane.py"))
        cls.executables = ExecutableFixtureDirectory()
        cls.addClassCleanup(cls.executables.cleanup)
        recorder = cls.executables.write("record_bazelisk.py", _BAZELISK)
        cls.executables.write_python_entry("bazelisk", recorder)
        cls.python = cls.executables.write_python3()

    def _run(self, *args, events=(), status=0, extra_env=None):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "capture.json"
            env = dict(os.environ, CAPTURE=str(capture), EVENTS="\n".join(events) + "\n",
                       STATUS=str(status), PATH=str(self.executables.path))
            env.pop("FUZZ_DEFER_FAILURES", None)
            env.pop("FUZZ_FAILURE_FILE", None)
            env.pop("FUZZ_ARTIFACTS_DIR", None)
            env.pop("FUZZ_TESTLOGS_DIR", None)
            if extra_env:
                env.update(extra_env)
            result = subprocess.run([str(self.python), str(self.script), *args], env=env,
                                    capture_output=True, text=True, check=False,
                                    timeout=test_timing.STALL_GUARD_SECONDS)
            call = json.loads(capture.read_text()) if capture.exists() else None
        return result, call

    def test_runs_the_lane_and_accepts_executed_results(self):
        result, (args, cwd) = self._run("fuzz-lane", "//...",
                                        events=[_STARTED, _result("//a:soak")])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(args[:2], ["test", "--config=fuzz-lane"])
        self.assertRegex(args[2], r"^--build_event_json_file=/.+/build_events\.json$")
        self.assertEqual(args[3:], ["--", "//..."])
        self.assertEqual(Path(cwd), self.script.resolve().parents[2])

    def test_cached_result_fails_the_phase_loudly(self):
        result, _ = self._run("fuzz-lane-geode", "//...", events=[
            _result("//a:soak"), _result("//b:soak", cached_remotely=True)])
        self.assertEqual(result.returncode, 1)
        self.assertIn("::error::fuzz-lane-geode: //b:soak was served from a cache instead of "
                      "executing", result.stdout)
        self.assertIn("--nocache_test_results", result.stderr)

    def test_phase_without_results_fails(self):
        result, _ = self._run("fuzz-lane", "//...", events=[_STARTED])
        self.assertEqual(result.returncode, 1)
        self.assertIn("no test results", result.stdout)

    def test_bazel_failure_keeps_its_status(self):
        result, _ = self._run("fuzz-lane", "//...", events=[_result("//a:soak")], status=3)
        self.assertEqual(result.returncode, 3)
        self.assertNotIn("::error::", result.stdout)

    def test_deferred_mode_records_bazel_and_cache_failures_and_continues(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            failure_file = Path(temp_dir) / fuzz_lane.FAILURE_FILENAME
            extra = {"FUZZ_DEFER_FAILURES": "1", "RUNNER_TEMP": temp_dir}

            first, _ = self._run("fuzz-lane", "//...", events=[_result("//a:soak")],
                                 status=3, extra_env=extra)
            self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
            self.assertIn("::error::fuzz-lane: bazelisk exited 3", first.stdout)

            second, _ = self._run("fuzz-lane-geode", "//...",
                                  events=[_result("//b:soak", cached_locally=True)],
                                  status=0, extra_env=extra)
            self.assertEqual(second.returncode, 0, second.stdout + second.stderr)
            self.assertIn("was served from a cache", second.stdout)

            recorded = failure_file.read_text(encoding="utf-8").splitlines()
            self.assertEqual(recorded, [
                "fuzz-lane: bazelisk exited 3",
                "fuzz-lane-geode: //b:soak was served from a cache instead of executing",
            ])

    def test_deferred_mode_without_runner_temp_still_fails_immediately(self):
        result, _ = self._run("fuzz-lane", "//...", events=[_result("//a:soak")],
                              status=3, extra_env={"FUZZ_DEFER_FAILURES": "1", "RUNNER_TEMP": ""})
        self.assertEqual(result.returncode, 3)

    def test_deferred_mode_snapshots_failed_phase_testlogs_before_later_phase_overwrites(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            temp_path = Path(temp_dir)
            real_testlogs = temp_path / "real-testlogs"
            symlink_testlogs = temp_path / "bazel-testlogs"
            symlink_testlogs.symlink_to(real_testlogs)

            soak_dir = real_testlogs / "donner" / "svg" / "svg_document_raster_fuzzer_soak"
            findings_dir = soak_dir / "test.outputs" / "findings"
            findings_dir.mkdir(parents=True)
            (soak_dir / "test.log").write_text("crash log from fuzz-lane\n", encoding="utf-8")
            (findings_dir / "crash-abc123").write_bytes(b"reproducer-bytes")
            (soak_dir / "unrelated.tmp").write_text("ignore me\n", encoding="utf-8")

            extra = {
                "FUZZ_DEFER_FAILURES": "1",
                "RUNNER_TEMP": temp_dir,
                "FUZZ_TESTLOGS_DIR": str(symlink_testlogs),
            }
            first, _ = self._run("fuzz-lane", "//...", events=[_result("//a:soak")],
                                 status=3, extra_env=extra)
            self.assertEqual(first.returncode, 0, first.stdout + first.stderr)

            # Simulate a subsequent overlapping phase overwriting bazel-testlogs with a clean run.
            (soak_dir / "test.log").write_text("clean log from fuzz-lane-text-full\n",
                                               encoding="utf-8")
            (findings_dir / "crash-abc123").unlink()

            second, _ = self._run("fuzz-lane-text-full", "//...", events=[_result("//a:soak")],
                                  status=0, extra_env=extra)
            self.assertEqual(second.returncode, 0, second.stdout + second.stderr)

            retained = (temp_path / fuzz_lane.ARTIFACTS_DIRNAME / "fuzz-lane" /
                        "donner" / "svg" / "svg_document_raster_fuzzer_soak")
            self.assertEqual((retained / "test.log").read_text(encoding="utf-8"),
                             "crash log from fuzz-lane\n")
            self.assertEqual((retained / "test.outputs" / "findings" / "crash-abc123").read_bytes(),
                             b"reproducer-bytes")
            self.assertFalse((retained / "unrelated.tmp").exists())

    def test_usage_errors_run_nothing(self):
        for args in ((), ("fuzz-lane",), ("--config=fuzz-lane", "//..."),
                     ("fuzz-lane", "--cache_test_results=yes", "//...")):
            with self.subTest(args=args):
                result, call = self._run(*args)
                self.assertEqual(result.returncode, 2)
                self.assertIsNone(call)
                self.assertIn("Usage: tools/ci/fuzz_lane.py LANE PATTERN...", result.stderr)


if __name__ == "__main__":
    unittest.main()
