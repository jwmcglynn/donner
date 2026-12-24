"""Tests for environment_options.bzl."""

load("@bazel_skylib//lib:unittest.bzl", "asserts", "unittest")
load("//build_defs:environment_options.bzl", "effective_environment")

def _effective_environment_test_impl(ctx):
    env = unittest.begin(ctx)
    asserts.equals(env, [], effective_environment([]))

    # Nothing replaced: every entry is kept, and the order given does not matter.
    plain = ["B=1", "INHERITED", "A=x=y", "EMPTY="]
    asserts.equals(env, ["A=x=y", "B=1", "EMPTY=", "INHERITED"], effective_environment(plain))
    asserts.equals(env, effective_environment(plain), effective_environment(reversed(plain)))

    # What a host adds first and the repository then replaces or unsets leaves no trace.
    repository = ["B=2", "=HOST_ONLY", "=INHERITED"]
    asserts.equals(env, ["B=2"], effective_environment(repository))
    asserts.equals(
        env,
        ["B=2"],
        effective_environment(["HOST_ONLY=/host", "B=1", "INHERITED"] + repository),
    )

    # A later entry sets an unset variable again.
    asserts.equals(env, ["A=2"], effective_environment(["A=1", "=A", "A=2"]))
    return unittest.end(env)

effective_environment_test = unittest.make(_effective_environment_test_impl)
