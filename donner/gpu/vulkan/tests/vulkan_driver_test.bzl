"""Test macro for direct tests of the Vulkan device."""

load("//build_defs:rules.bzl", "donner_cc_test", "donner_multi_transitioned_test")

def vulkan_driver_test(name, srcs, deps, env, target_compatible_with, size = "small"):
    """A `donner_cc_test` that opens the Vulkan driver, so it gets the private driver cache.

    Args:
      name: Rule name.
      srcs: Source files.
      deps: Dependencies.
      env: Environment of the test.
      target_compatible_with: Platforms the test runs on.
      size: Test size.
    """
    donner_cc_test(
        name = name + "_impl",
        size = size,
        srcs = srcs,
        env = env,
        tags = ["manual"],
        target_compatible_with = target_compatible_with,
        deps = deps,
    )

    # Keeps the backend, and sets the default text setting explicitly because the rule resets it.
    donner_multi_transitioned_test(
        name = name,
        size = size,
        testonly = 1,
        dep = ":" + name + "_impl",
        opens_gpu_device = True,
        renderer_backend = "inherit",
        target_compatible_with = target_compatible_with,
        text = "true",
    )
