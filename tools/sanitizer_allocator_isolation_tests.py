"""Exercises the Sanitizers workflow's test commands.

Runs each step's script against a recording Bazel stand-in to check that replacement allocators
stay out of the sanitizer lanes, that the parts of a lane together run every test once, and that a
red phase never skips a later one.
"""

import ast
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from unittest import mock

from python.runfiles import runfiles
from test_executable_fixtures import ExecutableFixtureDirectory
from tools import test_timing


# The exit code Bazel reports when a build succeeds and a test fails.
TESTS_FAILED = 3


def _steps(job):
    """A job's steps, each from its `- name:` line to the next step."""
    return ["- " + step for step in job.split("\n      - ")[1:]]


def _jobs(workflow):
    """Each job's text, keyed by job ID."""
    parts = re.split(r"(?m)^  ([A-Za-z0-9_-]+):\n", workflow.split("\njobs:\n", 1)[1])
    return dict(zip(parts[1::2], parts[2::2]))


def _step_name(step):
    return re.match(r"- name: (.*)\n", step).group(1)


def _test_steps(job):
    """The steps of a job that run Bazel tests."""
    return [step for step in _steps(job) if "bazelisk test" in step]


def _parts(job):
    """The values of each `matrix.include` entry of a job."""
    block = re.search(r"(?m)^        include:\n((?:          .*\n)+)", job).group(1)
    return [dict(re.findall(r"(?m)^(?:- |  )(\w+): (.*)$", re.sub(r"(?m)^ {10}", "", entry)))
            for entry in re.split(r"(?m)^(?=          - )", block) if entry]


def _step_parts(job, step):
    """The parts of a job that run a step."""
    only = re.search(r"(?m)^        if: .*&& matrix\.part == '([\w-]+)' }}$", step)
    return [part for part in _parts(job) if not only or part["part"] == only.group(1)]


def partition_problems(job):
    """Ways the parts of a lane could together miss part of //donner/...

    Whatever one command of a lane leaves out, another command of that lane must select.
    """
    phases = [value.split() for part in _parts(job) for key, value in part.items() if key != "part"]
    selected = [pattern for phase in phases for pattern in phase if not pattern.startswith("-")]
    problems = [] if selected.count("//donner/...") == 1 else ["no single part selects //donner/..."]
    return problems + ["%s is left out of the whole lane" % pattern[1:]
                       for phase in phases for pattern in phase
                       if pattern.startswith("-") and pattern[1:] not in selected]


def later_step_problems(workflow):
    """How a red test step could skip a later test step of its job.

    A step that fails makes GitHub skip the steps after it, unless their `if:` says otherwise. So
    each test step after a job's first must run whenever the first one started, which also keeps
    it from running after a failed setup step or in a cancelled job.
    """
    problems = []
    for job_name, job in sorted(_jobs(workflow).items()):
        steps = _test_steps(job)
        for step in steps:
            if re.search(r"(?m)^        continue-on-error:", step):
                problems.append("%s: '%s' sets continue-on-error, which would hide a red phase"
                                % (job_name, _step_name(step)))
        if len(steps) < 2:
            continue
        first = re.search(r"(?m)^        id: (\S+)$", steps[0])
        if not first:
            problems.append("%s: '%s' has no id for later steps to test"
                            % (job_name, _step_name(steps[0])))
            continue
        # A step may name the one part that runs it.
        required = re.compile(
            r"(?m)^        if: \$\{\{ !cancelled\(\) && steps\.%s\.outcome != 'skipped'"
            r"(?: && matrix\.part == '[\w-]+')? }}$" % re.escape(first.group(1)))
        problems.extend("%s: '%s' does not run after a red '%s'"
                        % (job_name, _step_name(step), _step_name(steps[0]))
                        for step in steps[1:] if not required.search(step))
    return problems


