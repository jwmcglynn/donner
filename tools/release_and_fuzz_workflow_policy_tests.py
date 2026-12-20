"""Regression tests for release, BCR, fuzz workflow, .bazelrc, and license catalog hardening."""

from pathlib import Path
import re
import unittest

from python.runfiles import runfiles


def _read(path):
    resolved = runfiles.Create().Rlocation("donner/" + path)
    return Path(resolved).read_text(encoding="utf-8")


def _license_versions(build_text):
    """Maps license rule name -> package_version from third_party/licenses/BUILD.bazel."""
    versions = {}
    for block in re.findall(r"license\((.*?)\n\)", build_text, re.DOTALL):
        name_match = re.search(r'name\s*=\s*"([^"]+)"', block)
        version_match = re.search(r'package_version\s*=\s*"([^"]+)"', block)
        if name_match and version_match:
            versions[name_match.group(1)] = version_match.group(1)
    return versions


class ReleaseAndFuzzWorkflowPolicyTest(unittest.TestCase):
    def test_publish_bcr_keeps_publish_token_out_of_git_argv(self):
        workflow = _read(".github/workflows/publish_bcr.yml")
        self.assertNotIn("x-access-token:${PUBLISH_TOKEN}@", workflow)
        self.assertNotIn("x-access-token:$PUBLISH_TOKEN@", workflow)
        self.assertIn('GIT_CONFIG_GLOBAL="$AUTH_CFG"', workflow)
        self.assertIn('extraheader = Authorization: Basic %s', workflow)
        self.assertIn('trap \'rm -f "$AUTH_CFG"\' EXIT', workflow)
        self.assertIn('FORK_URL="https://github.com/jwmcglynn/bazel-central-registry.git"',
                      workflow)

    def test_release_pins_source_ref_and_hosted_runners_on_all_attestations(self):
        workflow = _read(".github/workflows/release.yml")
        invocations = re.findall(r"gh attestation verify\b.*?> /dev/null", workflow, re.DOTALL)
        self.assertEqual(len(invocations), 2)
        for invocation in invocations:
            with self.subTest(invocation=invocation):
                self.assertIn("--source-ref refs/heads/main", invocation)
                self.assertIn("--deny-self-hosted-runners", invocation)
                self.assertIn('--source-digest "$GITHUB_SHA"', invocation)
                self.assertIn("--signer-workflow jwmcglynn/donner/.github/workflows/", invocation)

    def test_bcr_preflight_uploads_source_archive_before_third_party_actions(self):
        workflow = _read(".github/workflows/bcr_preflight.yml")
        prepare_job = workflow.split("\n  prepare:\n", 1)[1].split("\n  consumer:\n", 1)[0]
        archive_pos = prepare_job.index("name: Prepare committed source archive")
        upload_pos = prepare_job.index("name: Preserve candidate source bytes")
        setup_node_pos = prepare_job.index("uses: actions/setup-node@")
        publish_bcr_pos = prepare_job.index("uses: bazel-contrib/publish-to-bcr@")
        admission_pos = prepare_job.index("name: Validate registry admission against the candidate bytes")
        self.assertLess(archive_pos, upload_pos)
        self.assertLess(upload_pos, setup_node_pos)
        self.assertLess(upload_pos, publish_bcr_pos)
        self.assertLess(upload_pos, admission_pos)

    def test_asan_fuzzer_halts_on_ubsan_error(self):
        bazelrc = _read(".bazelrc")
        matches = re.findall(r"(?m)^build:asan-fuzzer\s+--test_env=UBSAN_OPTIONS=(\S+)$", bazelrc)
        self.assertEqual(len(matches), 1, "expected one UBSAN_OPTIONS line for build:asan-fuzzer")
        options = matches[0].split(":")
        self.assertIn("print_stacktrace=1", options)
        self.assertIn("halt_on_error=1", options)

    def test_fuzz_workflow_defers_phase_failures_and_fails_at_job_end(self):
        workflow = _read(".github/workflows/fuzz.yml")
        self.assertIn('FUZZ_DEFER_FAILURES: "1"', workflow)
        linux_job = workflow.split("\n  linux:\n", 1)[1].split("\n  macos:\n", 1)[0]
        macos_job = workflow.split("\n  macos:\n", 1)[1]
        for job_name, job_text in (("linux", linux_job), ("macos", macos_job)):
            with self.subTest(job=job_name):
                check_pos = job_text.index("name: Check fuzz phase results")
                retain_pos = job_text.index("name: Retain failed test evidence")
                last_phase_pos = job_text.rindex("tools/ci/fuzz_lane.py")
                self.assertLess(last_phase_pos, check_pos)
                self.assertLess(check_pos, retain_pos)
                self.assertIn("$RUNNER_TEMP/fuzz-phase-failures.txt", job_text)
                self.assertIn("testlogs: ${{ runner.temp }}/fuzz-phase-artifacts",
                              job_text[retain_pos:])

    def test_module_bazel_has_no_dangling_frozen_repo(self):
        module_bazel = _read("MODULE.bazel")
        self.assertNotIn("third_party/frozen", module_bazel)
        self.assertNotRegex(module_bazel, r'name\s*=\s*"frozen"')

    def test_third_party_license_versions_match_pinned_deps(self):
        versions = _license_versions(_read("third_party/licenses/BUILD.bazel"))
        module_bazel = _read("MODULE.bazel")
        non_bcr = _read("third_party/bazel/non_bcr_deps.bzl")
        dav1d = _read("third_party/bazel/dav1d.bzl")

        for dep_name in ("sheenbidi", "vulkan_headers"):
            dep_match = re.search(
                r'bazel_dep\(\s*name\s*=\s*"%s",\s*version\s*=\s*"([^"]+)"' % dep_name,
                module_bazel,
            )
            self.assertIsNotNone(dep_match, dep_name)
            self.assertEqual(versions[dep_name], dep_match.group(1), dep_name)

        freetype_match = re.search(
            r'bazel_dep\(\s*name\s*=\s*"freetype",\s*version\s*=\s*"([^"]+)"', module_bazel)
        self.assertIsNotNone(freetype_match)
        self.assertEqual(versions["freetype"], freetype_match.group(1).split(".bcr.", 1)[0])

        glfw_match = re.search(
            r'archive_override\([^)]*module_name\s*=\s*"glfw"[^)]*strip_prefix\s*=\s*"glfw-([^"]+)"',
            module_bazel,
            re.DOTALL,
        )
        self.assertIsNotNone(glfw_match)
        self.assertEqual(versions["glfw"], glfw_match.group(1))

        for git_dep in ("imgui",):
            commit_match = re.search(
                r'git_override\([^)]*module_name\s*=\s*"%s"[^)]*commit\s*=\s*"([0-9a-f]+)"'
                % git_dep,
                module_bazel,
                re.DOTALL,
            )
            self.assertIsNotNone(commit_match, git_dep)
            self.assertTrue(commit_match.group(1).startswith(versions[git_dep]),
                            "%s: license %s does not match MODULE.bazel commit %s"
                            % (git_dep, versions[git_dep], commit_match.group(1)))

        woff2_match = re.search(r'strip_prefix\s*=\s*"woff2-([^"]+)"', non_bcr)
        self.assertIsNotNone(woff2_match)
        self.assertEqual(versions["woff2"], woff2_match.group(1))

        # The checked-in Emscripten runtime license texts are copies from this release.
        emsdk_match = re.search(
            r'bazel_dep\(\s*name\s*=\s*"emsdk",\s*version\s*=\s*"([^"]+)"', module_bazel)
        self.assertIsNotNone(emsdk_match)
        emscripten_match = re.search(
            r'(?m)^_EMSCRIPTEN_VERSION = "([^"]+)"$', _read("third_party/licenses/BUILD.bazel"))
        self.assertIsNotNone(emscripten_match)
        self.assertEqual(emscripten_match.group(1), emsdk_match.group(1).split(".bcr.", 1)[0])

        tracy_match = re.search(r'strip_prefix\s*=\s*"tracy-([^"]+)"', non_bcr)
        self.assertIsNotNone(tracy_match)
        self.assertEqual(versions["tracy"], "v" + tracy_match.group(1))

        hb_match = re.search(r'strip_prefix\s*=\s*"harfbuzz-([^"]+)"', non_bcr)
        self.assertIsNotNone(hb_match)
        self.assertEqual(versions["harfbuzz-language-data"], hb_match.group(1))

        dav1d_match = re.search(r'strip_prefix\s*=\s*"dav1d-([^"]+)"', dav1d)
        self.assertIsNotNone(dav1d_match)
        self.assertEqual(versions["dav1d"], dav1d_match.group(1))

        entt_comment = re.search(r"pinned at upstream\s*#\s*tag v([0-9.]+)", module_bazel)
        self.assertIsNotNone(entt_comment)
        self.assertEqual(versions["entt"], entt_comment.group(1))


if __name__ == "__main__":
    unittest.main()
