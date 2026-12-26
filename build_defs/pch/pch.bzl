"""Precompiled header (PCH) build rule for Clang-based C++ toolchains."""

load("@bazel_tools//tools/cpp:toolchain_utils.bzl", "find_cpp_toolchain")
load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")

PchInfo = provider(
    doc = "A compiled precompiled header and the headers it depends on.",
    fields = {
        "inputs": "depset of the .pch file and every header compiled into it",
        "pch": "the compiled .pch File",
    },
)

def _strip_bazel_out_include_dirs(command_line):
    """Drops empty bazel-out/<cfg>/... include dirs from toolchain command_line strings.

    `stdlib_entt.h` contains only toolchain stdlib and source-tree headers, never generated
    headers under `bazel-out/`. Filtering synthetic `bazel-out/<cfg>/...` include directories
    keeps `CppPchCompile` argv free of configuration-specific directory names under
    `supports-path-mapping`.
    """
    filtered = []
    skip_next = False
    for token in command_line:
        if skip_next:
            skip_next = False
            continue
        if token in ("-I", "-iquote", "-isystem"):
            # Look-ahead handled via pending flag below.
            filtered.append(token)
        elif (
            (token.startswith("-I") and token[2:].startswith("bazel-out/")) or
            (token.startswith("-iquote") and token[7:].startswith("bazel-out/")) or
            (token.startswith("-isystem") and token[8:].startswith("bazel-out/"))
        ):
            continue
        else:
            if filtered and filtered[-1] in ("-I", "-iquote", "-isystem") and token.startswith("bazel-out/"):
                filtered.pop()
                continue
            filtered.append(token)
    return filtered

def _rewrite_macos_pch_root(command_line):
    rewritten = []
    prefix_next = False
    for token in command_line:
        if prefix_next:
            prefix_next = False
            if token == ".":
                rewritten.append("/__bazel_pch_root__")
            elif not token.startswith("/") and not token.startswith("__BAZEL_"):
                rewritten.append("/__bazel_pch_root__/" + token)
            else:
                rewritten.append(token)
        elif token in ("-I", "-iquote", "-isystem"):
            rewritten.append(token)
            prefix_next = True
        else:
            matched_prefix = None
            for flag in ("-I", "-iquote", "-isystem"):
                if token.startswith(flag) and len(token) > len(flag):
                    matched_prefix = flag
                    break
            if matched_prefix != None:
                rest = token[len(matched_prefix):]
                if rest == ".":
                    rewritten.append(matched_prefix + "/__bazel_pch_root__")
                elif not rest.startswith("/") and not rest.startswith("__BAZEL_"):
                    rewritten.append(matched_prefix + "/__bazel_pch_root__/" + rest)
                else:
                    rewritten.append(token)
            else:
                rewritten.append(token)
    return rewritten

