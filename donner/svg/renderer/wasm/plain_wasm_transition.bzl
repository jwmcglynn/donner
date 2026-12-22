"""Target-level transition that compiles the plain software Wasm module with threading disabled."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")

_ALLOW_OUTPUT_EXTNAMES = [
    ".js",
    ".wasm",
    ".wasm.map",
    ".data",
    ".js.symbols",
    ".wasm.debug.wasm",
    ".html",
    ".ts",
    ".d.ts",
]

def _plain_wasm_transition_impl(settings, _attr):
    return {
        "//command_line_option:compiler": "emscripten",
        "//command_line_option:cpu": "wasm",
        "//command_line_option:features": list(settings["//command_line_option:features"]),
        "//command_line_option:dynamic_mode": "off",
        "//command_line_option:linkopt": list(settings["//command_line_option:linkopt"]),
        "//command_line_option:platforms": ["@emsdk//:platform_wasm"],
        "//command_line_option:custom_malloc": "@emsdk//emscripten_toolchain:malloc",
        "//donner/base:threading": False,
    }

# Raw transition because compile sharing applies to native platforms only;
# build_defs/check_variant_transitions.py lists it as reviewed.
_plain_wasm_transition = transition(
    implementation = _plain_wasm_transition_impl,
    inputs = [
        "//command_line_option:features",
        "//command_line_option:linkopt",
    ],
    outputs = [
        "//command_line_option:compiler",
        "//command_line_option:cpu",
        "//command_line_option:features",
        "//command_line_option:dynamic_mode",
        "//command_line_option:linkopt",
        "//command_line_option:platforms",
        "//command_line_option:custom_malloc",
        "//donner/base:threading",
    ],
)

def _plain_wasm_cc_binary_impl(ctx):
    args = ctx.actions.args()
    cc_target = ctx.attr.cc_target[0]

    for output in ctx.outputs.outputs:
        valid_extname = False
        for allowed_extname in _ALLOW_OUTPUT_EXTNAMES:
            if output.path.endswith(allowed_extname):
                valid_extname = True
                break
        if not valid_extname:
            fail("Invalid output '{}'. Allowed extnames: {}".format(
                output.basename,
                ", ".join(_ALLOW_OUTPUT_EXTNAMES),
            ))

    args.add_all("--archive", ctx.files.cc_target)
    args.add_joined("--outputs", ctx.outputs.outputs, join_with = ",")

    ctx.actions.run(
        inputs = ctx.files.cc_target,
        outputs = ctx.outputs.outputs,
        arguments = [args],
        executable = ctx.executable._wasm_binary_extractor,
    )

    return [
        DefaultInfo(
            files = depset(ctx.outputs.outputs),
            data_runfiles = ctx.runfiles(transitive_files = depset(ctx.outputs.outputs)),
        ),
        OutputGroupInfo(_wasm_tar = cc_target.files),
    ]

plain_wasm_cc_binary = rule(
    implementation = _plain_wasm_cc_binary_impl,
    attrs = {
        "cc_target": attr.label(
            cfg = _plain_wasm_transition,
            mandatory = True,
        ),
        "outputs": attr.output_list(
            allow_empty = False,
            mandatory = True,
        ),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
        "_wasm_binary_extractor": attr.label(
            executable = True,
            allow_files = True,
            cfg = "exec",
            default = Label("@emsdk//emscripten_toolchain:wasm_binary"),
        ),
    },
    doc = "Builds a plain software Wasm binary with //donner/base:threading=false.",
)

def _single_output_group_file(target, group):
    files = getattr(target[OutputGroupInfo], group).to_list()
    if len(files) != 1:
        fail("Expected 1 '{}' output from {}, got {}".format(group, target.label, len(files)))
    return files[0]

def _plain_wasm_notice_files_impl(ctx):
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

plain_wasm_notice_files = rule(
    implementation = _plain_wasm_notice_files_impl,
    attrs = {
        "dep": attr.label(
            cfg = _plain_wasm_transition,
            mandatory = True,
        ),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
    doc = "Builds the standalone software Wasm NOTICE under _plain_wasm_transition.",
)

PlainWasmThreadingProbeInfo = provider(
    doc = "Records the threading setting observed under _plain_wasm_transition.",
    fields = {"threading": "bool value of //donner/base:threading"},
)

def _plain_wasm_threading_probe_target_impl(ctx):
    return [PlainWasmThreadingProbeInfo(
        threading = ctx.attr._threading[BuildSettingInfo].value,
    )]

plain_wasm_threading_probe_target = rule(
    implementation = _plain_wasm_threading_probe_target_impl,
    attrs = {
        "_threading": attr.label(default = "//donner/base:threading"),
    },
)

def _plain_wasm_threading_probe_wrapper_impl(ctx):
    return [ctx.attr.target[0][PlainWasmThreadingProbeInfo]]

plain_wasm_threading_probe_wrapper = rule(
    implementation = _plain_wasm_threading_probe_wrapper_impl,
    attrs = {
        "target": attr.label(
            cfg = _plain_wasm_transition,
            mandatory = True,
        ),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
)

def _plain_wasm_threading_disabled_test_impl(ctx):
    env = analysistest.begin(ctx)
    target = analysistest.target_under_test(env)
    asserts.false(
        env,
        target[PlainWasmThreadingProbeInfo].threading,
        "plain_wasm_cc_binary transition must set //donner/base:threading=false",
    )
    return analysistest.end(env)

plain_wasm_threading_disabled_test = analysistest.make(
    _plain_wasm_threading_disabled_test_impl,
    config_settings = {
        str(Label("//donner/base:threading")): True,
    },
)
