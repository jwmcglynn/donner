"""Analysis tests for linking Linux tests against interface stubs of their shared libraries."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")

_LIBRARY = Label("//build_defs/interface_libraries:fixture_lib")

def _fixture_files(files):
    return [f for f in files if f.owner == _LIBRARY]

def _links_against_stubs_impl(ctx):
    env = analysistest.begin(ctx)
    target = analysistest.target_under_test(env)
    links = [a for a in analysistest.target_actions(env) if a.mnemonic == "CppLink"]
    asserts.equals(env, 1, len(links), "expected one link action for the test executable")
    linked = _fixture_files(links[0].inputs.to_list())
    asserts.true(
        env,
        [f for f in linked if f.extension == "ifso"],
        "the test link takes no interface stub of the library: %s" % linked,
    )
    asserts.false(
        env,
        [f for f in linked if f.extension == "so"],
        "the test link takes the library's full shared object: %s" % linked,
    )
    loaded = _fixture_files(target[DefaultInfo].default_runfiles.files.to_list())
    asserts.true(
        env,
        [f for f in loaded if f.extension == "so"],
        "the test runfiles lack the library's shared object: %s" % loaded,
    )
    asserts.false(
        env,
        [f for f in loaded if f.extension == "ifso"],
        "the test runfiles carry an interface stub: %s" % loaded,
    )
    return analysistest.end(env)

_links_against_stubs_test = analysistest.make(
    _links_against_stubs_impl,
    config_settings = {"//command_line_option:features": ["interface_shared_libraries"]},
)

def interface_libraries_test(name):
    """Checks that a dynamically linked test links stubs and loads the full shared objects.

    Only the worker LLVM toolchain declares the feature, so the test is incompatible elsewhere.
    """
    _links_against_stubs_test(
        name = name,
        target_under_test = ":fixture_test",
        target_compatible_with = ["//tools/ci:worker_llvm"],
    )
