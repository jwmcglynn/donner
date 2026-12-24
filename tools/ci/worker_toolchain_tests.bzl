"""Analysis test for which LLVM toolchain the preinstalled Linux worker platform selects."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")

_WORKER = str(Label("//tools/ci:linux_ci"))

def _uses_worker_toolchain_impl(ctx):
    env = analysistest.begin(ctx)
    compiles = [a for a in analysistest.target_actions(env) if a.mnemonic == "CppCompile"]
    asserts.true(env, compiles, "expected a compile action")
    for action in compiles:
        asserts.true(
            env,
            "llvm_worker_linux_aarch64" in action.argv[0],
            "the worker platform compiles with another toolchain: %s" % action.argv[0],
        )
    return analysistest.end(env)

# The downloaded toolchain comes last, where Bazel gives it the highest priority. That is what
# `--config=re --config=asan` does, because the sanitizer configs include `--config=latest_llvm`.
_uses_worker_toolchain_test = analysistest.make(
    _uses_worker_toolchain_impl,
    config_settings = {
        "//command_line_option:extra_execution_platforms": [_WORKER],
        "//command_line_option:extra_toolchains": [
            str(Label("@llvm_worker_linux_aarch64//:cc-toolchain-aarch64-linux")),
            str(Label("@llvm_toolchain_linux_aarch64//:cc-toolchain-aarch64-linux")),
        ],
        "//command_line_option:platforms": _WORKER,
    },
)

def worker_toolchain_test(name):
    """Checks that a downloaded toolchain cannot replace the preinstalled one on its worker."""
    _uses_worker_toolchain_test(
        name = name,
        target_under_test = "//tools/ci:release_compiler_identity",
        target_compatible_with = ["@platforms//os:linux"],
    )
