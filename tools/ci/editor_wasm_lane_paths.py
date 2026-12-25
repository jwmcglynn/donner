#!/usr/bin/env python3
"""Decide whether a pull request changes something that only the hosted Editor WASM job runs.

Trusted pull requests run every test of that job in the mixed-platform CI graph instead, under
other target names, on other machines and with other Bazel flags. The job itself therefore runs
only when a pull request changes a file listed here: what the job's steps run, its Bazel
configuration, the definitions of its own targets, or code that behaves differently on a
GitHub-hosted runner.

Usage: tools/ci/editor_wasm_lane_paths.py BASE UNIFIED

Compares BASE with the checked out revision and prints the Editor WASM workflow's selection as a
step output. UNIFIED is `true` when the mixed graph runs the job's tests for this pull request.

  mode=full        A listed file changed: run the complete job.
  mode=unaffected  No listed file changed and UNIFIED is `true`: skip the job.
  (nothing)        No listed file changed and UNIFIED is `false`: the target planner decides.

Any error exits nonzero without a selection, and the workflow then runs the complete job.
"""

import argparse
import subprocess
import sys

# A trailing slash lists a directory.
PATHS = (
    # The job, the actions it uses and the scripts its steps run. The scripts are held to the
    # workflow by tools/ci_runtime_workflow_tests.py. The pull request trust action and the target
    # planner are absent: a pull request always gets the base revision's copy of those.
    ".github/workflows/editor_wasm.yml",
    ".github/actions/buildbuddy-cache/",
    ".github/actions/cache-bazel-actions/",
    ".github/actions/upload-artifact-with-retry/",
    "donner/editor/wasm/catalog_package_integrity_test.py",
    "tools/ci/editor_wasm_evidence.py",
    "tools/ci/editor_wasm_lane.sh",
    "tools/ci/editor_wasm_lane_paths.py",
    "tools/ci/editor_wasm_stage.py",
    "tools/ci/free_hosted_macos_disk.sh",
    "tools/ci/hosted_editor_selection.py",
    "tools/ci/lane.sh",
    "tools/ci/macos_remote_shadow.py",
    "tools/ci/verify_unified_tests.py",
    "tools/ci_check_runner_disk.sh",
    "tools/ci_disk_cache.py",
    "tools/ci_macos_xcode.txt",
    "tools/ci_select_macos_xcode.sh",
    "tools/native_delivery.py",
    "tools/release_cli.py",
    # The job builds with the default macOS configuration and proves the generated module lockfile,
    # which also records the module extensions.
    ".bazelrc",
    ".bazelversion",
    "MODULE.bazel",
    "config/extensions.bzl",
    "third_party/bazel/",
    "third_party/scheduler_peers/peers.bzl",
    "tools/svg_suite/dependencies.bzl",
    # Every BUILD and .bzl file that the packages of the job's targets load; the test derives them.
    # They define the hosted_* targets and the served package. Staging compares that package with
    # its own file list and with a build that takes its options from .bazelrc instead of a transition.
    "build_defs/BUILD.bazel",
    "build_defs/ci_darwin.bzl",
    "build_defs/ci_linux_gpu.bzl",
    "build_defs/ci_metal.bzl",
    "build_defs/ci_xcode.bzl",
    "build_defs/dep_audit.bzl",
    "build_defs/environment_options.bzl",
    "build_defs/packaged_resources.bzl",
    "build_defs/performance.bzl",
    "build_defs/rules.bzl",
    "build_defs/sanitizer_variants.bzl",
    "build_defs/threading_symbol_check.bzl",
    "build_defs/threading_variants.bzl",
    "build_defs/variant_neutral.bzl",
    "build_defs/variant_settings.bzl",
    "build_defs/wasm_execution.bzl",
    "build_defs/wasm_profiles.bzl",
    "donner/editor/wasm/BUILD.bazel",
    "donner/editor/wasm/editor_wasm_transition.bzl",
    "donner/editor/wasm/tests/BUILD.bazel",
    "donner/editor/wasm/tests/editor_browser_test.bzl",
    "donner/editor/wasm/web_package.bzl",
    "donner/gpu/shader/BUILD.bazel",
    "donner/gpu/shader/shader_families.bzl",
    "donner/svg/renderer/BUILD.bazel",
    "donner/svg/renderer/wasm/BUILD.bazel",
    "donner/svg/renderer/wasm/geode_browser_test_transition.bzl",
    "donner/svg/renderer/wasm/plain_wasm_transition.bzl",
    "tools/ci/BUILD.bazel",
    "tools/ci/remote_macos_xcode.bzl",
    "tools/ci/shipped_product.bzl",
    "tools/ci/wasm_execution_tests.bzl",
    "tools/ci/worker_toolchain_tests.bzl",
    "tools/format/BUILD.bazel",
    "tools/format/clang_format_check.bzl",
    "tools/http/BUILD.bazel",
    "tools/http/serve_http.bzl",
    "tools/rust_boundary/BUILD.bazel",
    "tools/rust_boundary/dependency_audit.bzl",
    # What names the other files of the served package.
    "build_defs/packaged_resources.py",
    "donner/editor/wasm/package_web_files.py",
    "third_party/google_fonts/",
    # The launch probe records an unclosed browser only on a GitHub-hosted runner.
    "donner/editor/wasm/tests/browser-launch-probe.js",
    "donner/editor/wasm/tests/browser-stall-diagnostics.mjs",
)


def listed(path):
    return any(path.startswith(entry) if entry.endswith("/") else path == entry for entry in PATHS)


def changed_paths(base):
    """Every path that differs from `base`; a moved file counts under both names."""
    output = subprocess.run(["git", "diff", "--name-only", "--no-renames", "-z", base, "HEAD", "--"],
                            check=True, stdout=subprocess.PIPE).stdout
    return [path.decode("utf-8", "surrogateescape") for path in output.split(b"\0") if path]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("base")
    parser.add_argument("unified", choices=("true", "false"))
    args = parser.parse_args()
    if not args.base:
        parser.error("BASE must name a revision")
    changed = changed_paths(args.base)
    if not changed:
        parser.error("no changed files; the comparison cannot be right")
    only_hosted = [path for path in changed if listed(path)]
    # %r keeps a file name from starting a line, which the runner could read as a command.
    print("Changed files that only the hosted build runs: %r" % only_hosted, file=sys.stderr)
    if only_hosted:
        print("mode=full")
    elif args.unified == "true":
        print("mode=unaffected")


if __name__ == "__main__":
    main()
