"""Checks that Donner's own object files reference no threading symbol with threading compiled out.

`threading_symbol_check_test` builds `target` with `//donner/base:threading=false` and
`compilation_mode=fastbuild`, through a configuration transition, and collects the static
libraries of the C++ libraries it depends on whose labels are in this repository's `//donner/...`
packages: an aspect follows `deps` and `implementation_deps` and keeps each library's own linker
input. Libraries of external repositories, of `//third_party` and of the toolchain are not
collected, so what they reference is
outside the check. A build action lists the undefined symbols of every collected object with the
C++ toolchain's `nm`, attributes each forbidden one to the function that references it with the
toolchain's `objdump`, and writes each reference that the allow list does not cover; the test
prints them, naming the library, the object, the function and the symbol, and fails if there is
any (build_defs/threading_symbol_check.py).
"""

load("@bazel_tools//tools/cpp:toolchain_utils.bzl", "find_cpp_toolchain", "use_cpp_toolchain")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")

DonnerArchivesInfo = provider(
    doc = "Static libraries of this repository's //donner/... C++ libraries, with their owners.",
    fields = {"archives": "depset of struct(owner, file)"},
)

_DEP_ATTRS = ["deps", "implementation_deps"]
_THIS_REPOSITORY = Label("//:BUILD.bazel").workspace_name

def _in_scope(label):
    return label.workspace_name == _THIS_REPOSITORY and (
        label.package == "donner" or label.package.startswith("donner/")
    )

def _donner_archives_impl(target, ctx):
    direct = []
    if CcInfo in target and _in_scope(target.label):
        for linker_input in target[CcInfo].linking_context.linker_inputs.to_list():
            if linker_input.owner != target.label:
                continue
            for library in linker_input.libraries:
                archive = library.pic_static_library or library.static_library
                if archive != None:
                    direct.append(struct(owner = str(target.label), file = archive))
    transitive = []
    for name in _DEP_ATTRS:
        for dep in getattr(ctx.rule.attr, name, []):
            if DonnerArchivesInfo in dep:
                transitive.append(dep[DonnerArchivesInfo].archives)
    return [DonnerArchivesInfo(archives = depset(direct, transitive = transitive))]

_donner_archives = aspect(
    implementation = _donner_archives_impl,
    attr_aspects = _DEP_ATTRS,
)

def _checked_configuration_impl(_settings, _attr):
    return {
        "//command_line_option:compilation_mode": "fastbuild",
        "//donner/base:threading": False,
    }

# Threading compiled out, and unoptimized, so that no call is inlined and each reference stays in
# the function that makes it. A raw transition, because the compilation mode is not a product
# variant setting; build_defs/check_variant_transitions.py lists it as reviewed.
_checked_configuration = transition(
    implementation = _checked_configuration_impl,
    inputs = [],
    outputs = ["//command_line_option:compilation_mode", "//donner/base:threading"],
)

def _checked_wasm_configuration_impl(settings, _attr):
    return {
        "//command_line_option:compilation_mode": "fastbuild",
        "//donner/base:threading": False,
        "//command_line_option:compiler": "emscripten",
        "//command_line_option:cpu": "wasm",
        "//command_line_option:features": list(settings["//command_line_option:features"]),
        "//command_line_option:dynamic_mode": "off",
        "//command_line_option:linkopt": list(settings["//command_line_option:linkopt"]),
        "//command_line_option:platforms": ["@emsdk//:platform_wasm"],
        "//command_line_option:custom_malloc": "@emsdk//emscripten_toolchain:malloc",
    }

# Same as _checked_configuration for Emscripten WebAssembly targets. A raw transition, listed as
# reviewed in build_defs/check_variant_transitions.py.
_checked_wasm_configuration = transition(
    implementation = _checked_wasm_configuration_impl,
    inputs = [
        "//command_line_option:features",
        "//command_line_option:linkopt",
    ],
    outputs = [
        "//command_line_option:compilation_mode",
        "//donner/base:threading",
        "//command_line_option:compiler",
        "//command_line_option:cpu",
        "//command_line_option:features",
        "//command_line_option:dynamic_mode",
        "//command_line_option:linkopt",
        "//command_line_option:platforms",
        "//command_line_option:custom_malloc",
    ],
)

def _threading_symbol_check_impl(ctx):
    target = ctx.attr.target[0] if type(ctx.attr.target) == "list" else ctx.attr.target
    archives = target[DonnerArchivesInfo].archives.to_list()
    if not archives:
        fail("%s collected no //donner/... library from %s" % (ctx.label, target.label))
    cc_toolchain = find_cpp_toolchain(ctx)
    report = ctx.actions.declare_file(ctx.label.name + ".report")
    args = ctx.actions.args()
    args.add("--nm", cc_toolchain.nm_executable)
    args.add("--objdump", cc_toolchain.objdump_executable)
    args.add("--allowlist", ctx.file.allowlist)
    args.add("--report", report)
    args.add_all([archive.owner + "=" + archive.file.path for archive in archives])
    ctx.actions.run(
        executable = ctx.executable._checker,
        arguments = [args],
        inputs = depset(
            [archive.file for archive in archives] + [ctx.file.allowlist],
            transitive = [cc_toolchain.all_files],
        ),
        outputs = [report],
        mnemonic = "ThreadingSymbolCheck",
        progress_message = "Listing threading symbols of %d Donner libraries" % len(archives),
    )
    script = ctx.actions.declare_file(ctx.label.name + ".sh")
    ctx.actions.write(
        script,
        "#!/bin/sh\ncat '{0}'\ngrep -q '^PASS' '{0}'\n".format(report.short_path),
        is_executable = True,
    )
    return [DefaultInfo(executable = script, runfiles = ctx.runfiles(files = [report]))]

threading_symbol_check_test = rule(
    implementation = _threading_symbol_check_impl,
    test = True,
    attrs = {
        "target": attr.label(
            mandatory = True,
            aspects = [_donner_archives],
            cfg = _checked_configuration,
            doc = "The library whose //donner/... dependencies are checked.",
        ),
        "allowlist": attr.label(
            mandatory = True,
            allow_single_file = [".json"],
            doc = "Forbidden references allowed in named objects, with the reason for each.",
        ),
        "_checker": attr.label(
            default = "//build_defs:threading_symbol_check",
            executable = True,
            cfg = "exec",
        ),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
    toolchains = use_cpp_toolchain(),
    fragments = ["cpp"],
    doc = "Fails when a //donner/... object built with threading compiled out references a " +
          "threading symbol that the allow list does not cover.",
)

wasm_threading_symbol_check_test = rule(
    implementation = _threading_symbol_check_impl,
    test = True,
    attrs = {
        "target": attr.label(
            mandatory = True,
            aspects = [_donner_archives],
            cfg = _checked_wasm_configuration,
            doc = "The WebAssembly target whose //donner/... dependencies are checked.",
        ),
        "allowlist": attr.label(
            mandatory = True,
            allow_single_file = [".json"],
            doc = "Forbidden references allowed in named objects, with the reason for each.",
        ),
        "_checker": attr.label(
            default = "//build_defs:threading_symbol_check",
            executable = True,
            cfg = "exec",
        ),
        "_allowlist_function_transition": attr.label(
            default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
        ),
    },
    toolchains = use_cpp_toolchain(),
    fragments = ["cpp"],
    doc = "Fails when a WebAssembly //donner/... object built with threading compiled out " +
          "references a threading symbol that the allow list does not cover.",
)