class SanitizerWorkflowFixture(unittest.TestCase):
    """Runs the workflow's step scripts against a Bazel stand-in that records its commands."""

    @classmethod
    def setUpClass(cls):
        resolver = runfiles.Create()
        cls.repo = Path(resolver.Rlocation("donner/tools/ci/test_with_exclusions.py")).parents[2]
        cls.suites = {}
        tree = ast.parse(Path(resolver.Rlocation("donner/tools/ci/BUILD.bazel")).read_text())
        for statement in tree.body:
            if isinstance(statement, ast.Expr) and isinstance(statement.value, ast.Call):
                call = statement.value
                if isinstance(call.func, ast.Name) and call.func.id == "test_suite":
                    attributes = {item.arg: ast.literal_eval(item.value) for item in call.keywords}
                    cls.suites["//tools/ci:" + attributes["name"]] = attributes["tests"]
        cls.workflow = Path(resolver.Rlocation("donner/.github/workflows/sanitizers.yml")).read_text(
            encoding="utf-8"
        )
        cls.executables = ExecutableFixtureDirectory()
        cls.addClassCleanup(cls.executables.cleanup)
        cls.fixture_bin = cls.executables.path
        cls.executables.write_python3()
        (cls.fixture_bin / "bazelisk_fixture.py").write_text(
            "import json, os, sys\n"
            "with open(os.environ['CAPTURE_COMMANDS'], 'a', encoding='utf-8') as output:\n"
            "    output.write(json.dumps(sys.argv[1:]) + '\\n')\n"
            "if sys.argv[1] == 'query':\n"
            "    print('\\n'.join(json.loads(os.environ['QUERY_SUITES'])[sys.argv[-1]]))\n"
            "if sys.argv[1] == 'test':\n"
            "    with open(os.environ['CAPTURE_COMMANDS'], encoding='utf-8') as recorded:\n"
            "        ordinal = sum(json.loads(line)[0] == 'test' for line in recorded)\n"
            "    if str(ordinal) in os.environ.get('FAIL_TEST_COMMANDS', '').split(','):\n"
            "        sys.exit(%d)\n" % TESTS_FAILED,
            encoding="utf-8",
        )
        cls.executables.write_python_entry("bazelisk", cls.fixture_bin / "bazelisk_fixture.py")

    def _run_step(self, name, part, failing=()):
        """(exit code, Bazel test commands) of one step's script in one part of its job.

        `failing` holds the 1-based positions of the test commands that report failed tests.
        """
        marker = f"      - name: {name}\n"
        self.assertIn(marker, self.workflow)
        step = self.workflow.split(marker, 1)[1].split("\n      - ", 1)[0]
        run_marker = "        run: |\n"
        self.assertIn(run_marker, step)
        block = step.split(run_marker, 1)[1]
        lines = []
        for line in block.splitlines():
            if line.strip() and not line.startswith("          "):
                break
            lines.append(line[10:])
        script = "\n".join(lines)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            capture = root / "commands.jsonl"
            query_suites = {f"tests({name})": self._expand_suite(name) for name in self.suites}
            environment = dict(os.environ, CAPTURE_COMMANDS=str(capture),
                               QUERY_SUITES=json.dumps(query_suites), RUNNER_TEMP=str(root),
                               FAIL_TEST_COMMANDS=",".join(str(position) for position in failing))
            environment["PATH"] = str(self.fixture_bin) + os.pathsep + environment["PATH"]
            environment.update(
                (variable, part[key]) for variable, key in
                re.findall(r"(?m)^          (\w+): \$\{\{ matrix\.(\w+) }}$", step))
            result = subprocess.run(
                ["bash", "-euo", "pipefail", "-c", script],
                env=environment,
                cwd=self.repo,
                capture_output=True,
                text=True,
                check=False,
                timeout=test_timing.STALL_GUARD_SECONDS,
            )
            # Each run has its own scratch directory; give it one name in every run's commands.
            recorded = capture.read_text(encoding="utf-8").replace(str(root), "<runner-temp>")
            commands = [json.loads(line) for line in recorded.splitlines()]
            return result.returncode, [command for command in commands if command[0] == "test"]

    def _commands(self, sanitizer):
        """The test commands of every part of one sanitizer's lane."""
        lane = []
        for part in _parts(_jobs(self.workflow)[sanitizer.lower()]):
            status, commands = self._run_step(f"Test //donner/... with {sanitizer}", part)
            self.assertEqual(status, 0)
            lane += commands
        return lane

    @classmethod
    def _expand_suite(cls, label):
        if label.startswith(":"):
            label = "//tools/ci" + label
        if label not in cls.suites:
            return [label]
        return [target for member in cls.suites[label] for target in cls._expand_suite(member)]


