"""Analysis tests for precompiled header configuration and opt-out rules."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@rules_cc//cc:defs.bzl", "cc_library")
load(":pch.bzl", "pch_cc_library_args")

def _has_include_pch(actions):
    for action in actions:
        if action.mnemonic == "CppCompile" and "-include-pch" in action.argv:
            return True
    return False

def _pch_action_test_impl(ctx):
    env = analysistest.begin(ctx)
    actions = [a for a in analysistest.target_actions(env) if a.mnemonic == "CppPchCompile"]
    asserts.equals(env, 1, len(actions))
    if actions:
        argv = actions[0].argv
        asserts.true(env, "-x" in argv and "c++-header" in argv)
        asserts.true(env, "-fno-pch-timestamp" in argv)
        asserts.true(env, "-fpch-instantiate-templates" in argv)

        # Ensure no configuration-dependent bazel-out/ include directories leak into argv.
        for i in range(len(argv)):
            arg = argv[i]
            if arg in ("-I", "-iquote", "-isystem") and i + 1 < len(argv):
                asserts.false(
                    env,
                    argv[i + 1].startswith("bazel-out/") or argv[i + 1].startswith("/__bazel_pch_root__/bazel-out/"),
                    "PCH compile argv must not embed bazel-out/ include directory: " + argv[i + 1],
                )
        is_macos = ctx.target_platform_has_constraint(
            ctx.attr._macos_constraint[platform_common.ConstraintValueInfo],
        )
        is_linux = ctx.target_platform_has_constraint(
            ctx.attr._linux_constraint[platform_common.ConstraintValueInfo],
        )
        if is_macos:
            asserts.true(
                env,
                any([arg.startswith("/__bazel_pch_root__/") for arg in argv]),
                "macOS PCH compile must remap source paths under /__bazel_pch_root__/",
            )
        elif is_linux:
            asserts.true(env, "-working-directory=/proc/self/cwd" in argv)
    return analysistest.end(env)

_pch_action_test = analysistest.make(
    _pch_action_test_impl,
    attrs = {
        "_linux_constraint": attr.label(default = "@platforms//os:linux"),
        "_macos_constraint": attr.label(default = "@platforms//os:macos"),
    },
)

def _consumer_pch_test_impl(ctx):
    env = analysistest.begin(ctx)
    actions = analysistest.target_actions(env)
    asserts.equals(env, ctx.attr.expect_pch, _has_include_pch(actions))
    return analysistest.end(env)

_PCH_MODE = str(Label("//build_defs/pch:mode"))
_LLVM_LATEST = str(Label("//build_defs:llvm_latest"))
_THREADING = str(Label("//donner/base:threading"))

_consumer_pch_off_test = analysistest.make(
    _consumer_pch_test_impl,
    attrs = {"expect_pch": attr.bool(mandatory = True)},
    config_settings = {
        _PCH_MODE: "off",
    },
)

_consumer_pch_on_test = analysistest.make(
    _consumer_pch_test_impl,
    attrs = {"expect_pch": attr.bool(mandatory = True)},
    config_settings = {
        "//command_line_option:collect_code_coverage": False,
        "//command_line_option:compilation_mode": "fastbuild",
        _LLVM_LATEST: "1",
        _PCH_MODE: "stdlib_entt",
        _THREADING: True,
    },
)

_consumer_pch_host_linux_test = analysistest.make(
    _consumer_pch_test_impl,
    attrs = {"expect_pch": attr.bool(mandatory = True)},
    config_settings = {
        "//command_line_option:collect_code_coverage": False,
        "//command_line_option:compilation_mode": "fastbuild",
        _LLVM_LATEST: "0",
        _PCH_MODE: "stdlib_entt",
        _THREADING: True,
    },
)

_consumer_pch_linux_opt_non_pic_test = analysistest.make(
    _consumer_pch_test_impl,
    attrs = {"expect_pch": attr.bool(mandatory = True)},
    config_settings = {
        "//command_line_option:collect_code_coverage": False,
        "//command_line_option:compilation_mode": "opt",
        "//command_line_option:force_pic": False,
        _LLVM_LATEST: "1",
        _PCH_MODE: "stdlib_entt",
        _THREADING: True,
    },
)

_consumer_pch_no_threading_test = analysistest.make(
    _consumer_pch_test_impl,
    attrs = {"expect_pch": attr.bool(mandatory = True)},
    config_settings = {
        "//command_line_option:collect_code_coverage": False,
        "//command_line_option:compilation_mode": "fastbuild",
        _LLVM_LATEST: "1",
        _PCH_MODE: "stdlib_entt",
        _THREADING: False,
    },
)

def _declare_fixture(name, copts = [], defines = [], pch = True):
    pch_copts, pch_inputs = pch_cc_library_args(
        package = "donner/svg",
        srcs = ["pch_test_fixture.cc"],
        copts = copts,
        defines = defines,
        pch = pch,
    )
    cc_library(
        name = name,
        srcs = ["pch_test_fixture.cc"],
        copts = copts + (pch_copts if pch_copts != None else []),
        defines = defines,
        additional_compiler_inputs = pch_inputs if pch_inputs != None else [],
        tags = ["manual"],
    )

def pch_test_suite(name):
    _declare_fixture(name = "pch_eligible_fixture")
    _declare_fixture(name = "pch_disabled_fixture", pch = False)
    _declare_fixture(name = "pch_rtti_fixture", copts = ["-frtti"])
    _declare_fixture(name = "pch_ndebug_fixture", defines = ["NDEBUG"])

    _pch_action_test(
        name = "pch_action_flags_test",
        target_under_test = ":stdlib_entt_default",
    )
    _consumer_pch_off_test(
        name = "pch_off_disables_include_pch_test",
        target_under_test = ":pch_eligible_fixture",
        expect_pch = False,
    )
    _consumer_pch_on_test(
        name = "pch_on_enables_include_pch_test",
        target_under_test = ":pch_eligible_fixture",
        expect_pch = True,
    )
    _consumer_pch_on_test(
        name = "pch_false_opts_out_test",
        target_under_test = ":pch_disabled_fixture",
        expect_pch = False,
    )
    _consumer_pch_on_test(
        name = "pch_conflicting_copt_opts_out_test",
        target_under_test = ":pch_rtti_fixture",
        expect_pch = False,
    )
    _consumer_pch_on_test(
        name = "pch_ndebug_define_opts_out_test",
        target_under_test = ":pch_ndebug_fixture",
        expect_pch = False,
    )
    _consumer_pch_no_threading_test(
        name = "pch_threading_disabled_opts_out_test",
        target_under_test = ":pch_eligible_fixture",
        expect_pch = False,
    )
    _consumer_pch_host_linux_test(
        name = "pch_linux_host_clang_opts_out_test",
        target_under_test = ":pch_eligible_fixture",
        expect_pch = False,
        target_compatible_with = ["@platforms//os:linux"],
    )
    _consumer_pch_linux_opt_non_pic_test(
        name = "pch_linux_opt_non_pic_opts_out_test",
        target_under_test = ":pch_eligible_fixture",
        expect_pch = False,
        target_compatible_with = ["@platforms//os:linux"],
    )

    native.test_suite(
        name = name,
        tests = [
            ":pch_action_flags_test",
            ":pch_off_disables_include_pch_test",
            ":pch_on_enables_include_pch_test",
            ":pch_false_opts_out_test",
            ":pch_conflicting_copt_opts_out_test",
            ":pch_ndebug_define_opts_out_test",
            ":pch_threading_disabled_opts_out_test",
            ":pch_linux_host_clang_opts_out_test",
            ":pch_linux_opt_non_pic_opts_out_test",
        ],
    )
