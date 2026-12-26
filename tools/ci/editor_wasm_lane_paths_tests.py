"""Tests for tools/ci/editor_wasm_lane_paths.py on real Git repositories."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

from python.runfiles import runfiles

import editor_wasm_lane_paths
from tools import test_timing

UNRELATED = ("donner/svg/SVGDocument.cc", "donner/svg/BUILD.bazel",
             "tools/ci/lanes.py", "tools/ci/editor_wasm_lane.sh.md", "docs/index.md")


# Inputs of the hosted job that no other test derives: the workflow, this decision, its Xcode pin
# and Bazel configuration, what names the served package's files, and the code that behaves
# differently on its runner.
PINNED = (".github/workflows/editor_wasm.yml", "tools/ci/editor_wasm_lane_paths.py",
          "tools/ci_macos_xcode.txt", ".bazelrc", ".bazelversion", "MODULE.bazel",
          "build_defs/packaged_resources.py",
          "donner/editor/wasm/package_web_files.py", "third_party/google_fonts/catalog_generate.py",
          "donner/editor/wasm/tests/browser-launch-probe.js",
          "donner/editor/wasm/tests/browser-stall-diagnostics.mjs")
HOSTED_RULES = ("hosted_editor_wasm_package", "hosted_editor_wasm_graph", "editor_wasm_audits",
                "editor_wasm_package")
LOCAL_LABEL = re.compile(r"^//([^:]*):(.+)$", re.MULTILINE)


def _repository_text(path):
    return Path(runfiles.Create().Rlocation("donner/" + path)).read_text(encoding="utf-8")


def _unlisted(paths):
    return sorted(path for path in paths if not editor_wasm_lane_paths.listed(path))


class ListedInputsTests(unittest.TestCase):
    def test_every_build_file_of_the_hosted_targets_is_listed(self):
        loaded = {"/".join(filter(None, label)) for label in LOCAL_LABEL.findall(
            _repository_text("tools/ci/hosted_editor_wasm_build_files"))}
        self.assertIn("build_defs/wasm_profiles.bzl", loaded)
        self.assertEqual([], _unlisted(loaded))
        # The query covers the package of every target the job names.
        build = _repository_text("tools/ci/BUILD.bazel")
        rules = [re.search(r'(?ms)^\w+\(\n    name = "%s",\n.*?^\)$' % name, build).group(0)
                 for name in HOSTED_RULES]
        rules.append(re.search(r'(?ms)^\[\n[^\]]*?name = "hosted_wasm_budgets".*?^\]$',
                               build).group(0))
        packages = {package for rule in rules for package in re.findall(r'"//([^:"]+):', rule)}
        self.assertIn("donner/svg/renderer/wasm", packages)
        self.assertEqual(set(), {package + "/BUILD.bazel" for package in packages} - loaded)

    def test_every_module_extension_of_the_repository_is_listed(self):
        module = _repository_text("MODULE.bazel")
        extensions = {"/".join(label) for label in re.findall(
            r'use_(?:extension|repo_rule)\(\s*"//([^:"]*):([^"]+)"', module)}
        self.assertIn("third_party/scheduler_peers/peers.bzl", extensions)
        self.assertEqual([], _unlisted(extensions))

    def test_the_other_inputs_of_the_hosted_job_are_listed(self):
        self.assertEqual([], _unlisted(PINNED))


class EditorWasmLanePathsTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.root),
                    "GIT_CONFIG_NOSYSTEM": "1"}
        self._git("init", "--quiet")
        self._write("README.md")
        self.base = self._commit()

    def _git(self, *args):
        return subprocess.run(
            ["git", "-c", "user.name=T", "-c", "user.email=t@example.com", "-c",
             "commit.gpgsign=false", *args], cwd=self.root, env=self.env, check=True, text=True,
            stdout=subprocess.PIPE, timeout=test_timing.STALL_GUARD_SECONDS).stdout.strip()

    def _write(self, path, text="a\n"):
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text)

    def _commit(self):
        self._git("add", "--all")
        self._git("commit", "--quiet", "--allow-empty", "--message", "change")
        return self._git("rev-parse", "HEAD")

    def _select(self, *args):
        return subprocess.run(
            [sys.executable, editor_wasm_lane_paths.__file__, *args], cwd=self.root, env=self.env,
            check=False, text=True, capture_output=True, timeout=test_timing.STALL_GUARD_SECONDS)

    def _assert_selects(self, expected, base, unified):
        result = self._select(base, unified)
        self.assertEqual((0, expected), (result.returncode, result.stdout), result.stderr)

    def test_each_listed_path_runs_the_complete_job_on_every_pull_request(self):
        for entry in editor_wasm_lane_paths.PATHS:
            base = self._git("rev-parse", "HEAD")
            self._write(entry + "action.yml" if entry.endswith("/") else entry)
            self._write("donner/svg/SVGDocument.cc", entry)
            self._commit()
            for unified in ("true", "false"):
                with self.subTest(entry=entry, unified=unified):
                    self._assert_selects("mode=full\n", base, unified)

    def test_an_unrelated_change_leaves_the_job_to_the_mixed_graph_or_the_planner(self):
        for path in UNRELATED:
            base = self._git("rev-parse", "HEAD")
            self._write(path)
            self._commit()
            with self.subTest(path=path):
                self._assert_selects("mode=unaffected\n", base, "true")
                self._assert_selects("", base, "false")

    def test_a_removed_or_renamed_listed_file_runs_the_job(self):
        script = "tools/ci/editor_wasm_lane.sh"
        self._write(script, "a line that rename detection matches\n" * 20)
        base = self._commit()
        self._git("mv", script, "tools/ci/renamed.sh")
        moved = self._commit()
        self._assert_selects("mode=full\n", base, "true")
        self._git("rm", "--quiet", "tools/ci/renamed.sh")
        self._commit()
        self._assert_selects("mode=full\n", base, "true")
        self._assert_selects("mode=unaffected\n", moved, "true")

    def test_a_merge_is_compared_with_its_first_parent(self):
        self._git("checkout", "--quiet", "-b", "change")
        self._write("donner/svg/SVGDocument.cc")
        self._commit()
        self._git("checkout", "--quiet", "-b", "target", self.base)
        self._write(".bazelrc")
        target = self._commit()
        self._git("merge", "--quiet", "--no-ff", "--message", "merge", "change")
        self._assert_selects("mode=unaffected\n", target, "true")

    def test_a_file_name_cannot_write_a_line_of_the_log(self):
        self._write(".github/actions/buildbuddy-cache/x\n::error::y")
        self._commit()
        result = self._select(self.base, "true")
        self.assertEqual("mode=full\n", result.stdout)
        self.assertEqual(1, len(result.stderr.splitlines()), result.stderr)

    def test_an_undecidable_comparison_fails_without_a_selection(self):
        self._write("donner/svg/SVGDocument.cc")
        head = self._commit()
        for args in ((), (self.base,), ("", "true"), ("0" * 40, "true"), ("--cached", "true"),
                     (self.base, ""), (self.base, "True"), (head, "true")):
            with self.subTest(args=args):
                result = self._select(*args)
                self.assertNotEqual(0, result.returncode)
                self.assertEqual("", result.stdout)


if __name__ == "__main__":
    unittest.main()
