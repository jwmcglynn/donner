"""Analysis tests for donner_editor_build_info action inputs and cache keys."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("//build_defs:editor_build_info.bzl", "donner_editor_build_info")

def _developer_fallback_tracks_stable_status_test_impl(ctx):
    env = analysistest.begin(ctx)
    actions = [a for a in analysistest.target_actions(env) if a.mnemonic == "DonnerEditorBuildInfo"]
    asserts.equals(env, 1, len(actions))
    if actions:
        action = actions[0]
        input_names = [f.basename for f in action.inputs.to_list()]
        asserts.true(
            env,
            "stable-status.txt" in input_names,
            "developer fallback must depend on stable-status.txt so HEAD changes invalidate cache",
        )
        asserts.true(
            env,
            any([arg.endswith("stable-status.txt") for arg in action.argv]),
            "developer fallback must pass stable-status.txt to write_build_info.sh",
        )
    return analysistest.end(env)

def _explicit_commit_excludes_stable_status_test_impl(ctx):
    env = analysistest.begin(ctx)
    actions = [a for a in analysistest.target_actions(env) if a.mnemonic == "DonnerEditorBuildInfo"]
    asserts.equals(env, 1, len(actions))
    if actions:
        action = actions[0]
        input_names = [f.basename for f in action.inputs.to_list()]
        asserts.false(
            env,
            "stable-status.txt" in input_names,
            "explicit release_source_commit must not depend on stable-status.txt",
        )
        asserts.equals(env, ["MODULE.bazel", "write_build_info.sh"], sorted(input_names))
        asserts.equals(env, {"PATH": "/usr/bin:/bin"}, action.env)
        asserts.true(
            env,
            ("a" * 40) in action.argv,
            "explicit release_source_commit must be passed on the action command line",
        )
        asserts.false(
            env,
            any([arg.endswith("stable-status.txt") for arg in action.argv]),
            "explicit release_source_commit must not pass stable-status.txt",
        )
    return analysistest.end(env)

_RELEASE_COMMIT_FLAG = str(Label("//build_defs:release_source_commit"))

_developer_fallback_tracks_stable_status_test = analysistest.make(
    _developer_fallback_tracks_stable_status_test_impl,
    config_settings = {_RELEASE_COMMIT_FLAG: ""},
)

_explicit_commit_excludes_stable_status_test = analysistest.make(
    _explicit_commit_excludes_stable_status_test_impl,
    config_settings = {_RELEASE_COMMIT_FLAG: "a" * 40},
)

def editor_build_info_test_suite(name = "editor_build_info_test_suite"):
    donner_editor_build_info(
        name = "_editor_build_info_test_subject",
        module = "//:MODULE.bazel",
        script = "//donner/editor:write_build_info.sh",
        out = "_editor_build_info_test_subject.txt",
        tags = ["manual"],
    )
    _developer_fallback_tracks_stable_status_test(
        name = "editor_build_info_developer_fallback_test",
        target_under_test = ":_editor_build_info_test_subject",
    )
    _explicit_commit_excludes_stable_status_test(
        name = "editor_build_info_explicit_commit_test",
        target_under_test = ":_editor_build_info_test_subject",
    )
    native.test_suite(
        name = name,
        tests = [
            ":editor_build_info_developer_fallback_test",
            ":editor_build_info_explicit_commit_test",
        ],
    )
