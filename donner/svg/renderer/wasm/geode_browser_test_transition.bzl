"""Select the renderer configuration on each private browser or standalone test package."""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("//build_defs:wasm_execution.bzl", "WASM_EXECUTION_OPTIONS", "wasm_execution_options")
load("//build_defs:wasm_profiles.bzl", "WASM_OPTION_INPUTS", "WASM_OPTION_OUTPUTS", "wasm_profile_options")

def _geode_browser_test_transition_impl(settings, _attr):
    return wasm_execution_options(settings) | {
        "//donner/svg/renderer/wasm:enable_wasm": True,
        "//donner/svg/renderer:renderer_backend": "geode",
        "//donner/svg/renderer:text": True,
        "//donner/svg/renderer:text_full": False,
        "//donner/svg/renderer/geode:enable_geode": True,
        "//donner/svg/renderer/geode:browser_backend": True,
        "//command_line_option:compilation_mode": "opt",
    }

_geode_browser_test_transition = transition(
    implementation = _geode_browser_test_transition_impl,
    inputs = WASM_EXECUTION_OPTIONS,
    outputs = WASM_EXECUTION_OPTIONS + [
        "//donner/svg/renderer/wasm:enable_wasm",
        "//donner/svg/renderer:renderer_backend",
        "//donner/svg/renderer:text",
        "//donner/svg/renderer:text_full",
        "//donner/svg/renderer/geode:enable_geode",
        "//donner/svg/renderer/geode:browser_backend",
        "//command_line_option:compilation_mode",
    ],
)

def _test_package_impl(ctx):
    package = ctx.attr.package
    if type(package) == "list":
        if len(package) != 1:
            fail("Test package transition produced {} packages, expected 1".format(len(package)))
        package = package[0]
    return [DefaultInfo(files = package[DefaultInfo].files)]

_GEODE_REQUIRES_THREADING_COMPAT = select({
    "//donner/base:threading_disabled": ["//donner/base:geode_requires_threading"],
    "//conditions:default": [],
})

