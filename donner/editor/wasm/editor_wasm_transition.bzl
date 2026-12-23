"""Build transition for the Geode editor WebAssembly package."""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("//build_defs:wasm_execution.bzl", "WASM_EXECUTION_OPTIONS", "wasm_execution_options")
load("//build_defs:wasm_profiles.bzl", "WASM_OPTION_INPUTS", "WASM_OPTION_OUTPUTS", "wasm_profile_options")

_BROWSER_MANAGED_SUSPENSION = "//donner/editor/wasm:browser_managed_suspension"

def _editor_wasm_geode_transition_impl(settings, attr):
    options = wasm_profile_options(settings, "editor-wasm", attr.browser_backend)
    options[_BROWSER_MANAGED_SUSPENSION] = (
        attr.browser_managed_suspension or settings[_BROWSER_MANAGED_SUSPENSION]
    )
    options.update(wasm_execution_options(settings))
    return options

_editor_wasm_geode_transition = transition(
    implementation = _editor_wasm_geode_transition_impl,
    inputs = WASM_OPTION_INPUTS + WASM_EXECUTION_OPTIONS + [_BROWSER_MANAGED_SUSPENSION],
    outputs = WASM_OPTION_OUTPUTS + WASM_EXECUTION_OPTIONS + [_BROWSER_MANAGED_SUSPENSION],
)

def _editor_wasm_geode_transitioned_target_impl(ctx):
    dep = ctx.attr.dep
    if type(dep) == "list":
        if len(dep) != 1:
            fail("Geode editor WASM transition produced {} targets, expected 1".format(len(dep)))
        dep = dep[0]

    return [DefaultInfo(files = dep[DefaultInfo].files)]

_GEODE_REQUIRES_THREADING_COMPAT = select({
    "//donner/base:threading_disabled": ["//donner/base:geode_requires_threading"],
    "//conditions:default": [],
})