class SanitizerAllocatorIsolationTest(SanitizerWorkflowFixture):
    @classmethod
    def _selects(cls, arguments, target):
        patterns = [argument for argument in arguments if re.match(r"^-?//", argument)]

        def matches(pattern):
            if not pattern.endswith("/..."):
                return target in cls._expand_suite(pattern)
            package = target.split(":", 1)[0]
            root = pattern[:-4]
            return package == root or package.startswith(root + "/")

        return any(matches(pattern) for pattern in patterns if not pattern.startswith("-")) and not any(
            matches(pattern[1:]) for pattern in patterns if pattern.startswith("-")
        )

    def test_workflow_fixture_ignores_an_unrelated_inherited_python(self):
        with tempfile.TemporaryDirectory() as directory:
            python = Path(directory) / "python3"
            python.write_text("#!/bin/sh\necho unexpected-inherited-python >&2\nexit 73\n")
            python.chmod(0o755)
            path = directory + os.pathsep + os.environ.get("PATH", os.defpath)
            with mock.patch.dict(os.environ, {"PATH": path}):
                commands = self._commands("ASan")
        self.assertGreater(len(commands), 0)

    def test_recursive_exclusions_cover_the_package_and_descendants(self):
        arguments = ["//donner/...", "-//donner/gpu/..."]
        selection = {
            target: self._selects(arguments, target)
            for target in (
                "//donner/gpu:gpu_tests",
                "//donner/gpu/metal/tests:metal_buffer_bounds_tests",
                "//donner/gpu_tools:tests",
                "//donner/svg/parser:parser_tests",
            )
        }
        self.assertEqual(
            selection,
            {
                "//donner/gpu:gpu_tests": False,
                "//donner/gpu/metal/tests:metal_buffer_bounds_tests": False,
                "//donner/gpu_tools:tests": True,
                "//donner/svg/parser:parser_tests": True,
            },
        )

    def test_replacement_allocator_binaries_are_excluded(self):
        targets = (
            "//donner/benchmarks:svg_parse_allocation_tests",
            "//donner/gpu:gpu_allocation_tests",
            "//donner/gpu/metal/tests:metal_buffer_bounds_tests",
            "//donner/svg/renderer/benchmarks:geode_filter_allocation_tests",
        )
        for sanitizer in ("ASan", "UBSan"):
            commands = self._commands(sanitizer)
            self.assertGreater(len(commands), 0)
            for target in targets:
                with self.subTest(sanitizer=sanitizer, target=target):
                    self.assertEqual(
                        [command for command in commands if self._selects(command, target)],
                        [],
                        f"{sanitizer} must retain its allocator when running {target}",
                    )

    def test_a_part_leaves_out_only_what_another_command_of_its_lane_selects(self):
        for name in ("asan", "ubsan"):
            job = _jobs(self.workflow)[name]
            self.assertEqual(partition_problems(job), [], name)
            whole = "            targets: //donner/... "
            self.assertEqual(job.count(whole), 1, name)
            weakened = {
                "extra exclusion": (whole + "-//donner/css/... ",
                                    "//donner/css/... is left out of the whole lane"),
                "narrower part": ("            targets: //donner/svg/... ",
                                  "no single part selects //donner/..."),
            }
            for case, (targets, expected) in weakened.items():
                with self.subTest(job=name, case=case):
                    self.assertEqual(partition_problems(job.replace(whole, targets)), [expected])

    def test_the_parts_of_a_lane_together_run_each_test_once(self):
        targets = (
            "//donner:threading_symbol_check_test",
            "//donner/editor/tests:editor_shell_tests",
            "//donner/gpu:gpu_tests",
            "//donner/svg/parser:parser_tests",
            "//donner/svg/renderer:geode_excludes_tiny_skia_audit",
            "//donner/svg/renderer/geode:geo_encoder_tests",
            "//donner/svg/renderer/testsuite:sibling_with_the_same_prefix",
            "//donner/svg/renderer/tests:renderer_geode_golden_tests",
            "//donner/svg/renderer/tests:renderer_geode_tests",
            "//donner/svg/renderer/tests:resvg_test_suite_geode",
            "//donner/svg/renderer/tests/qualification:nested_package_tests",
        )
        for sanitizer in ("ASan", "UBSan"):
            commands = self._commands(sanitizer)
            for target in targets:
                with self.subTest(sanitizer=sanitizer, target=target):
                    self.assertEqual(sum(self._selects(command, target) for command in commands), 1)


