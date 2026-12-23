"""Test macro for direct tests of the Vulkan device."""

load("//build_defs:rules.bzl", "donner_cc_test", "donner_multi_transitioned_test")

def vulkan_driver_test(name, size = "small", **kwargs):
    """A `donner_cc_test` that opens the Vulkan driver, so it gets the private driver cache.

    Args:
      name: Rule name.
      size: Test size.
      **kwargs: Additional arguments, matching donner_cc_test.
    """
    donner_cc_test(
        name = name + "_impl",
        size = size,
        tags = ["manual"],
        **kwargs
    )

    # Keeps the backend and the default text setting, so the test compiles as a plain one does.
    donner_multi_transitioned_test(
        name = name,
        size = size,
        testonly = 1,
        dep = ":" + name + "_impl",
        opens_gpu_device = True,
        renderer_backend = "inherit",
        target_compatible_with = kwargs.get("target_compatible_with", []),
        text = "true",
    )
