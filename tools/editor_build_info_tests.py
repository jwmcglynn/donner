"""Release metadata must follow explicit commit inputs without reading the developer checkout."""

from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

from python.runfiles import runfiles


class EditorBuildInfoTest(unittest.TestCase):
    def setUp(self):
        self.tools = {}
        for name in ("bash", "git", "sed", "head", "dirname", "basename"):
            executable = shutil.which(name)
            self.assertIsNotNone(executable, "configured test tool is missing: " + name)
            self.tools[name] = executable
        directories = dict.fromkeys(str(Path(tool).parent) for tool in self.tools.values())
        self.environment = {"PATH": os.pathsep.join(directories)}

    def test_empty_action_environment_supports_default_developer_identity(self):
        resolver = runfiles.Create()
        script = resolver.Rlocation("_main/donner/editor/write_build_info.sh")
        self.assertIsNotNone(script)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = root / "MODULE.bazel"
            module.write_text('module(\n    name = "donner-svg",\n    version = "0.8.0",\n)\n')
            subprocess.run([self.tools["git"], "init", "-q", str(root)],
                           env=self.environment, check=True)
            subprocess.run([self.tools["git"], "add", "."], cwd=root,
                           env=self.environment, check=True)
            subprocess.run([self.tools["git"], "-c", "user.name=Test", "-c",
                            "user.email=test@example.invalid", "commit", "-qm", "fixture"],
                           cwd=root, env=self.environment, check=True)
            commit = subprocess.check_output([self.tools["git"], "rev-parse", "HEAD"],
                                             cwd=root, env=self.environment, text=True).strip()
            output = root / "identity.txt"
            subprocess.run([self.tools["bash"], script, str(module), str(output), ""],
                           env=self.environment, check=True)
            self.assertEqual(output.read_text(), "0.8.0\n" + commit + "\n")

    def test_same_module_and_script_emit_distinct_explicit_commit_identities(self):
        resolver = runfiles.Create()
        script = resolver.Rlocation("_main/donner/editor/write_build_info.sh")
        self.assertIsNotNone(script)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = root / "MODULE.bazel"
            module.write_text('module(\n    name = "donner-svg",\n    version = "0.8.0",\n)\n')
            output = root / "identity.txt"
            for commit in ("a" * 40, "b" * 40):
                subprocess.run([self.tools["bash"], script, str(module), str(output), commit],
                               env=self.environment, check=True)
                self.assertEqual(output.read_text(), "0.8.0\n" + commit + "\n")
            for commit in ("unknown", "c" * 39, "G" * 40):
                result = subprocess.run([self.tools["bash"], script, str(module), str(output), commit],
                                        env=self.environment, capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(output.read_text(), "0.8.0\n" + "b" * 40 + "\n")


    def test_ci_test_lane_identity_is_a_valid_explicit_commit(self):
        # Non-release CI lanes build with this fixed commit (`ci-test-lane` in .bazelrc), so the
        # identity action keeps one key across commits instead of reading the checkout.
        resolver = runfiles.Create()
        script = resolver.Rlocation("_main/donner/editor/write_build_info.sh")
        bazelrc = Path(resolver.Rlocation("_main/.bazelrc")).read_text()
        lines = [line for line in bazelrc.splitlines() if line.startswith("common:ci-test-lane ")]
        self.assertEqual(len(lines), 1, lines)
        flag = lines[0].split(None, 1)[1]
        prefix = "--//build_defs:release_source_commit="
        self.assertTrue(flag.startswith(prefix), flag)
        commit = flag[len(prefix):]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = root / "MODULE.bazel"
            module.write_text('module(\n    name = "donner-svg",\n    version = "0.8.0",\n)\n')
            output = root / "identity.txt"
            subprocess.run([self.tools["bash"], script, str(module), str(output), commit],
                           env=self.environment, check=True)
            self.assertEqual(output.read_text(), "0.8.0\n" + "0" * 40 + "\n")

    def test_workspace_status_tracks_head_across_commits_and_outside_git(self):
        resolver = runfiles.Create()
        status_script = resolver.Rlocation("_main/tools/workspace_status.sh")
        self.assertIsNotNone(status_script)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            outside = subprocess.check_output(
                [self.tools["bash"], status_script], cwd=root, env=self.environment, text=True)
            self.assertEqual(outside, "STABLE_GIT_COMMIT unknown\n")
            subprocess.run([self.tools["git"], "init", "-q", str(root)],
                           env=self.environment, check=True)
            (root / "file.txt").write_text("first\n")
            subprocess.run([self.tools["git"], "add", "."], cwd=root,
                           env=self.environment, check=True)
            subprocess.run([self.tools["git"], "-c", "user.name=Test", "-c",
                            "user.email=test@example.invalid", "commit", "-qm", "c1"],
                           cwd=root, env=self.environment, check=True)
            commit_one = subprocess.check_output([self.tools["git"], "rev-parse", "HEAD"],
                                                 cwd=root, env=self.environment, text=True).strip()
            status_one = subprocess.check_output(
                [self.tools["bash"], status_script], cwd=root, env=self.environment, text=True)
            self.assertEqual(status_one, "STABLE_GIT_COMMIT " + commit_one + "\n")
            (root / "file.txt").write_text("second\n")
            subprocess.run([self.tools["git"], "add", "."], cwd=root,
                           env=self.environment, check=True)
            subprocess.run([self.tools["git"], "-c", "user.name=Test", "-c",
                            "user.email=test@example.invalid", "commit", "-qm", "c2"],
                           cwd=root, env=self.environment, check=True)
            commit_two = subprocess.check_output([self.tools["git"], "rev-parse", "HEAD"],
                                                 cwd=root, env=self.environment, text=True).strip()
            self.assertNotEqual(commit_one, commit_two)
            status_two = subprocess.check_output(
                [self.tools["bash"], status_script], cwd=root, env=self.environment, text=True)
            self.assertEqual(status_two, "STABLE_GIT_COMMIT " + commit_two + "\n")

    def test_developer_fallback_reads_stable_git_commit_and_ignores_host_metadata(self):
        resolver = runfiles.Create()
        script = resolver.Rlocation("_main/donner/editor/write_build_info.sh")
        self.assertIsNotNone(script)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = root / "MODULE.bazel"
            module.write_text('module(\n    name = "donner-svg",\n    version = "0.8.0",\n)\n')
            status_file = root / "stable-status.txt"
            output = root / "identity.txt"
            for commit in ("1" * 40, "2" * 40):
                status_file.write_text(
                    "BUILD_HOST private-host\nBUILD_USER private-user\n"
                    f"STABLE_GIT_COMMIT {commit}\n"
                )
                subprocess.run([self.tools["bash"], script, str(module), str(output), "",
                                str(status_file)],
                               env=self.environment, check=True)
                self.assertEqual(output.read_text(), "0.8.0\n" + commit + "\n")
            status_file.write_text("BUILD_HOST private-host\nSTABLE_GIT_COMMIT unknown\n")
            subprocess.run([self.tools["bash"], script, str(module), str(output), "",
                            str(status_file)],
                           env=self.environment, check=True)
            self.assertEqual(output.read_text(), "0.8.0\nunknown\n")

    def test_developer_fallback_tracks_stable_status_and_disables_remote_cache(self):
        resolver = runfiles.Create()
        rule_path = resolver.Rlocation("_main/build_defs/editor_build_info.bzl")
        self.assertIsNotNone(rule_path)
        rule_text = Path(rule_path).read_text()
        self.assertIn("ctx.info_file", rule_text)
        self.assertIn('execution_requirements = {} if commit else {"local": "1", "no-cache": "1"}',
                      rule_text)
        bazelrc = Path(resolver.Rlocation("_main/.bazelrc")).read_text()
        self.assertIn("build --workspace_status_command=tools/workspace_status.sh", bazelrc)

if __name__ == "__main__":
    unittest.main()