_editor_wasm_geode_transitioned_target = rule(
    implementation = _editor_wasm_geode_transitioned_target_impl,
    attrs = {
        # Whether the package selects the browser backend for headless work; see
        # //donner/svg/renderer/geode:browser_backend.
        "browser_backend": attr.bool(default = False),
        # Select the optional package for a specific browser test in the unified graph.
        "browser_managed_suspension": attr.bool(default = False),
        "dep": attr.label(
            cfg = _editor_wasm_geode_transition,
            mandatory = True,
        ),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
)

def editor_wasm_geode_transitioned_target(name, **kwargs):
    kwargs["target_compatible_with"] = (
        kwargs.get("target_compatible_with", []) + _GEODE_REQUIRES_THREADING_COMPAT
    )
    _editor_wasm_geode_transitioned_target(name = name, **kwargs)

_WASM_PLATFORM_OPTIONS = {
    "//command_line_option:compiler": "emscripten",
    "//command_line_option:cpu": "wasm",
    "//command_line_option:custom_malloc": "@emsdk//emscripten_toolchain:malloc",
    "//command_line_option:dynamic_mode": "off",
    "//command_line_option:platforms": ["@emsdk//:platform_wasm"],
}

def _editor_wasm_package_transition_impl(settings, _attr):
    options = wasm_profile_options(settings, "editor-wasm")
    options.update(_WASM_PLATFORM_OPTIONS)
    options.update(wasm_execution_options(settings))
    return options

# The package's profile on the Emscripten platform, which `wasm_cc_binary` otherwise selects only
# for the linked module. Raw because compile sharing applies to native platforms only;
# build_defs/check_variant_transitions.py lists it as reviewed.
_editor_wasm_package_transition = transition(
    implementation = _editor_wasm_package_transition_impl,
    inputs = WASM_OPTION_INPUTS + WASM_EXECUTION_OPTIONS,
    outputs = WASM_OPTION_OUTPUTS + WASM_EXECUTION_OPTIONS + _WASM_PLATFORM_OPTIONS.keys(),
)

_editor_wasm_package_files = rule(
    implementation = _editor_wasm_geode_transitioned_target_impl,
    attrs = {
        "dep": attr.label(cfg = _editor_wasm_package_transition, mandatory = True),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
    doc = ("Provides a dependency's files built with the editor package's profile on the " +
           "Emscripten platform, for targets that exist only there."),
)

def editor_wasm_package_files(name, **kwargs):
    kwargs["target_compatible_with"] = (
        kwargs.get("target_compatible_with", []) + _GEODE_REQUIRES_THREADING_COMPAT
    )
    _editor_wasm_package_files(name = name, **kwargs)

def _select_editor_suspension(settings, attr):
    options = wasm_execution_options(settings)
    options[_BROWSER_MANAGED_SUSPENSION] = attr.browser_managed_suspension
    return options

_editor_suspension_transition = transition(
    implementation = _select_editor_suspension,
    inputs = WASM_EXECUTION_OPTIONS,
    outputs = WASM_EXECUTION_OPTIONS + [_BROWSER_MANAGED_SUSPENSION],
)

_editor_suspension_wasm = rule(
    implementation = _editor_wasm_geode_transitioned_target_impl,
    attrs = {
        "browser_managed_suspension": attr.bool(mandatory = True),
        "dep": attr.label(cfg = _editor_suspension_transition, mandatory = True),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
)

def editor_suspension_wasm(name, **kwargs):
    kwargs["target_compatible_with"] = (
        kwargs.get("target_compatible_with", []) + _GEODE_REQUIRES_THREADING_COMPAT
    )
    _editor_suspension_wasm(name = name, **kwargs)

def _editor_wasm_geode_only_guard_impl(ctx):
    editor_wasm_enabled = ctx.attr._editor_wasm_enabled[BuildSettingInfo].value
    renderer_backend = ctx.attr._renderer_backend[BuildSettingInfo].value
    if editor_wasm_enabled and renderer_backend != "geode":
        fail(
            "Donner editor Wasm is Geode-only; renderer_backend must be 'geode', got '{}'".format(
                renderer_backend,
            ),
        )

    output = ctx.actions.declare_file(ctx.label.name + ".txt")
    ctx.actions.write(output, "renderer_backend={}\n".format(renderer_backend))
    return [DefaultInfo(files = depset([output]))]

editor_wasm_geode_only_guard = rule(
    implementation = _editor_wasm_geode_only_guard_impl,
    attrs = {
        "_editor_wasm_enabled": attr.label(default = "//donner/editor/wasm:enable_wasm"),
        "_renderer_backend": attr.label(default = "//donner/svg/renderer:renderer_backend"),
    },
)

def _editor_wasm_config_probe_impl(ctx):
    output = ctx.actions.declare_file(ctx.label.name + ".txt")
    values = [
        "compilation_mode={}".format(ctx.var["COMPILATION_MODE"]),
        "copt_pthread={}".format("-pthread" in ctx.fragments.cpp.copts),
        "copt_oz={}".format("-Oz" in ctx.fragments.cpp.copts),
        "cxxopt_constexpr={}".format("-fconstexpr-steps=10000000" in ctx.fragments.cpp.cxxopts),
        "disable_perf_opt_transition={}".format(
            ctx.attr._disable_perf_opt_transition[BuildSettingInfo].value,
        ),
        "editor_wasm_enabled={}".format(ctx.attr._editor_wasm_enabled[BuildSettingInfo].value),
        "geode_enabled={}".format(ctx.attr._geode_enabled[BuildSettingInfo].value),
        "browser_backend={}".format(ctx.attr._browser_backend[BuildSettingInfo].value),
        "linkopt_pthread={}".format("-pthread" in ctx.fragments.cpp.linkopts),
        "linkopt_oz={}".format("-Oz" in ctx.fragments.cpp.linkopts),
        "renderer_backend={}".format(ctx.attr._renderer_backend[BuildSettingInfo].value),
        "renderer_wasm_enabled={}".format(
            ctx.attr._renderer_wasm_enabled[BuildSettingInfo].value,
        ),
        "text={}".format(ctx.attr._text[BuildSettingInfo].value),
        "text_full={}".format(ctx.attr._text_full[BuildSettingInfo].value),
    ]
    ctx.actions.write(output, "\n".join(values) + "\n")
    return [DefaultInfo(files = depset([output]))]

editor_wasm_config_probe = rule(
    implementation = _editor_wasm_config_probe_impl,
    attrs = {
        "_disable_perf_opt_transition": attr.label(
            default = "//build_defs:disable_perf_opt_transition",
        ),
        "_editor_wasm_enabled": attr.label(default = "//donner/editor/wasm:enable_wasm"),
        "_geode_enabled": attr.label(default = "//donner/svg/renderer/geode:enable_geode"),
        "_browser_backend": attr.label(default = "//donner/svg/renderer/geode:browser_backend"),
        "_renderer_backend": attr.label(default = "//donner/svg/renderer:renderer_backend"),
        "_renderer_wasm_enabled": attr.label(
            default = "//donner/svg/renderer/wasm:enable_wasm",
        ),
        "_text": attr.label(default = "//donner/svg/renderer:text"),
        "_text_full": attr.label(default = "//donner/svg/renderer:text_full"),
    },
    fragments = ["cpp"],
)

def _setting_values(linkopts, name):
    """Every value the link line supplies for one `-s<NAME>=` Emscripten setting.

    Matched by setting name rather than by exact string so a re-tuned value can
    never silently slip past the probe, and so a duplicated setting (two
    `-sINITIAL_MEMORY` flags whose winner is a last-one-wins accident) shows up
    as two entries instead of one.
    """
    prefix = "-s{}=".format(name)
    return [opt[len(prefix):] for opt in linkopts if opt.startswith(prefix)]

def _single_setting(linkopts, name):
    values = _setting_values(linkopts, name)
    if len(values) != 1:
        return "<{} values>".format(len(values))
    return values[0]

def _editor_wasm_runtime_options_probe_impl(ctx):
    output = ctx.actions.declare_file(ctx.label.name + ".txt")
    values = ctx.attr.linkopts
    initial_memory = _single_setting(values, "INITIAL_MEMORY")
    memory_growth = _single_setting(values, "ALLOW_MEMORY_GROWTH")
    maximum_memory_flags = len(_setting_values(values, "MAXIMUM_MEMORY"))
    lines = [
        "asyncify={}".format("-sASYNCIFY" in values),
        "closure={}".format("--closure=1" in values),
        "closure_simple={}".format(
            "--closure-args=--compilation_level=SIMPLE_OPTIMIZATIONS" in values,
        ),
        "exports_ccall={}".format("-sEXPORTED_RUNTIME_METHODS=ccall" in values),
        # the single-canvas architecture single-canvas whole-app contract.
        "proxy_to_pthread={}".format("-sPROXY_TO_PTHREAD" in values),
        "offscreencanvases_to_pthread={}".format(
            _single_setting(values, "OFFSCREENCANVASES_TO_PTHREAD"),
        ),
        "offscreencanvas_support={}".format(_single_setting(values, "OFFSCREENCANVAS_SUPPORT")),
        # Fixed linear memory: growth off, a single initial size, and no redundant maximum.
        "memory_growth={}".format(memory_growth),
        "initial_memory={}".format(initial_memory),
        "maximum_memory_flags={}".format(maximum_memory_flags),
        "memory_is_fixed={}".format(
            memory_growth == "0" and
            len(_setting_values(values, "INITIAL_MEMORY")) == 1 and
            maximum_memory_flags == 0,
        ),
        # One slot for the app pthread, one for RenderWorker's raster thread.
        "pthread_pool_size={}".format(_single_setting(values, "PTHREAD_POOL_SIZE")),
    ]
    ctx.actions.write(output, "\n".join(lines) + "\n")
    return [DefaultInfo(files = depset([output]))]

editor_wasm_runtime_options_probe = rule(
    implementation = _editor_wasm_runtime_options_probe_impl,
    attrs = {
        "linkopts": attr.string_list(mandatory = True),
    },
)
