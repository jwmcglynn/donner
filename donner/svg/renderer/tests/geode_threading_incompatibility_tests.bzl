"""Tests enforcing that Geode targets require threading while software targets stay compatible."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@rules_python//python:defs.bzl", "py_test")

_THREADING_SETTING = str(Label("//donner/base:threading"))
_RENDERER_BACKEND_SETTING = str(Label("//donner/svg/renderer:renderer_backend"))
_ENABLE_GEODE_SETTING = str(Label("//donner/svg/renderer/geode:enable_geode"))
_ENABLE_RENDERER_WASM_SETTING = str(Label("//donner/svg/renderer/wasm:enable_wasm"))

_GEODE_TARGETS_REQUIRING_THREADING = [
    "//donner/svg/renderer:renderer_geode",
    "//donner/svg/renderer:geode_surface_renderer",
    "//donner/svg/renderer/geode:geode_device",
    "//donner/editor:editor_binary",
    "//donner/editor/wasm:_editor_wasm_binary",
    "//donner/editor/wasm:wasm",
    "//donner/editor/wasm:_wasm_web_package_dual",
    "//donner/editor/wasm:wasm_web_package_jspi",
    "//donner/editor/wasm:wasm_web_package_asyncify",
    "//donner/editor/wasm:_editor_wasm_geode_transition_test_data",
    "//donner/gpu/browser/link_probe:browser_bridge_link_probe",
    "//donner/gpu/browser/link_probe:browser_bridge_pthreads_link_probe",
    "//donner/svg/renderer/wasm:donner_wasm_geode_bin",
    "//donner/svg/renderer/wasm:donner_wasm_geode",
    "//donner/svg/renderer/wasm:geode_browser_test_package",
    "//donner/svg/renderer/wasm:_geode_browser_test_package_for_playwright",
]

def _compatible_target_test_impl(ctx):
    env = analysistest.begin(ctx)
    asserts.true(env, DefaultInfo in analysistest.target_under_test(env))
    return analysistest.end(env)

_software_threading_disabled_test = analysistest.make(
    _compatible_target_test_impl,
    config_settings = {
        _THREADING_SETTING: False,
        _RENDERER_BACKEND_SETTING: "tiny_skia",
    },
)

_wasm_tiny_skia_threading_disabled_test = analysistest.make(
    _compatible_target_test_impl,
    config_settings = {
        _THREADING_SETTING: False,
        _RENDERER_BACKEND_SETTING: "tiny_skia",
        _ENABLE_RENDERER_WASM_SETTING: True,
    },
)

_geode_threading_enabled_test = analysistest.make(
    _compatible_target_test_impl,
    config_settings = {
        _THREADING_SETTING: True,
        _RENDERER_BACKEND_SETTING: "geode",
        _ENABLE_GEODE_SETTING: True,
    },
)

def geode_threading_incompatibility_tests(name = "geode_threading_incompatibility_tests"):
    """Register positive-control analysis tests and target-compatibility query checks."""
    query_expression = " + ".join(_GEODE_TARGETS_REQUIRING_THREADING)
    native.genquery(
        name = "_geode_threading_target_definitions",
        testonly = True,
        expression = query_expression,
        opts = ["--output=build"],
        scope = _GEODE_TARGETS_REQUIRING_THREADING,
        visibility = ["//visibility:private"],
    )

    # Strip machine-specific checkout prefixes so test inputs stay portable and cacheable.
    native.genrule(
        name = "_geode_threading_target_definitions_sanitized",
        testonly = True,
        srcs = [":_geode_threading_target_definitions"],
        outs = ["geode_threading_target_definitions.build"],
        cmd = "sed 's|^# .*/\\(donner/[^:]*\\)/BUILD\\.bazel:[0-9]*:[0-9]*$$|# //\\1|' $< > $@",
        visibility = ["//visibility:private"],
    )

    py_test(
        name = "geode_threading_target_compatibility_test",
        size = "small",
        srcs = ["geode_threading_incompatibility_test.py"],
        args = [
            "$(rlocationpath :_geode_threading_target_definitions_sanitized)",
        ] + _GEODE_TARGETS_REQUIRING_THREADING,
        data = [":_geode_threading_target_definitions_sanitized"],
        main = "geode_threading_incompatibility_test.py",
        deps = ["@rules_python//python/runfiles"],
    )

    _software_threading_disabled_test(
        name = "tiny_skia_compatible_without_threading_test",
        target_under_test = "//donner/svg/renderer:renderer_tiny_skia",
    )

    _software_threading_disabled_test(
        name = "donner_cli_compatible_without_threading_test",
        target_under_test = "//donner/svg/tool:donner-cli",
    )

    _wasm_tiny_skia_threading_disabled_test(
        name = "wasm_tiny_skia_compatible_without_threading_test",
        target_under_test = "//donner/svg/renderer/wasm:donner_wasm",
    )

    _geode_threading_enabled_test(
        name = "geode_compatible_with_threading_test",
        target_under_test = "//donner/svg/renderer:renderer_geode",
    )

    _geode_threading_enabled_test(
        name = "geode_device_compatible_with_threading_test",
        target_under_test = "//donner/svg/renderer/geode:geode_device",
    )

    _geode_threading_enabled_test(
        name = "editor_binary_compatible_with_threading_test",
        target_under_test = "//donner/editor:editor_binary",
    )

    native.test_suite(
        name = name,
        tests = [
            ":geode_threading_target_compatibility_test",
            ":tiny_skia_compatible_without_threading_test",
            ":donner_cli_compatible_without_threading_test",
            ":wasm_tiny_skia_compatible_without_threading_test",
            ":geode_compatible_with_threading_test",
            ":geode_device_compatible_with_threading_test",
            ":editor_binary_compatible_with_threading_test",
        ],
    )
