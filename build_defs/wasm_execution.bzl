"""Where the Emscripten actions below a Darwin CI target run.

A Darwin CI target prefers macOS execution platforms, so that the tools it packages, such as Node,
run on the macOS worker of its test. A WebAssembly package below it holds no macOS binary, so its
compiles and links can run on the Linux workers, and leave the macOS ones to native builds and tests.
"""

load("//build_defs:environment_options.bzl", "effective_environment")

_PLATFORMS = "//command_line_option:extra_execution_platforms"
_HOST_PLATFORM = "//command_line_option:host_platform"
_ACTION_ENVS = ["//command_line_option:action_env", "//command_line_option:host_action_env"]

# The options `wasm_execution_options` reads and returns, for the transition's inputs and outputs.
WASM_EXECUTION_OPTIONS = [_PLATFORMS, _HOST_PLATFORM] + _ACTION_ENVS

_DARWIN = Label("//tools/ci:remote_macos_aarch64")
_LINUX = Label("//tools/ci:linux_ci")

# What the Darwin CI transition adds to the action environments. Every value is a macOS path or
# names the selected Xcode.
_DARWIN_ENVIRONMENT = ["DEVELOPER_DIR", "DONNER_CI_XCODE_IDENTITY", "PATH"]

def _is(platform, label):
    return str(platform).lstrip("@") == str(label).lstrip("@")

def wasm_execution_options(settings):
    """Moves the build actions of a WebAssembly package below a Darwin CI target to Linux.

    Changes nothing but replaced environment entries unless macOS is the preferred execution platform
    and the CI Linux platform is available too. Only the Darwin CI transition of the mixed-platform
    lane produces that; local builds, `--config=remote-macos` and Linux targets keep every option.

    Args:
      settings: Transition settings with every option of WASM_EXECUTION_OPTIONS.

    Returns:
      A value for each option of WASM_EXECUTION_OPTIONS.
    """
    options = {option: settings[option] for option in WASM_EXECUTION_OPTIONS}
    for option in _ACTION_ENVS:
        options[option] = effective_environment(settings[option])
    platforms = settings[_PLATFORMS]
    if not platforms or not _is(platforms[0], _DARWIN) or not any([_is(p, _LINUX) for p in platforms]):
        return options

    options[_PLATFORMS] = [str(_LINUX)] + [str(p) for p in platforms if not _is(p, _LINUX)]
    options[_HOST_PLATFORM] = str(_LINUX)
    for option in _ACTION_ENVS:
        options[option] = [
            value
            for value in options[option]
            if value.split("=", 1)[0] not in _DARWIN_ENVIRONMENT
        ]
    return options