_geode_browser_test_package = rule(
    implementation = _test_package_impl,
    attrs = {
        "package": attr.label(cfg = _geode_browser_test_transition, mandatory = True),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
)

def geode_browser_test_package(name, **kwargs):
    kwargs["target_compatible_with"] = (
        kwargs.get("target_compatible_with", []) + _GEODE_REQUIRES_THREADING_COMPAT
    )
    _geode_browser_test_package(name = name, **kwargs)

def _enable_text_impl(_settings, _attr):
    return {"//donner/svg/renderer:text": True}

_enable_text = transition(
    implementation = _enable_text_impl,
    inputs = [],
    outputs = ["//donner/svg/renderer:text"],
)

# The pixel test consumes the shipped renderer while the resource test consumes
# this page. Both modules can be built in one size-optimized action graph.
text_enabled_test_package = rule(
    implementation = _test_package_impl,
    attrs = {
        "package": attr.label(cfg = _enable_text, mandatory = True),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
)

def _geode_browser_config_probe_impl(ctx):
    output = ctx.actions.declare_file(ctx.label.name + ".json")
    ctx.actions.write(output, json.encode({
        "renderer_backend": ctx.attr._renderer[BuildSettingInfo].value,
        "text": ctx.attr._text[BuildSettingInfo].value,
        "text_full": ctx.attr._full[BuildSettingInfo].value,
        "geode_enabled": ctx.attr._geode[BuildSettingInfo].value,
        "browser_backend": ctx.attr._browser[BuildSettingInfo].value,
        "renderer_wasm_enabled": ctx.attr._wasm[BuildSettingInfo].value,
        "compilation_mode": ctx.var["COMPILATION_MODE"],
    }))
    return [DefaultInfo(files = depset([output]))]

geode_browser_config_probe = rule(
    implementation = _geode_browser_config_probe_impl,
    attrs = {
        "_renderer": attr.label(default = "//donner/svg/renderer:renderer_backend"),
        "_text": attr.label(default = "//donner/svg/renderer:text"),
        "_full": attr.label(default = "//donner/svg/renderer:text_full"),
        "_geode": attr.label(default = "//donner/svg/renderer/geode:enable_geode"),
        "_browser": attr.label(default = "//donner/svg/renderer/geode:browser_backend"),
        "_wasm": attr.label(default = "//donner/svg/renderer/wasm:enable_wasm"),
    },
)

_WASM_PLATFORM_OPTIONS = {
    "//command_line_option:compiler": "emscripten",
    "//command_line_option:cpu": "wasm",
    "//command_line_option:custom_malloc": "@emsdk//emscripten_toolchain:malloc",
    "//command_line_option:dynamic_mode": "off",
    "//command_line_option:platforms": ["@emsdk//:platform_wasm"],
}

def _wasm_platform_transition_impl(settings, _attr):
    options = dict(_WASM_PLATFORM_OPTIONS)
    options["//command_line_option:features"] = list(settings["//command_line_option:features"])
    options["//command_line_option:linkopt"] = list(settings["//command_line_option:linkopt"])
    return options

_wasm_platform_transition = transition(
    implementation = _wasm_platform_transition_impl,
    inputs = [
        "//command_line_option:features",
        "//command_line_option:linkopt",
    ],
    outputs = _WASM_PLATFORM_OPTIONS.keys() + [
        "//command_line_option:features",
        "//command_line_option:linkopt",
    ],
)

def _single_output_group_file(target, group):
    files = getattr(target[OutputGroupInfo], group).to_list()
    if len(files) != 1:
        fail("Expected 1 '{}' output from {}, got {}".format(group, target.label, len(files)))
    return files[0]

def _geode_wasm_notice_files_impl(ctx):
    dep = ctx.attr.dep[0] if type(ctx.attr.dep) == "list" else ctx.attr.dep
    notice = ctx.actions.declare_file(ctx.label.name + "/NOTICE.txt")
    manifest = ctx.actions.declare_file(ctx.label.name + "/NOTICE.json")
    ctx.actions.symlink(output = notice, target_file = _single_output_group_file(dep, "notice"))
    ctx.actions.symlink(output = manifest, target_file = _single_output_group_file(dep, "manifest"))
    return [
        DefaultInfo(files = depset([notice])),
        OutputGroupInfo(
            manifest = depset([manifest]),
            notice = depset([notice]),
        ),
    ]

_geode_wasm_notice_files = rule(
    implementation = _geode_wasm_notice_files_impl,
    attrs = {
        "dep": attr.label(cfg = _wasm_platform_transition, mandatory = True),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
    doc = "Builds the standalone Geode Wasm NOTICE on the Emscripten platform.",
)

def geode_wasm_notice_files(name, **kwargs):
    kwargs["target_compatible_with"] = (
        kwargs.get("target_compatible_with", []) + _GEODE_REQUIRES_THREADING_COMPAT
    )
    _geode_wasm_notice_files(name = name, **kwargs)

def _renderer_wasm_package_transition_impl(settings, attr):
    options = wasm_profile_options(settings, attr.profile)
    options["//donner/svg/renderer:text"] = attr.text
    options["//donner/svg/renderer:text_full"] = False
    return options

# Selects each standalone renderer Wasm package configuration for notice and closure tests.
# Raw because compile sharing applies to native platforms only;
# build_defs/check_variant_transitions.py lists it as reviewed.
_renderer_wasm_package_transition = transition(
    implementation = _renderer_wasm_package_transition_impl,
    inputs = WASM_OPTION_INPUTS,
    outputs = WASM_OPTION_OUTPUTS,
)

def _renderer_wasm_package_notice_impl(ctx):
    notice_target = ctx.attr.notice[0] if type(ctx.attr.notice) == "list" else ctx.attr.notice
    labels_target = (
        ctx.attr.package_labels[0]
        if type(ctx.attr.package_labels) == "list"
        else ctx.attr.package_labels
    )
    labels_files = labels_target[DefaultInfo].files.to_list()
    if len(labels_files) != 1:
        fail("Expected 1 package labels file, got {}".format(len(labels_files)))

    notice = ctx.actions.declare_file(ctx.label.name + ".txt")
    manifest = ctx.actions.declare_file(ctx.label.name + ".json")
    labels = ctx.actions.declare_file(ctx.label.name + ".labels")
    ctx.actions.symlink(
        output = notice,
        target_file = _single_output_group_file(notice_target, "notice"),
    )
    ctx.actions.symlink(
        output = manifest,
        target_file = _single_output_group_file(notice_target, "manifest"),
    )
    ctx.actions.symlink(output = labels, target_file = labels_files[0])
    return [DefaultInfo(files = depset([notice, manifest, labels]))]

_renderer_wasm_package_notice = rule(
    implementation = _renderer_wasm_package_notice_impl,
    attrs = {
        "notice": attr.label(cfg = _renderer_wasm_package_transition, mandatory = True),
        "package_labels": attr.label(cfg = _renderer_wasm_package_transition, mandatory = True),
        "profile": attr.string(mandatory = True, values = ["wasm-size", "wasm-geode"]),
        "text": attr.bool(default = False),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
    doc = "Exposes a standalone renderer Wasm package's NOTICE, manifest, and configured closure.",
)

def renderer_wasm_package_notice(name, profile, **kwargs):
    if profile == "wasm-geode":
        kwargs["target_compatible_with"] = (
            kwargs.get("target_compatible_with", []) + _GEODE_REQUIRES_THREADING_COMPAT
        )
    _renderer_wasm_package_notice(name = name, profile = profile, **kwargs)
