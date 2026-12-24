"""The entries of an environment option that a transition passes on."""

# Graphics settings for tests on Linux. They name Linux drivers, their files and their windowing.
LINUX_GRAPHICS_ENVIRONMENT = [
    "EGL_PLATFORM",
    "GALLIUM_DRIVER",
    "LIBGL_ALWAYS_SOFTWARE",
    "LIBGL_DRIVERS_PATH",
    "MESA_LOADER_DRIVER_OVERRIDE",
    "MESA_VK_IGNORE_CONFORMANCE_WARNING",
    "VK_DRIVER_FILES",
    "VK_ICD_FILENAMES",
    "WGPU_BACKEND",
    "XDG_RUNTIME_DIR",
    "__EGL_VENDOR_LIBRARY_FILENAMES",
    "__GLX_VENDOR_LIBRARY_NAME",
]

def _name(value):
    """The variable of a `NAME=VALUE`, `NAME` or `=NAME` entry."""
    return value[1:] if value.startswith("=") else value.split("=", 1)[0]

def without_linux_graphics(values):
    """Drops the graphics settings of Linux tests, for tests that run on macOS.

    Args:
      values: `--test_env` entries, in option order.

    Returns:
      The other entries, in the same order.
    """
    return [value for value in values if _name(value) not in LINUX_GRAPHICS_ENVIRONMENT]

def effective_environment(values):
    """Resolves the entries of `--action_env` or `--host_action_env`.

    A transition reads one entry for each time the option was given, including entries that a later
    one replaced or unset, and Bazel hashes the list a transition returns into the output directory
    name. A variable also keeps the position where it was first given. Returning only the entries
    that count, in one order, gives hosts whose rc files differ in replaced entries the same output
    paths, and so the same action keys.

    Args:
      values: `NAME=VALUE`, `NAME` (inherit) and `=NAME` (unset) entries, in option order.

    Returns:
      The last entry of each variable that is still set, sorted.
    """
    seen = {}
    effective = []
    for value in reversed(values):
        if _name(value) in seen:
            continue
        seen[_name(value)] = True
        if not value.startswith("="):
            effective.append(value)
    return sorted(effective)