def _donner_cc_pch_impl(ctx):
    cc_toolchain = find_cpp_toolchain(ctx)

    requested_features = list(ctx.features)
    unsupported_features = list(ctx.disabled_features)
    if ctx.attr.opt_feature:
        requested_features = requested_features + ["opt"]
        unsupported_features = unsupported_features + ["fastbuild", "dbg"]

    feature_configuration = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = cc_toolchain,
        requested_features = requested_features,
        unsupported_features = unsupported_features,
    )

    compiler_executable = cc_common.get_tool_for_action(
        feature_configuration = feature_configuration,
        action_name = ACTION_NAMES.cpp_compile,
    )

    dep_contexts = [dep[CcInfo].compilation_context for dep in ctx.attr.deps]
    merged_context = cc_common.merge_compilation_contexts(compilation_contexts = dep_contexts)

    use_pic = cc_common.is_enabled(
        feature_configuration = feature_configuration,
        feature_name = "supports_pic",
    )

    is_macos = ctx.target_platform_has_constraint(
        ctx.attr._macos_constraint[platform_common.ConstraintValueInfo],
    )
    is_linux = ctx.target_platform_has_constraint(
        ctx.attr._linux_constraint[platform_common.ConstraintValueInfo],
    )

    extra_flags = [
        "-I.",
        "-Wthread-safety",
        "-Werror=thread-safety",
        "-Werror=dangling",
        "-Xclang",
        "-fno-pch-timestamp",
        "-fpch-instantiate-templates",
    ]
    if is_linux:
        extra_flags.append("-working-directory=/proc/self/cwd")
    if not is_macos:
        extra_flags.extend([
            "-ffile-compilation-dir=.",
            "-fdebug-compilation-dir=.",
        ])

    user_compile_flags = (
        list(ctx.fragments.cpp.copts) +
        list(ctx.fragments.cpp.cxxopts) +
        list(ctx.attr.copts) +
        extra_flags
    )

    quote_includes = depset(
        direct = ["."],
        transitive = [merged_context.quote_includes],
    )
    defines = depset(
        direct = ctx.attr.defines,
        transitive = [merged_context.defines],
    )

    compile_variables = cc_common.create_compile_variables(
        cc_toolchain = cc_toolchain,
        feature_configuration = feature_configuration,
        user_compile_flags = user_compile_flags,
        include_directories = merged_context.includes,
        quote_include_directories = quote_includes,
        system_include_directories = merged_context.system_includes,
        framework_include_directories = merged_context.framework_includes,
        preprocessor_defines = defines,
        use_pic = use_pic,
    )

    command_line = _strip_bazel_out_include_dirs(
        cc_common.get_memory_inefficient_command_line(
            feature_configuration = feature_configuration,
            action_name = ACTION_NAMES.cpp_compile,
            variables = compile_variables,
        ),
    )
    env = cc_common.get_environment_variables(
        feature_configuration = feature_configuration,
        action_name = ACTION_NAMES.cpp_compile,
        variables = compile_variables,
    )

    pch_file = ctx.actions.declare_file(ctx.label.name + ".pch")
    args = ctx.actions.args()
    if is_macos:
        args.add_all(_rewrite_macos_pch_root(command_line))
        args.add("-x", "c++-header")
        args.add("/__bazel_pch_root__/" + ctx.file.hdr.path)
        args.add("-o", pch_file)
    else:
        args.add_all(command_line)
        args.add("-x", "c++-header")
        args.add(ctx.file.hdr)
        args.add("-o", pch_file)

    execution_requirements = {}
    if is_macos:
        execution_requirements["requires-darwin"] = ""

    ctx.actions.run(
        mnemonic = "CppPchCompile",
        progress_message = "Precompiling C++ header %{label}",
        executable = compiler_executable,
        arguments = [args],
        inputs = depset(
            direct = [ctx.file.hdr] + ctx.files.extra_hdrs,
            transitive = [
                cc_toolchain.all_files,
                merged_context.headers,
            ],
        ),
        outputs = [pch_file],
        env = env,
        use_default_shell_env = True,
        execution_requirements = execution_requirements,
    )

    pch_inputs = depset(
        direct = [pch_file, ctx.file.hdr] + ctx.files.extra_hdrs,
        transitive = [merged_context.headers],
    )

    return [
        DefaultInfo(files = depset([pch_file])),
        OutputGroupInfo(pch_inputs = pch_inputs),
        PchInfo(pch = pch_file, inputs = pch_inputs),
    ]

_donner_cc_pch = rule(
    implementation = _donner_cc_pch_impl,
    toolchains = ["@bazel_tools//tools/cpp:toolchain_type"],
    fragments = ["cpp"],
    attrs = {
        "copts": attr.string_list(default = []),
        "defines": attr.string_list(default = []),
        "deps": attr.label_list(providers = [CcInfo]),
        "extra_hdrs": attr.label_list(allow_files = [".h", ".hpp"]),
        "hdr": attr.label(allow_single_file = [".h", ".hpp"], mandatory = True),
        "opt_feature": attr.bool(default = False),
        "_linux_constraint": attr.label(default = "@platforms//os:linux"),
        "_macos_constraint": attr.label(default = "@platforms//os:macos"),
    },
    doc = "Compiles a Clang C++ precompiled header (.pch) using the active C++ toolchain.",
)

def donner_cc_pch(name, visibility = None, **kwargs):
    _donner_cc_pch(
        name = name,
        visibility = visibility,
        **kwargs
    )
    native.filegroup(
        name = name + "_inputs",
        srcs = [":" + name],
        output_group = "pch_inputs",
        visibility = visibility,
    )

_CPP_EXTENSIONS = ("cc", "cpp", "cxx")
_HEADER_EXTENSIONS = ("h", "hh", "hpp", "hxx", "inc", "inl", "ipp", "def")
_VALID_PCH_PROFILES = ("default", "o1")
_CONFLICTING_COPTS = (
    "-frtti",
    "-fexceptions",
    "-fblocks",
    "-fobjc-arc",
    "-pthread",
    "-O0",
    "-O1",
    "-O2",
    "-O3",
    "-Os",
    "-Oz",
)
_CONFLICTING_COPT_PREFIXES = (
    "-ftrivial-auto-var-init",
    "-std=",
    "-DNDEBUG",
    "-UNDEBUG",
)

