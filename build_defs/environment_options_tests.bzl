"""Tests for environment_options.bzl."""

load("@bazel_skylib//lib:unittest.bzl", "asserts", "unittest")
load("//build_defs:environment_options.bzl", "LINUX_GRAPHICS_ENVIRONMENT", "effective_environment", "without_linux_graphics")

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

def _without_linux_graphics_test_impl(ctx):
    env = unittest.begin(ctx)

    # Written out, so that a change of the list is a change here.
    graphics = [
        "EGL_PLATFORM=surfaceless",
        "GALLIUM_DRIVER=llvmpipe",
        "LIBGL_ALWAYS_SOFTWARE=1",
        "LIBGL_DRIVERS_PATH=/drivers",
        "MESA_LOADER_DRIVER_OVERRIDE=llvmpipe",
        "MESA_VK_IGNORE_CONFORMANCE_WARNING=1",
        "VK_DRIVER_FILES=/driver.json",
        "VK_ICD_FILENAMES=/driver.json",
        "WGPU_BACKEND=vulkan",
        "XDG_RUNTIME_DIR=/tmp",
        "__EGL_VENDOR_LIBRARY_FILENAMES=/vendor.json",
        "__GLX_VENDOR_LIBRARY_NAME=mesa",
    ]
    names = [value.split("=", 1)[0] for value in graphics]
    asserts.equals(env, names, LINUX_GRAPHICS_ENVIRONMENT)
    kept = ["PATH=/bin", "LLM", "LD_LIBRARY_PATH=/lib", "NIX_LD=/ld", "XDG_RUNTIME_DIRECTORY=1", "=OTHER"]
    asserts.equals(env, kept, without_linux_graphics(kept[:3] + graphics + kept[3:]))
    asserts.equals(env, [], without_linux_graphics(["VK_DRIVER_FILES", "=VK_ICD_FILENAMES"]))
    return unittest.end(env)

without_linux_graphics_test = unittest.make(_without_linux_graphics_test_impl)
