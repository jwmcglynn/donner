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


def _launcher_constant(name):
    tree = ast.parse(_runfile("build_defs/rules.bzl").read_text(encoding="utf-8"))
    return next(ast.literal_eval(node.value) for node in tree.body
                if isinstance(node, ast.Assign) and node.targets[0].id == name)


def _write_executable(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def _render_launcher(template, root, logical_impl="_donner_transitioned/pkg/target",
                     find_driver_cache="", through_driver_cache=""):
    launcher_path = root / "launcher.sh"
    rendered = template.format(
        logical_impl=logical_impl,
        logical_symbolizer="",
        find_driver_cache=find_driver_cache,
        through_driver_cache=through_driver_cache,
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

    def test_launcher_preserves_process_identity_and_exit_code(self):
        # Supervisors must be able to signal the program by the original launcher PID.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher = _render_launcher(self.template, root)
            runfiles = root / "runfiles"
            impl = runfiles / "_donner_transitioned/pkg/target"
            _write_executable(impl, '#!/usr/bin/env bash\necho "$$"\nexit "$1"\n')
            env = {
                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                "RUNFILES_DIR": str(runfiles),
            }
            for status in (0, 42, 127):
                with self.subTest(status=status), subprocess.Popen(
                    [str(launcher), str(status)], env=env, stdout=subprocess.PIPE, text=True
                ) as process:
                    stdout, _ = process.communicate()
                    self.assertEqual(process.returncode, status)
                    self.assertEqual(stdout.strip(), str(process.pid))

    def test_runs_the_program_through_the_driver_cache_script(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            launcher = _render_launcher(
                self.template, root, find_driver_cache=_launcher_constant("_FIND_DRIVER_CACHE"),
                through_driver_cache=_launcher_constant("_THROUGH_DRIVER_CACHE"))
            runfiles = root / "runfiles"
            impl = runfiles / "_donner_transitioned/pkg/target"
            _write_executable(impl, '#!/usr/bin/env bash\necho "${CACHED:-no} $*"\n')
            script = runfiles / "_donner_private_driver_cache.sh"
            _write_executable(script, '#!/usr/bin/env bash\nCACHED=yes exec "$@"\n')
            manifest = root / "MANIFEST"
            manifest.write_text(f"_donner_transitioned/pkg/target {impl}\n"
                                f"_donner_private_driver_cache.sh {script}\n", encoding="utf-8")

            def run(name, value):
                env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), name: str(value)}
                result = subprocess.run([str(launcher), "a b", "c"], env=env,
                                        capture_output=True, text=True, check=False)
                self.assertEqual(0, result.returncode, result.stderr)
                return result.stdout

            self.assertEqual("yes a b c\n", run("RUNFILES_DIR", runfiles))
            self.assertEqual("yes a b c\n", run("RUNFILES_MANIFEST_FILE", manifest))
            script.unlink()
            self.assertEqual("no a b c\n", run("RUNFILES_DIR", runfiles))


if __name__ == "__main__":
    unittest.main()
