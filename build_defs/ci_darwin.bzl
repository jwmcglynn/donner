"""Expose existing build and test roots in the Darwin target configuration."""

# Tag of a rule that has no Darwin counterpart. tools/ci/darwin_selection.py reads the same tag
# when it maps the Linux selection to Darwin labels, and the two must agree.
LINUX_ONLY_TAG = "ci-linux-only"

# Tag of a sharded test whose Darwin variant runs in one process. Each shard repeats the suite's
# device setup, and the Darwin GPU executors are too few to run the shards side by side.
DARWIN_UNSHARDED_TAG = "ci-darwin-unsharded"

# Fixed suites that need another profile or fresh execution in the mixed graph.
_SPECIAL = {
    "donner/base": {
        "qualification": ["base_tests"],
    },
    "donner/editor/tests": {
        "geode": [
            "render_worker_tests_geode",
            "editor_window_tests_geode",
            "gl_rnr_replay_tests_geode",
            "layer_thumbnail_golden_tests_geode",
            "rnr_replay_tests_geode",
        ],
    },
    "donner/editor/wasm/tests": {
        "diagnostics": ["chromium_context_lifecycle_diagnostic"],
        "fresh": ["mac_browser_archive_tests"],
        "remote_performance": [
            "browser_responsiveness_perf_test_firefox",
            "browser_responsiveness_perf_test_firefox_dpr1",
        ],
    },
    "donner/gpu/metal/tests": {
        "qualification": [
            "metal_buffer_bounds_tests",
            "metal_color_matrix_tests",
            "metal_queue_writes_tests",
        ],
    },
    "donner/svg/compositor": {
        "geode": ["compositor_geode_splash_tests"],
    },
}


def _test_options(source):
    options = {key: source[key] for key in ["args", "data", "size", "timeout", "flaky"] if key in source}
    if source.get("shard_count", -1) >= 0 and DARWIN_UNSHARDED_TAG not in source.get("tags", []):
        options["shard_count"] = source["shard_count"]
    return options

def _runs_in_native_lane(tags):
    if any([tag in tags for tag in ["manual", "perf", "ci-remote-gpu", "fuzz_soak"]]):
        return False
    if "requires_desktop_session" in tags:
        return "requires_metal_toolchain" not in tags
    if "launches-browser" in tags:
        return True
    return not any([tag in tags for tag in ["requires_shader_validation", "requires_metal_toolchain"]])

def _variant(ci, name, source, profile, run, gpu, prefix, extra_tags, excluded_tags = []):
    tags = [tag for tag in source.get("tags", []) if tag not in excluded_tags]
    attrs = {
        "name": prefix + name,
        "dep": ":" + name,
        "darwin": True,
        "darwin_profile": profile,
        "target_platform": "//tools/ci:remote_macos_aarch64_gpu" if gpu else "//tools/ci:remote_macos_aarch64",
        "target_compatible_with": source.get("target_compatible_with", []),
        "tags": tags + ["manual", "ci-darwin-test" if run else "ci-darwin-build"] + extra_tags,
        "testonly": True,
        "visibility": ["//tools/ci:__pkg__"],
    }
    if run:
        ci.test(
            exec_compatible_with = ["@platforms//os:macos"],
            exec_properties = source.get("exec_properties", {}),
            **(attrs | _test_options(source))
        )
    else:
        ci.build(**attrs)

def declare_darwin_test_variant(ci, name, source):
    """Emit the Darwin variant of a test that the package finalizer itself declared.

    `native.existing_rules()` in the finalizer does not list rules the finalizer declares, so
    `declare_darwin_variants` cannot see them.

    Args:
      ci: The CI rule struct passed to `declare_darwin_variants`.
      name: The test's name.
      source: The attributes the test was declared with, as `native.existing_rule` returns them.
    """
    tags = list(source.get("tags", []))
    run = "shard_count" in source and _runs_in_native_lane(tags)
    _variant(ci, name, source, "ordinary", run, "resources:local_gpu:1" in tags, "ci_darwin_", [])

def declare_darwin_variants(ci):
    """Emit the package's native variants after all its original rules have been declared."""
    special = _SPECIAL.get(native.package_name(), {})
    for name, source in native.existing_rules().items():
        tags = list(source.get("tags", []))
        if name in special.get("geode", []):
            _variant(ci, name, source, "geode", True, True, "ci_darwin_geode_", [])
        if name in special.get("qualification", []):
            _variant(ci, name, source, "ordinary", True, True, "ci_darwin_qualify_", ["external", "no-cache"])
        if name in special.get("diagnostics", []):
            _variant(ci, name, source, "ordinary", True, True, "ci_darwin_diagnostic_", ["external", "no-cache"])
        if name in special.get("remote_performance", []):
            # The hosted target stays exclusive; remote TestRunner gives each manual wrapper an isolated GPU worker.
            # Drop "perf" so tag-filtered hosted perf runs do not schedule non-exclusive remote wrappers.
            _variant(ci, name, source, "desktop", True, True, "ci_darwin_perf_", ["external", "no-cache"], ["exclusive", "perf"])
        if "manual" in tags or source["kind"] in ["test_suite", "package_group", "toolchain_type"]:
            continue
        if LINUX_ONLY_TAG in tags:
            # Linux-only test variants (sanitizer_variants.bzl) have no Darwin counterpart;
            # tools/ci/darwin_selection.py skips the same tag.
            continue
        if any([tag in tags for tag in ["perf", "local-gpu-isolated", "fuzz_soak"]]):
            # A build-only root preserves compilation without starting a filtered Linux test.
            native.filegroup(
                name = "ci_linux_build_" + name,
                srcs = [":" + name],
                target_compatible_with = source.get("target_compatible_with", []),
                tags = ["manual", "ci-linux-build-only"],
                testonly = True,
            )
        run = "shard_count" in source and _runs_in_native_lane(tags)
        # Size checks and browser journeys load the same linked editor modules, which one
        # configuration keeps to a single link.
        editor_package = native.package_name() == "donner/editor/wasm" and "editor-wasm-check" in tags
        gpu = "resources:local_gpu:1" in tags or "launches-browser" in tags or editor_package
        profile = "desktop" if "requires_desktop_session" in tags or editor_package else "ordinary"
        # Filtered tests still compile under bazel test --nobuild_tests_only.
        _variant(ci, name, source, profile, run, gpu, "ci_darwin_", ["external", "no-cache"] if name in special.get("fresh", []) else [])
