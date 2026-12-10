"""Regression tests for the transitioned executable launcher in build_defs/rules.bzl."""

import ast
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest


def _runfile(path):
    return Path(os.environ["TEST_SRCDIR"]) / os.environ["TEST_WORKSPACE"] / path


def _extract_launcher_template():
    rules_path = _runfile("build_defs/rules.bzl")
    tree = ast.parse(rules_path.read_text(encoding="utf-8"), filename=str(rules_path))
    func = next(
        node
        for node in tree.body
        if isinstance(node, ast.FunctionDef)
        and node.name == "_donner_transitioned_executable_impl"
    )
    for node in ast.walk(func):
        if isinstance(node, ast.Assign) and len(node.targets) == 1:
            target = node.targets[0]
            if isinstance(target, ast.Name) and target.id == "launcher":
                call = node.value
                if (
                    isinstance(call, ast.Call)
                    and isinstance(call.func, ast.Attribute)
                    and call.func.attr == "format"
                    and isinstance(call.func.value, ast.Constant)
                    and isinstance(call.func.value.value, str)
                ):
                    return call.func.value.value
    raise AssertionError("Unable to extract launcher template from build_defs/rules.bzl")


def _write_executable(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def _render_launcher(template, root, logical_impl="_donner_transitioned/pkg/target"):
    launcher_path = root / "launcher.sh"
    rendered = template.format(
        logical_impl=logical_impl,
        logical_symbolizer="",
        fixed_args="",
    )
    _write_executable(launcher_path, rendered)
    return launcher_path


class TransitionedLauncherTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.template = _extract_launcher_template()

    def test_runfiles_dir_matches_versioned_shared_objects(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher = _render_launcher(self.template, root)
            runfiles = root / "runfiles"
            impl = runfiles / "_donner_transitioned/pkg/target"
            _write_executable(
                impl,
                "#!/usr/bin/env bash\n"
                "echo LD=$LD_LIBRARY_PATH\n"
                "echo DYLD=$DYLD_LIBRARY_PATH\n",
            )
            solib_dir = runfiles / "_main/_solib_k8"
            solib_dir.mkdir(parents=True, exist_ok=True)
            (solib_dir / "libfoo.so.1.2").write_text("", encoding="utf-8")

            env = {
                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                "RUNFILES_DIR": str(runfiles),
            }
            result = subprocess.run(
                [str(launcher)], env=env, capture_output=True, text=True, check=False
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f"LD={solib_dir}", result.stdout)
            if sys.platform != "darwin":
                self.assertIn(f"DYLD={solib_dir}", result.stdout)
            self.assertNotIn("exit-127 diagnostics", result.stderr)

    def test_manifest_matches_versioned_shared_objects(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher = _render_launcher(self.template, root)
            impl = root / "impl.sh"
            _write_executable(
                impl,
                "#!/usr/bin/env bash\n"
                "echo LD=$LD_LIBRARY_PATH\n"
                "echo DYLD=$DYLD_LIBRARY_PATH\n",
            )
            solib_dir = root / "physical_solib"
            solib_dir.mkdir(parents=True, exist_ok=True)
            lib_file = solib_dir / "libbar.so.2"
            lib_file.write_text("", encoding="utf-8")

            manifest = root / "MANIFEST"
            manifest.write_text(
                f"_donner_transitioned/pkg/target {impl}\n"
                f"_main/_solib_k8/libbar.so.2 {lib_file}\n",
                encoding="utf-8",
            )
            env = {
                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                "RUNFILES_MANIFEST_FILE": str(manifest),
            }
            result = subprocess.run(
                [str(launcher)], env=env, capture_output=True, text=True, check=False
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f"LD={solib_dir}", result.stdout)
            if sys.platform != "darwin":
                self.assertIn(f"DYLD={solib_dir}", result.stdout)

    def test_exit_127_emits_loader_and_runfiles_diagnostics(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher = _render_launcher(self.template, root)
            runfiles = root / "runfiles"
            impl = runfiles / "_donner_transitioned/pkg/target"
            _write_executable(impl, "#!/usr/bin/env bash\nexit 127\n")

            solib_dir = runfiles / "_main/_solib_k8"
            solib_dir.mkdir(parents=True, exist_ok=True)
            (solib_dir / "libok.so.1").write_text("", encoding="utf-8")
            broken_link = solib_dir / "libbroken.so.1"
            os.symlink("/nonexistent/libbroken.so.1", broken_link)

            undeclared = root / "undeclared"
            env = {
                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                "RUNFILES_DIR": str(runfiles),
                "TEST_UNDECLARED_OUTPUTS_DIR": str(undeclared),
            }
            result = subprocess.run(
                [str(launcher)], env=env, capture_output=True, text=True, check=False
            )
            self.assertEqual(result.returncode, 127)
            diag_file = undeclared / "exit-127-diagnostics.txt"
            self.assertTrue(diag_file.is_file(), "expected exit-127-diagnostics.txt")
            file_text = diag_file.read_text(encoding="utf-8")

            for output in (result.stderr, file_text):
                self.assertIn("donner_transitioned_executable exit-127 diagnostics", output)
                self.assertIn(f"impl={impl}", output)
                self.assertIn(f"LD_LIBRARY_PATH={solib_dir}", output)
                self.assertIn(f"DYLD_LIBRARY_PATH={solib_dir}", output)
                self.assertIn(f"BROKEN_SYMLINK {broken_link} -> /nonexistent/libbroken.so.1", output)
                self.assertIn("--- loader inspection ---", output)

    def test_non_127_exit_code_is_preserved_without_diagnostics(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher = _render_launcher(self.template, root)
            runfiles = root / "runfiles"
            impl = runfiles / "_donner_transitioned/pkg/target"
            _write_executable(impl, "#!/usr/bin/env bash\nexit 42\n")

            undeclared = root / "undeclared"
            env = {
                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                "RUNFILES_DIR": str(runfiles),
                "TEST_UNDECLARED_OUTPUTS_DIR": str(undeclared),
            }
            result = subprocess.run(
                [str(launcher)], env=env, capture_output=True, text=True, check=False
            )
            self.assertEqual(result.returncode, 42)
            self.assertNotIn("exit-127 diagnostics", result.stderr)
            self.assertFalse((undeclared / "exit-127-diagnostics.txt").exists())


if __name__ == "__main__":
    unittest.main()