class SanitizerPhaseContinuationTest(SanitizerWorkflowFixture):
    """A red phase fails its job, and every other phase of that night's run still executes."""

    def test_every_phase_of_a_step_runs_when_another_one_is_red(self):
        phases = 0
        runs = [(job_name, part, _step_name(step)) for job_name, job in _jobs(self.workflow).items()
                for step in _test_steps(job) for part in _step_parts(job, step)]
        for job_name, part, name in runs:
            status, green = self._run_step(name, part)
            self.assertEqual(status, 0, name)
            phases += len(green)
            positions = range(1, len(green) + 1)
            for failing in sorted({(position,) for position in positions} | {tuple(positions)}):
                with self.subTest(job=job_name, part=part["part"], step=name, failing=failing):
                    status, commands = self._run_step(name, part, failing)
                    self.assertEqual(commands, green)
                    self.assertEqual(status, TESTS_FAILED)
        # Each part of ASan: leak-checked and no-leak tests. Each part of UBSan: its tests. The three
        # UBSan corpora run in one part.
        self.assertEqual(phases, 9)

    def test_a_red_part_does_not_cancel_the_other_part(self):
        for job_name in ("asan", "ubsan"):
            job = _jobs(self.workflow)[job_name]
            self.assertIn("      fail-fast: false\n", job, job_name)
            self.assertEqual([part["part"] for part in _parts(job)], ["renderer-tests", "other"])

    def test_later_test_steps_run_after_a_red_step(self):
        self.assertEqual(later_step_problems(self.workflow), [])

    def test_weakened_step_conditions_are_rejected(self):
        condition = ("        if: ${{ !cancelled() && steps.ubsan.outcome != 'skipped' "
                     "&& matrix.part == 'other' }}\n")
        self.assertEqual(self.workflow.count(condition), 1)
        replay = "'Replay untrusted-input fuzzer corpora with UBSan' does not run after a red"
        weakened = {
            "no condition": (self.workflow.replace(condition, ""), replay),
            "success only": (self.workflow.replace(condition, "        if: success()\n"), replay),
            "runs after a failed setup": (
                self.workflow.replace(condition, "        if: always()\n"), replay),
            "first step loses its id": (
                self.workflow.replace("        id: ubsan\n", ""), "has no id for later steps"),
            "red phase hidden": (
                self.workflow.replace("        id: ubsan\n",
                                      "        id: ubsan\n        continue-on-error: true\n"),
                "sets continue-on-error"),
        }
        for name, (workflow, expected) in weakened.items():
            with self.subTest(weakened=name):
                self.assertNotEqual(workflow, self.workflow)
                problems = later_step_problems(workflow)
                self.assertTrue(any(expected in problem for problem in problems), problems)


if __name__ == "__main__":
    unittest.main()
