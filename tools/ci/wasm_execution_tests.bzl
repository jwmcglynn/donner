"""Where the build actions below a Darwin CI target run: WebAssembly on Linux, the rest on macOS."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts", "unittest")
load("//build_defs:ci_darwin.bzl", "LINUX_ONLY_TAG")
load("//build_defs:rules.bzl", "ci_platform_data")
load("//build_defs:wasm_execution.bzl", "WASM_EXECUTION_OPTIONS", "wasm_execution_options")
load(
    "//donner/editor/wasm:editor_wasm_transition.bzl",
    "editor_suspension_wasm",
    "editor_wasm_geode_transitioned_target",
    "editor_wasm_package_files",
)
load("//donner/svg/renderer/wasm:geode_browser_test_transition.bzl", "geode_browser_test_package")

_PLATFORMS = "//command_line_option:extra_execution_platforms"
_HOST_PLATFORM = "//command_line_option:host_platform"
_ACTION_ENV = "//command_line_option:action_env"
_HOST_ACTION_ENV = "//command_line_option:host_action_env"

_LINUX = str(Label("//tools/ci:linux_ci"))
_DARWIN = str(Label("//tools/ci:remote_macos_aarch64"))

# Darwin CI tests that build WebAssembly, one for each package or module they reach. Add the test of
# a new module, or of a new transition that enters one; nothing else would notice it on macOS.
_DARWIN_WASM_TARGETS = [
    "//donner/base/tasks/wasm:ci_darwin_parker_futex_probe_test",
    "//donner/editor/wasm:ci_darwin_catalog_package_integrity_test",
    "//donner/editor/wasm:ci_darwin_editor_scheduler_failed_start_probe_test",
    "//donner/editor/wasm:ci_darwin_editor_scheduler_probe_test",
    "//donner/editor/wasm:ci_darwin_graph_wasm_geode_package_size_tests",
    "//donner/editor/wasm:ci_darwin_owner_abort_site_probe_test",
    "//donner/editor/wasm/tests:ci_darwin_chromium_editor_jspi_startup_test",
    "//donner/editor/wasm/tests:ci_darwin_chromium_editor_smoke_test",
    "//donner/editor/wasm/tests:ci_darwin_standalone_geode_browser_renderer_test",
]

_DARWIN_TEST_PLATFORMS = [
    Label("//tools/ci:remote_macos_aarch64"),
    Label("//tools/ci:remote_macos_aarch64_gpu"),
]

_ExecutionOsInfo = provider(doc = "The OS of an execution platform.", fields = {"os": "Its name."})

def _execution_os_impl(ctx):
    return [_ExecutionOsInfo(os = ctx.attr.os)]

_execution_os = rule(
    implementation = _execution_os_impl,
    attrs = {"os": attr.string(mandatory = True)},
)

# The transitions under test forward files only, so the probe's result is its file name.
def _execution_probe_impl(ctx):
    output = ctx.actions.declare_file("{}/runs_on_{}".format(
        ctx.label.name,
        ctx.attr.execution_os[_ExecutionOsInfo].os,
    ))
    ctx.actions.write(output, "")
    return [DefaultInfo(files = depset([output]))]

_execution_probe = rule(
    implementation = _execution_probe_impl,
    attrs = {"execution_os": attr.label(cfg = "exec", mandatory = True)},
)

def _runs_on_impl(ctx):
    env = analysistest.begin(ctx)
    files = analysistest.target_under_test(env)[DefaultInfo].files.to_list()
    asserts.equals(env, ["runs_on_" + ctx.attr.os], [file.basename for file in files])
    return analysistest.end(env)

# The execution platforms of the mixed-platform CI lane, in the order of its .bazelrc config.
_mixed_lane_test = analysistest.make(
    _runs_on_impl,
    attrs = {"os": attr.string(mandatory = True)},
    config_settings = {
        _PLATFORMS: [_LINUX, _DARWIN],
        "//command_line_option:xcode_version": "",
    },
)

# A build with only macOS execution platforms, as `--config=remote-macos` configures it.
_macos_only_test = analysistest.make(
    _runs_on_impl,
    attrs = {"os": attr.string(mandatory = True)},
    config_settings = {
        _PLATFORMS: [_DARWIN],
        _HOST_PLATFORM: _DARWIN,
    },
)

def _options_test_impl(ctx):
    env = unittest.begin(ctx)

    def settings(platforms, host, action_env):
        return {
            _PLATFORMS: platforms,
            _HOST_PLATFORM: host,
            _ACTION_ENV: action_env,
            _HOST_ACTION_ENV: action_env,
        }

    darwin_env = ["DEVELOPER_DIR=/xcode", "DONNER_CI_XCODE_IDENTITY=1", "KEEP=1", "PATH=/mac"]
    asserts.equals(env, sorted(WASM_EXECUTION_OPTIONS), sorted(settings([], "", []).keys()))

    # Below the Darwin CI transition, whichever way the platforms are spelled.
    moved = settings([_LINUX, _DARWIN], _LINUX, ["KEEP=1"])
    for platforms in [[_DARWIN, _LINUX], [_DARWIN, "//tools/ci:linux_ci"]]:
        asserts.equals(env, moved, wasm_execution_options(settings(platforms, _DARWIN, darwin_env)))
    asserts.equals(env, moved, wasm_execution_options(moved))

    # Linux CI targets, macOS-only remote builds, and local builds on any host.
    for platforms, host in [
        ([_LINUX, _DARWIN], "@platforms//host"),
        ([_DARWIN], _DARWIN),
        ([], "@platforms//host"),
        (["//:other"], "@platforms//host"),
    ]:
        unchanged = settings(platforms, host, darwin_env)
        asserts.equals(env, unchanged, wasm_execution_options(unchanged))
    return unittest.end(env)

_options_test = unittest.make(_options_test_impl)

_EmscriptenHostsInfo = provider(
    doc = "The Emscripten archives and links of a target and its dependencies, and where the target runs.",
    fields = {
        "actions": "Depset of (Emscripten tool directory, target label) pairs, from archives and links.",
        "test_platform": "Label of the platform a CI test wrapper runs on, or None.",
    },
)

def _emscripten_hosts_impl(target, ctx):
    # The toolchain names its tools for one execution platform, for example in
    # `external/emsdk++emscripten_deps+emscripten_bin_linux_arm64`. Bazel shows Starlark that
    # variable on archive and link actions but not on compiles. A C++ target uses one toolchain for
    # all three, so its archive or link stands for its compiles.
    direct = [
        (action.env["EM_BIN_PATH"], str(target.label))
        for action in target.actions
        if "EM_BIN_PATH" in action.env
    ]
    transitive = []
    for attribute in dir(ctx.rule.attr):
        value = getattr(ctx.rule.attr, attribute)
        for dep in value if type(value) == "list" else [value]:
            if type(dep) == "Target" and _EmscriptenHostsInfo in dep:
                transitive.append(dep[_EmscriptenHostsInfo].actions)

    # The mixed lane sets --use_target_platform_for_tests, so a CI test wrapper runs on the
    # platform it names.
    test_platform = getattr(ctx.rule.attr, "target_platform", None)
    return [_EmscriptenHostsInfo(
        actions = depset(direct, transitive = transitive),
        test_platform = test_platform.label if test_platform else None,
    )]

_emscripten_hosts = aspect(implementation = _emscripten_hosts_impl, attr_aspects = ["*"])

def _darwin_emscripten_host_test_impl(ctx):
    problems = []
    for target in ctx.attr.targets:
        if target[_EmscriptenHostsInfo].test_platform not in _DARWIN_TEST_PLATFORMS:
            problems.append("{} does not run on macOS".format(target.label))
        actions = target[_EmscriptenHostsInfo].actions.to_list()
        if not actions:
            problems.append("{} archives or links nothing with Emscripten".format(target.label))
        problems += [
            "{} runs {} for {}".format(target.label, tools, label)
            for tools, label in actions
            if "emscripten_bin_linux" not in tools
        ]
    script = ctx.actions.declare_file(ctx.label.name + ".sh")
    ctx.actions.write(script, "#!/bin/sh\ncat <<'EOF'\n{}\nEOF\nexit {}\n".format(
        "\n".join(problems[:50]),
        1 if problems else 0,
    ), is_executable = True)
    return [DefaultInfo(executable = script)]

_darwin_emscripten_host_test = rule(
    implementation = _darwin_emscripten_host_test_impl,
    test = True,
    attrs = {"targets": attr.label_list(aspects = [_emscripten_hosts], mandatory = True)},
    doc = "Checks that the listed Darwin CI tests run on macOS and their Emscripten toolchains do not.",
)

def wasm_execution_tests(name):
    """Declares the execution platform tests of every transition that enters a Wasm package.

    Args:
      name: Name of the test suite.
    """
    common = {"tags": ["manual"], "testonly": True, "visibility": ["//visibility:private"]}
    execution_os = "_{}_execution_os".format(name)

    # The probe depends on this target in its execution configuration, so the select sees that
    # platform. On the probe itself it would see the target platform.
    _execution_os(
        name = execution_os,
        os = select({
            "@platforms//os:linux": "linux",
            "@platforms//os:macos": "macos",
        }),
        **common
    )
    probe = "_{}_probe".format(name)
    _execution_probe(name = probe, execution_os = ":" + execution_os, **common)

    # Each transition that enters a Wasm package, over the probe instead of the package.
    geode_browser_test_package(name = "_{}_renderer".format(name), package = ":" + probe, **common)
    editor_wasm_geode_transitioned_target(name = "_{}_editor".format(name), dep = ":" + probe, **common)
    editor_wasm_package_files(name = "_{}_editor_files".format(name), dep = ":" + probe, **common)
    editor_suspension_wasm(
        name = "_{}_editor_runtime".format(name),
        browser_managed_suspension = True,
        dep = ":" + probe,
        **common
    )

    # `tools` is what a Darwin test packages from its own configuration, such as Node.
    tests = [":{}_options_test".format(name)]
    _options_test(name = "{}_options_test".format(name), size = "small", tags = [LINUX_ONLY_TAG])
    for case, dep, mixed_lane_os in [
        ("tools", probe, "macos"),
        ("renderer", "_{}_renderer".format(name), "linux"),
        ("editor", "_{}_editor".format(name), "linux"),
        ("editor_files", "_{}_editor_files".format(name), "linux"),
        ("editor_runtime", "_{}_editor_runtime".format(name), "linux"),
    ]:
        darwin = "_{}_darwin_{}".format(name, case)
        ci_platform_data(
            name = darwin,
            darwin = True,
            darwin_profile = "desktop",
            dep = ":" + dep,
            target_platform = "//tools/ci:remote_macos_aarch64_gpu",
            **common
        )
        for lane, lane_test, target, os in [
            ("mixed_lane_darwin", _mixed_lane_test, darwin, mixed_lane_os),
            ("mixed_lane_linux", _mixed_lane_test, dep, "linux"),
            ("macos_only", _macos_only_test, dep, "macos"),
        ]:
            test = "{}_{}_{}_test".format(name, case, lane)
            lane_test(
                name = test,
                size = "small",
                os = os,
                tags = [LINUX_ONLY_TAG],
                target_under_test = ":" + target,
            )
            tests.append(":" + test)

    # The real targets, in the lane that has both workers: the Emscripten toolchain of every C++
    # target they need.
    graph_test = "{}_graph_test".format(name)
    _darwin_emscripten_host_test(
        name = graph_test,
        size = "small",
        tags = [LINUX_ONLY_TAG],
        target_compatible_with = select({
            "//tools/ci:on_mixed_ci_linux": [],
            "//conditions:default": ["@platforms//:incompatible"],
        }),
        targets = _DARWIN_WASM_TARGETS,
    )
    tests.append(":" + graph_test)
    native.test_suite(name = name, tests = tests)
