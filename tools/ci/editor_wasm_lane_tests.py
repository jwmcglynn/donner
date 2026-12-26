"""Runs the Editor WASM lane script against recording stand-ins for Bazel and its checks."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from python.runfiles import runfiles
from tools import test_timing
from tools.test_executable_fixtures import ExecutableFixtureDirectory, write_python_stand_in

_GRAPH = ["//tools/ci:hosted_editor_wasm_graph", "//tools/ci:hosted_editor_wasm_package"]
_BUDGETS = "//tools/ci:hosted_wasm_budgets"
# The flags the build and test calls share, so the test call reuses the build's configuration.
_GRAPH_FLAGS = [
    "--test_output=errors", "--keep_going", "--test_keep_going", "--nobuild_tests_only",
    "--noskip_incompatible_explicit_targets", "--test_tag_filters=", "--flaky_test_attempts=1",
    "--local_resources=local_gpu=1", "--zip_undeclared_test_outputs",
    "--remote_download_outputs=toplevel",
    "--remote_download_regex=.*(test[.]log|test[.]xml|outputs[.]zip)$"]
_EVENTS = ["--nobuild_event_json_file_path_conversion",
           "--build_event_json_file=TEMP/editor-wasm-graph.bep.json"]
_CLOSE_STALL = "--test_env=DONNER_BROWSER_STALL_DIAGNOSTICS=launch-probe"
_COMMANDS = {
    "prefetch": [["bazelisk", "fetch", *_GRAPH, _BUDGETS]],
    "build": [["bazelisk", "build", *_GRAPH_FLAGS, *_GRAPH, _BUDGETS],
              ["bazelisk", "test", *_GRAPH_FLAGS, *_EVENTS, *_GRAPH, _BUDGETS]],
    "prove-lockfile": [
        ["bazelisk", "build", "--config=editor-wasm", "--lockfile_mode=update",
         "//tools/ci:editor_wasm_package"],
        ["bazelisk", "build", "--config=editor-wasm", "--lockfile_mode=error",
         "//tools/ci:editor_wasm_package"],
        ["python3", "-B", "-m", "tools.release_cli", "check-lockfile",
         "--lockfile", "MODULE.bazel.lock"],
        ["cp", "MODULE.bazel.lock", "SNAPSHOT"],
    ],

}


class EditorWasmLaneTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        resolver = runfiles.Create()
        cls.scripts = [Path(resolver.Rlocation("donner/tools/ci/" + name))
                       for name in ("editor_wasm_lane.sh", "lane.sh")]
        cls.executables = ExecutableFixtureDirectory()
        cls.addClassCleanup(cls.executables.cleanup)
        recorder = cls.executables.path / "record.py"
        # Records the command and its working directory, exits with FAIL's status when this is
        # call number FAIL_CALL, and otherwise performs a recorded `cp`.
        recorder.write_text(
            "import json, os, shutil, sys\n"
            "command = sys.argv[1:]\n"
            "with open(os.environ['CAPTURE'], 'a', encoding='utf-8') as capture:\n"
            "    capture.write(json.dumps([command, os.getcwd()]) + '\\n')\n"
            "with open(os.environ['CAPTURE'], encoding='utf-8') as capture:\n"
            "    call = len(capture.read().splitlines())\n"
            "if str(call) == os.environ['FAIL_CALL']:\n"
            "    sys.exit(int(os.environ['FAIL_STATUS']))\n"
            "if command[0] == 'cp':\n"
            "    shutil.copyfile(command[1], command[2])\n",
            encoding="utf-8",
        )
        (cls.executables.path / "bin").mkdir()
        for tool in ("bazelisk", "python3", "cp"):
            write_python_stand_in(cls.executables.path / "bin" / tool, recorder, tool)
        cls.host = cls.executables.path / "host"
        cls.host.mkdir()
        for tool in ("dirname", "sed"):
            os.symlink(shutil.which(tool), cls.host / tool)
        cls.bash = shutil.which("bash")

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="editor wasm lane ")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.repo = self.work / "repo"
        (self.repo / "tools" / "ci").mkdir(parents=True)
        for script in self.scripts:
            shutil.copy(script, self.repo / "tools" / "ci" / script.name)
        (self.repo / "MODULE.bazel.lock").write_text('{"lockFileVersion": 26}\n')
        self.snapshot = self.work / "runner temp" / "editor-wasm-module.lock"
        self.snapshot.parent.mkdir()
        self.capture = self.work / "calls.jsonl"
        self.summary = self.work / "summary.md"

    def _expected(self, command):
        return [[str(self.snapshot) if word == "SNAPSHOT" else word.replace("=TEMP/", "=" + str(self.snapshot.parent) + "/") for word in call]
                for call in _COMMANDS[command]]

    def _run(self, *args, fail_call=0, fail_status=0, budget_mode=None, source_revision=None,
             browser_targets=None, event="pull_request", runner=None):
        self.capture.write_text("", encoding="utf-8")
        self.summary.write_text("", encoding="utf-8")
        env = dict(os.environ, RUNNER_TEMP=str(self.snapshot.parent), CAPTURE=str(self.capture), FAIL_CALL=str(fail_call),
                   FAIL_STATUS=str(fail_status), GITHUB_STEP_SUMMARY=str(self.summary),
                   PATH=os.pathsep.join((str(self.executables.path / "bin"), str(self.host))))
        env.pop("GITHUB_SHA", None)
        if source_revision is not None:
            env["GITHUB_SHA"] = source_revision
        env.pop("PAYLOAD_BUDGET_MODE", None)
        if budget_mode is not None:
            env["PAYLOAD_BUDGET_MODE"] = budget_mode
        env.pop("HOSTED_EDITOR_BROWSER_TARGETS", None)
        if browser_targets is not None:
            env["HOSTED_EDITOR_BROWSER_TARGETS"] = browser_targets
        env["GITHUB_EVENT_NAME"] = event
        env.pop("RUNNER_ENVIRONMENT", None)
        if runner is not None:
            env["RUNNER_ENVIRONMENT"] = runner
        result = subprocess.run([self.bash, str(self.repo / "tools/ci/editor_wasm_lane.sh"),
                                 *args], cwd=self.work, env=env, capture_output=True, text=True,
                                check=False, timeout=test_timing.STALL_GUARD_SECONDS)
        calls = []
        for line in self.capture.read_text().splitlines():
            command, cwd = json.loads(line)
            self.assertEqual(cwd, str(self.repo.resolve()), command)
            calls.append(command)
        return result, calls

    def _args(self, command):
        return (command, str(self.snapshot)) if command == "prove-lockfile" else (command,)

    def test_each_subcommand_runs_the_workflow_commands_in_order_from_the_repository_root(self):
        for command in _COMMANDS:
            with self.subTest(command=command):
                result, calls = self._run(*self._args(command))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, self._expected(command))
                count = len(_COMMANDS[command])
                self.assertEqual(result.stdout.count("::group::"), count)
                self.assertEqual(result.stdout.count("::endgroup::"), count)
                self.assertEqual(self.summary.read_text().count("| passed |"), count)

    def test_browser_subset_fetch_and_test_only_the_selected_test(self):
        selected = "//donner/editor/wasm/tests:hosted_firefox_composited_invariants_test"
        validation = ["python3", "tools/ci/hosted_editor_selection.py",
                      "--validate-browser-targets"]
        for command in ("prefetch", "build"):
            with self.subTest(command=command):
                result, calls = self._run(command, browser_targets=selected)
                self.assertEqual(result.returncode, 0, result.stderr)
                expected = [call[:-3] + [selected] for call in self._expected(command)]
                self.assertEqual(calls, [validation, *expected])

    def test_everything_is_built_before_the_first_test_from_the_same_roots_and_flags(self):
        for options in ({}, {"budget_mode": "report"}, {"source_revision": "a" * 40},
                        {"runner": "github-hosted"}):
            with self.subTest(**options):
                result, calls = self._run("build", **options)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual([call[:2] for call in calls],
                                 [["bazelisk", "build"], ["bazelisk", "test"]])
                events = {word.replace("=TEMP/", "=" + str(self.snapshot.parent) + "/")
                          for word in _EVENTS}
                self.assertEqual([word for word in calls[1][2:] if word not in events],
                                 calls[0][2:])

    def test_only_an_ephemeral_hosted_runner_records_a_browser_that_does_not_close(self):
        result, calls = self._run("build", runner="github-hosted")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([call.count(_CLOSE_STALL) for call in calls], [1, 1])
        for call in calls:
            call.remove(_CLOSE_STALL)
        self.assertEqual(calls, self._expected("build"))
        for runner in ("self-hosted", "", None):
            with self.subTest(runner=runner):
                result, calls = self._run("build", runner=runner)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(calls, self._expected("build"))

    def test_non_pr_cannot_narrow_the_release_graph(self):
        selected = "//donner/editor/wasm/tests:hosted_firefox_composited_invariants_test"
        for event in ("push", "schedule", "workflow_dispatch"):
            with self.subTest(event=event):
                result, calls = self._run("build", browser_targets=selected, event=event)
                self.assertEqual(result.returncode, 2)
                self.assertEqual(calls, [])

    def test_ci_source_revision_reaches_every_editor_package_phase(self):
        for revision in ("a" * 40, "b" * 40):
            for command in ("prefetch", "build", "prove-lockfile"):
                result, calls = self._run(*self._args(command), source_revision=revision)
                self.assertEqual(result.returncode, 0, result.stderr)
                editor_calls = [call for call in calls if call[0] == "bazelisk"]
                self.assertGreater(len(editor_calls), 0, command)
                for call in editor_calls:
                    flags = [word for word in call if word.startswith("--//build_defs:release_source_commit=")]
                    self.assertEqual(flags, ["--//build_defs:release_source_commit=" + revision], call)

    def test_invalid_ci_source_revision_is_refused_before_running_commands(self):
        for revision in ("", "short", "A" * 40, "a" * 39, "a" * 41):
            result, calls = self._run("build", source_revision=revision)
            self.assertNotEqual(result.returncode, 0, revision)
            self.assertEqual(calls, [], revision)

    def test_main_report_mode_only_changes_the_terminal_size_suite(self):
        result, calls = self._run("build", budget_mode="report")
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = self._expected("build")
        for call in expected:
            call[-1] = _BUDGETS + "_report"
        self.assertEqual(calls, expected)

    def test_explicit_enforcement_matches_local_pr_nightly_and_manual_defaults(self):
        default, default_calls = self._run("build")
        enforced, enforced_calls = self._run("build", budget_mode="enforce")
        self.assertEqual(default.returncode, 0, default.stderr)
        self.assertEqual(enforced.returncode, 0, enforced.stderr)
        self.assertEqual(enforced_calls, default_calls)
        self.assertFalse(any("report" in word for call in default_calls for word in call))

    def test_invalid_budget_mode_is_rejected_before_running_commands(self):
        result, calls = self._run("build", budget_mode="disabled")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertEqual(calls, [])

    def test_report_mode_reports_all_numeric_overages_but_keeps_artifact_contracts(self):
        resolver = runfiles.Create()
        script = resolver.Rlocation("donner/donner/editor/wasm/wasm_package_size_tests.py")
        package = self.work / "package"
        package.mkdir()
        (package / "editor.wasm").write_bytes(
            b"\x00asm\x01\x00\x00\x00\x0a\x04\x01\x02\x00\x0b\x0b\x03\x01\x01\x00")
        (package / "editor.js").write_text("requiredBridge")
        command = [sys.executable, script, "--package-dir", str(package),
                   "--max-wasm-raw-bytes=1", "--max-wasm-gzip-bytes=1",
                   "--max-js-raw-bytes=1", "--max-js-gzip-bytes=1",
                   "--max-total-raw-bytes=1", "--max-wasm-function-body-bytes=1",
                   "--max-wasm-data-segments=0", "--expected-js-property=requiredBridge"]
        for mode, expected in (("enforce", 1), ("report", 0)):
            with self.subTest(mode=mode):
                result = subprocess.run([*command, "--payload-budget-mode=" + mode],
                                        capture_output=True, text=True, check=False,
                                        timeout=test_timing.STALL_GUARD_SECONDS)
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                self.assertIn("metric=wasm_raw actual=19 limit=1", result.stdout)
                self.assertIn("metric=total_raw", result.stdout)
                self.assertIn("metric=wasm_function_body actual=2 limit=1 delta=1", result.stdout)
                self.assertIn("metric=wasm_data_segments actual=1 limit=0 delta=1", result.stdout)
        # Without a mode, byte sizes are reported and each structure limit still fails.
        structure_flags = ("--max-wasm-function-body-bytes=1", "--max-wasm-data-segments=0")
        sizes_only = [word for word in command if word not in structure_flags]
        for name, words, expected in (
            ("sizes", sizes_only, 0),
            ("function body", [*sizes_only, structure_flags[0]], 1),
            ("data segments", [*sizes_only, structure_flags[1]], 1),
        ):
            with self.subTest(default_mode=name):
                result = subprocess.run(words, capture_output=True, text=True, check=False,
                                        timeout=test_timing.STALL_GUARD_SECONDS)
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                self.assertIn("metric=wasm_raw actual=19 limit=1", result.stdout)
        for extra in ("--expected-js-property=missingBridge", "--forbidden-js-token=requiredBridge"):
            with self.subTest(contract=extra):
                result = subprocess.run([*command, "--payload-budget-mode=report", extra],
                                        capture_output=True, text=True, check=False,
                                        timeout=test_timing.STALL_GUARD_SECONDS)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        (package / "editor.wasm").write_bytes(b"invalid module")
        result = subprocess.run([*command, "--payload-budget-mode=report"],
                                capture_output=True, text=True, check=False,
                                timeout=test_timing.STALL_GUARD_SECONDS)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("invalid WebAssembly header", result.stderr)
        (package / "editor.wasm").write_bytes(
            b"\x00asm\x01\x00\x00\x00\x0a\x04\x01\x02\x00\x0b\x0b\x03\x01\x01\x00"
            b"/private/var/tmp/_bazel_user/execroot/_main/foo.cc")
        leaked = subprocess.run([*command, "--payload-budget-mode=report"],
                                capture_output=True, text=True, check=False,
                                timeout=test_timing.STALL_GUARD_SECONDS)
        self.assertEqual(leaked.returncode, 1, leaked.stdout + leaked.stderr)
        self.assertIn("leaked host or Bazel checkout path markers", leaked.stderr)
        (package / "editor.wasm").write_bytes(
            b"\x00asm\x01\x00\x00\x00\x0a\x04\x01\x02\x00\x0b\x0b\x03\x01\x01\x00")
        for marker in (
            "/Volumes/work/foo.cc",
            "/var/folders/ab/tmp/foo.cc",
            "/" + "Users/dev/foo.cc",
            "/" + "home/dev/foo.cc",
        ):
            with self.subTest(js_marker=marker):
                (package / "editor.js").write_text("requiredBridge " + marker)
                js_leaked = subprocess.run([*command, "--payload-budget-mode=report"],
                                           capture_output=True, text=True, check=False,
                                           timeout=test_timing.STALL_GUARD_SECONDS)
                self.assertEqual(js_leaked.returncode, 1, js_leaked.stdout + js_leaked.stderr)
                self.assertIn("leaked host or Bazel checkout path markers", js_leaked.stderr)

    def test_jspi_and_asyncify_ceilings_are_enforced_independently(self):
        resolver = runfiles.Create()
        script = resolver.Rlocation("donner/donner/editor/wasm/wasm_package_size_tests.py")
        package = self.work / "dual-package"
        package.mkdir()
        # Small JSPI module (2-byte function body, 19 bytes total).
        jspi_wasm = b"\x00asm\x01\x00\x00\x00\x0a\x04\x01\x02\x00\x0b\x0b\x03\x01\x01\x00"
        # Larger Asyncify module (6-byte function body, 23 bytes total).
        asyncify_wasm = b"\x00asm\x01\x00\x00\x00\x0a\x08\x01\x06\x00\x01\x01\x01\x01\x0b\x0b\x03\x01\x01\x00"
        (package / "editor.wasm").write_bytes(jspi_wasm)
        (package / "editor.js").write_text("requiredBridge")
        (package / "editor-asyncify.wasm").write_bytes(asyncify_wasm)
        (package / "editor-asyncify.js").write_text("requiredBridge")
        (package / "index.html").write_text("<script data-asyncify-fallback></script>")

        base = [
            sys.executable, script, "--package-dir", str(package),
            "--payload-budget-mode=enforce",
            "--max-wasm-raw-bytes=30", "--max-wasm-gzip-bytes=100",
            "--max-wasm-function-body-bytes=8",
            "--max-js-raw-bytes=100", "--max-js-gzip-bytes=100",
            "--max-total-raw-bytes=200", "--max-deployment-raw-bytes=400",
            "--max-wasm-data-segments=4", "--expected-js-property=requiredBridge",
        ]

        # Backwards-compatible call without --max-jspi-* flags passes using --max-wasm-* for both.
        compat = subprocess.run(base, capture_output=True, text=True, check=False,
                                timeout=test_timing.STALL_GUARD_SECONDS)
        self.assertEqual(compat.returncode, 0, compat.stdout + compat.stderr)
        self.assertIn("editor-payload-budget metric=wasm_raw actual=19 limit=30", compat.stdout)
        self.assertIn("editor-asyncify-payload-budget metric=wasm_raw actual=23 limit=30", compat.stdout)

        # Tight JSPI ceilings pass while Asyncify stays under its higher --max-wasm-* ceiling.
        split_ok = subprocess.run(
            [*base, "--max-jspi-wasm-raw-bytes=20", "--max-jspi-wasm-gzip-bytes=100",
             "--max-jspi-wasm-function-body-bytes=3"],
            capture_output=True, text=True, check=False,
            timeout=test_timing.STALL_GUARD_SECONDS,
        )
        self.assertEqual(split_ok.returncode, 0, split_ok.stdout + split_ok.stderr)
        self.assertIn("editor-payload-budget metric=wasm_raw actual=19 limit=20", split_ok.stdout)
        self.assertIn("editor-payload-budget metric=wasm_function_body actual=2 limit=3", split_ok.stdout)
        self.assertIn("editor-asyncify-payload-budget metric=wasm_raw actual=23 limit=30", split_ok.stdout)
        self.assertIn("editor-asyncify-payload-budget metric=wasm_function_body actual=6 limit=8", split_ok.stdout)

        # JSPI raw overage fails even though editor.wasm fits --max-wasm-raw-bytes.
        jspi_raw_fail = subprocess.run(
            [*base, "--max-jspi-wasm-raw-bytes=18"],
            capture_output=True, text=True, check=False,
            timeout=test_timing.STALL_GUARD_SECONDS,
        )
        self.assertEqual(jspi_raw_fail.returncode, 1, jspi_raw_fail.stdout + jspi_raw_fail.stderr)
        self.assertIn("editor-payload-budget metric=wasm_raw actual=19 limit=18 delta=1", jspi_raw_fail.stdout)

        # JSPI function-body overage fails even though editor.wasm fits --max-wasm-function-body-bytes.
        jspi_body_fail = subprocess.run(
            [*base, "--max-jspi-wasm-function-body-bytes=1"],
            capture_output=True, text=True, check=False,
            timeout=test_timing.STALL_GUARD_SECONDS,
        )
        self.assertEqual(jspi_body_fail.returncode, 1, jspi_body_fail.stdout + jspi_body_fail.stderr)
        self.assertIn("editor-payload-budget metric=wasm_function_body actual=2 limit=1 delta=1",
                      jspi_body_fail.stdout)

        # Asyncify overage fails even when JSPI passes its own ceiling.
        asyncify_fail = subprocess.run(
            [*base[:-9], "--max-wasm-raw-bytes=22", "--max-wasm-gzip-bytes=100",
             "--max-wasm-function-body-bytes=8",
             "--max-js-raw-bytes=100", "--max-js-gzip-bytes=100",
             "--max-total-raw-bytes=200", "--max-deployment-raw-bytes=400",
             "--max-wasm-data-segments=4", "--expected-js-property=requiredBridge",
             "--max-jspi-wasm-raw-bytes=20"],
            capture_output=True, text=True, check=False,
            timeout=test_timing.STALL_GUARD_SECONDS,
        )
        self.assertEqual(asyncify_fail.returncode, 1, asyncify_fail.stdout + asyncify_fail.stderr)
        self.assertIn("editor-payload-budget metric=wasm_raw actual=19 limit=20 delta=-1",
                      asyncify_fail.stdout)
        self.assertIn("editor-asyncify-payload-budget metric=wasm_raw actual=23 limit=22 delta=1",
                      asyncify_fail.stdout)

    def test_prove_lockfile_snapshots_the_checked_lockfile(self):
        result, _ = self._run("prove-lockfile", str(self.snapshot))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.snapshot.read_bytes(),
                         (self.repo / "MODULE.bazel.lock").read_bytes())

    def test_first_failing_command_stops_the_lane_with_its_status(self):
        for command, expected in _COMMANDS.items():
            for index in range(len(expected)):
                with self.subTest(command=command, failing=index):
                    result, calls = self._run(*self._args(command), fail_call=index + 1,
                                              fail_status=index + 3)
                    self.assertEqual(result.returncode, index + 3, result.stderr)
                    self.assertEqual(calls, self._expected(command)[:index + 1])
                    self.assertIn("failed (exit %d)" % (index + 3), self.summary.read_text())
                    self.assertIn("::error::", result.stdout)

    def test_a_target_that_fails_to_build_fails_the_lane_after_the_other_tests_ran(self):
        result, calls = self._run("build", fail_call=1, fail_status=1)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(calls, self._expected("build"))
        self.assertIn("| Build editor package and browser tests | failed (exit 1) |",
                      self.summary.read_text())

    def test_a_failed_lockfile_proof_leaves_no_snapshot(self):
        for index in range(3):
            with self.subTest(failing=index):
                result, _ = self._run("prove-lockfile", str(self.snapshot),
                                      fail_call=index + 1, fail_status=1)
                self.assertEqual(result.returncode, 1)
                self.assertFalse(self.snapshot.exists())

    def test_usage_errors_are_rejected_before_any_command(self):
        for args in ((), ("deploy",), ("quarantine",), ("build", "extra"), ("prefetch", "--config=ci"),
                     ("prove-lockfile",), ("prove-lockfile", ""),
                     ("prove-lockfile", "a", "b")):
            with self.subTest(args=args):
                result, calls = self._run(*args)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertEqual(calls, [])
                self.assertIn("editor_wasm_lane.sh prefetch", result.stderr)


if __name__ == "__main__":
    unittest.main()