def _pch_eligible_srcs(srcs):
    if type(srcs) != "list" or not srcs:
        return False
    has_cpp = False
    for src in srcs:
        if type(src) != "string" or ":" in src or src.startswith(("//", "@")):
            return False
        ext = src.rpartition(".")[2] if "." in src else ""
        if ext in _CPP_EXTENSIONS:
            has_cpp = True
        elif ext not in _HEADER_EXTENSIONS:
            return False
    return has_cpp

def _pch_package_eligible(package):
    return (
        package == "donner/svg" or
        package.startswith("donner/svg/") or
        package == "donner/css" or
        package.startswith("donner/css/") or
        package == "donner/editor" or
        package.startswith("donner/editor/")
    )

def _has_conflicting_copts(copts, pch_profile):
    if copts == None:
        return False
    if type(copts) == "list":
        for opt in copts:
            if opt in _CONFLICTING_COPTS:
                return True
            for prefix in _CONFLICTING_COPT_PREFIXES:
                if opt.startswith(prefix):
                    return True
        return False
    return pch_profile == "default"

def _has_conflicting_defines(defines):
    if type(defines) != "list":
        return False
    for define in defines:
        if define == "NDEBUG" or define.startswith("NDEBUG="):
            return True
    return False

def _pch_select_pair(target):
    pch_copts = select({
        Label("//build_defs/pch:mode_stdlib_entt_linux"): [
            "-working-directory=/proc/self/cwd",
            "-include-pch",
            "$(execpath %s)" % target,
        ],
        Label("//build_defs/pch:mode_stdlib_entt_macos"): [
            "-include-pch",
            "$(execpath %s)" % target,
        ],
        "//conditions:default": [],
    })
    pch_inputs = select({
        Label("//build_defs/pch:mode_stdlib_entt_linux"): [Label(target), Label(target + "_inputs")],
        Label("//build_defs/pch:mode_stdlib_entt_macos"): [Label(target), Label(target + "_inputs")],
        "//conditions:default": [],
    })
    return pch_copts, pch_inputs

def pch_cc_library_args(package, srcs, copts, defines = [], local_defines = [], pch = None, pch_profile = "default"):
    """Returns (pch_copts, pch_inputs) selects for a donner_cc_library, or (None, None)."""
    if pch_profile not in _VALID_PCH_PROFILES:
        fail("Unknown pch_profile '{}'; valid profiles: {}".format(pch_profile, _VALID_PCH_PROFILES))
    if native.repository_name() not in ["@", "@@"]:
        return None, None
    if pch == False or not _pch_eligible_srcs(srcs):
        return None, None
    if pch != True and not _pch_package_eligible(package):
        return None, None
    if _has_conflicting_copts(copts, pch_profile):
        return None, None
    if _has_conflicting_defines(defines) or _has_conflicting_defines(local_defines):
        return None, None

    return _pch_select_pair("//build_defs/pch:stdlib_entt_" + pch_profile)

def pch_cc_test_args(package, srcs, copts, defines = [], local_defines = [], pch = None):
    """Returns (pch_copts, pch_inputs) selects for a donner_cc_test, or (None, None)."""
    if native.repository_name() not in ["@", "@@"]:
        return None, None
    if pch == False or not _pch_eligible_srcs(srcs):
        return None, None
    if pch != True and not _pch_package_eligible(package):
        return None, None
    if _has_conflicting_copts(copts, "default"):
        return None, None
    if _has_conflicting_defines(defines) or _has_conflicting_defines(local_defines):
        return None, None

    return _pch_select_pair("//build_defs/pch:stdlib_entt_default")

def pch_perf_sensitive_select(package, srcs, optimization_level, copts = [], defines = [], local_defines = [], pch = None):
    """Returns a select() resolving to the matching .pch label (or None) for perf-sensitive libs."""
    if native.repository_name() not in ["@", "@@"]:
        return None
    if pch == False or optimization_level != "O2" or not _pch_eligible_srcs(srcs):
        return None
    if pch != True and not _pch_package_eligible(package):
        return None
    if _has_conflicting_copts(copts, "default"):
        return None
    if _has_conflicting_defines(defines) or _has_conflicting_defines(local_defines):
        return None

    stdlib_target = Label("//build_defs/pch:stdlib_entt_opt_o2")
    return select({
        Label("//build_defs/pch:mode_stdlib_entt_linux"): stdlib_target,
        Label("//build_defs/pch:mode_stdlib_entt_macos"): stdlib_target,
        "//conditions:default": None,
    })
