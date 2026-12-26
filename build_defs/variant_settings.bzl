"""Product variant build settings, and the one configuration every native variant shares.

Tests run in several product variants (renderer backend, text tier, Darwin test profile), each in
its own configuration, so every library below a variant test compiles once per variant even when
its commands are identical. `donner_cc_library` compiles a library's own sources once per platform
by default (see variant_neutral.bzl), resetting the settings of VARIANT_SETTINGS at its compile
edge and keeping those of CARRIED_VARIANT_SETTINGS.

The native test-variant transitions are declared through `variant_transition`, which fails at load
time when an output is neither a variant setting here nor a platform option, so a new variant
setting cannot be left out of the reset. build_defs/check_variant_transitions.py lists every other
`transition()` that writes one of these settings, with the reason it stays outside, and fails on an
unreviewed one.
"""

# Each variant setting and its value in the variant-neutral configuration: the value of the Linux
# CI root configuration, so Linux neutral compiles share that configuration.
VARIANT_SETTINGS = {
    "//build_defs:disable_backend_test_transition": False,
    "//build_defs:metal_shader_validation": "on",
    "//donner/svg/renderer:renderer_backend": "tiny_skia",
    "//donner/svg/renderer:text": True,
    "//donner/svg/renderer:text_full": False,
    "//donner/svg/renderer/geode:enable_geode": False,
}

# Variant settings that the variant-neutral configuration carries over unchanged instead of
# resetting, each with the reason. A setting whose define reaches public headers belongs here: it
# cannot be reset at a library's compile edge without opting every dependent library out of
# sharing. Libraries still share their compiles across the product variants above, separately for
# each value of these settings. A setting is in this dict or in VARIANT_SETTINGS, never both.
CARRIED_VARIANT_SETTINGS = {
    "//donner/base:threading": "Its define reaches the task scheduler's public headers, and through " +
                               "them every library above the scheduler.",
}

# Variant settings for packages that build only in the full text tier (such as //donner/editor)
# but are otherwise independent of the renderer backend and platform test profile.
TEXT_FULL_VARIANT_SETTINGS = VARIANT_SETTINGS | {
    "//donner/svg/renderer:text": True,
    "//donner/svg/renderer:text_full": True,
}

# Packages, with their subpackages, whose donner_cc_library and donner_cc_test targets build only
# in the full text tier and share one full-text compile across renderer backends by default.
TEXT_FULL_NEUTRAL_PACKAGES = {
    "donner/editor": "The editor builds only in the full text tier, so its backend-neutral " +
                     "targets share one full-text compile across renderer backends.",
}

# Packages, with their subpackages, whose donner_cc_library and donner_cc_test targets compile in
# place by default because they build only in some product variants: compiled in the neutral
# configuration, their dependencies are incompatible, which would make the target incompatible in
# every variant and skip it silently. A target elsewhere opts out with `variant_neutral = False`.
VARIANT_DEPENDENT_PACKAGES = {
    "donner/svg/renderer/geode": "The Geode backend builds only with Geode enabled.",
}

def variant_neutral_default(package):
    """Default `variant_neutral` mode for targets in `package`.

    Args:
      package: The package name.

    Returns:
      "text_full" under a TEXT_FULL_NEUTRAL_PACKAGES entry, False under a
      VARIANT_DEPENDENT_PACKAGES entry, and True elsewhere.
    """
    for prefix in TEXT_FULL_NEUTRAL_PACKAGES:
        if package == prefix or package.startswith(prefix + "/"):
            return "text_full"
    for prefix in VARIANT_DEPENDENT_PACKAGES:
        if package == prefix or package.startswith(prefix + "/"):
            return False
    return True

# Options that select or configure the platform a variant runs on.
PLATFORM_OPTIONS = [
    "//build_defs:llvm_latest",
    "//command_line_option:action_env",
    "//command_line_option:extra_execution_platforms",
    "//command_line_option:host_action_env",
    "//command_line_option:host_platform",
    "//command_line_option:linkopt",
    "//command_line_option:platforms",
    "//command_line_option:test_env",
]

_PLATFORMS = "//command_line_option:platforms"
_DARWIN = str(Label("//tools/ci:remote_macos_aarch64"))

# The other Darwin CI platforms inherit this one and differ at most in the execution properties a
# test requests; the target CPU, OS and toolchain are the same. Ordinary Darwin tests run with
# shader validation off, so the neutral Darwin configuration is theirs.
_DARWIN_NEUTRAL = {
    _PLATFORMS: [_DARWIN],
    "//build_defs:metal_shader_validation": "off",
}
_NEUTRAL_PLATFORM_SETTINGS = {
    _DARWIN: _DARWIN_NEUTRAL,
    str(Label("//tools/ci:macos_ci")): _DARWIN_NEUTRAL,
    str(Label("//tools/ci:remote_macos_aarch64_gpu")): _DARWIN_NEUTRAL,
}

def unclassified_variant_outputs(outputs):
    """Returns the transition outputs that are not variant settings or platform options.

    Args:
      outputs: Transition output setting names.

    Returns:
      The unclassified outputs, in order.
    """
    return [
        output
        for output in outputs
        if output not in VARIANT_SETTINGS and output not in CARRIED_VARIANT_SETTINGS and
           output not in PLATFORM_OPTIONS
    ]

def _check_carried_settings():
    both = [setting for setting in CARRIED_VARIANT_SETTINGS if setting in VARIANT_SETTINGS]
    if both:
        fail("A variant setting is reset or carried over, not both: " + ", ".join(both))

_check_carried_settings()

def variant_transition(implementation, inputs, outputs):
    """Declares a transition that creates native product variants.

    Args:
      implementation: The transition implementation.
      inputs: Transition inputs.
      outputs: Transition outputs. Each must be in VARIANT_SETTINGS, CARRIED_VARIANT_SETTINGS or
        PLATFORM_OPTIONS.

    Returns:
      The transition.
    """
    unclassified = unclassified_variant_outputs(outputs)
    if unclassified:
        fail("Add each new variant setting to VARIANT_SETTINGS in build_defs/variant_settings.bzl " +
             "(CARRIED_VARIANT_SETTINGS if the neutral configuration keeps it, PLATFORM_OPTIONS " +
             "if it selects the platform): " + ", ".join(unclassified))
    return transition(implementation = implementation, inputs = inputs, outputs = outputs)

def _variant_neutral_impl(settings, _attr):
    result = dict(VARIANT_SETTINGS)
    result[_PLATFORMS] = settings[_PLATFORMS]
    platforms = settings[_PLATFORMS]
    if len(platforms) == 1:
        result.update(_NEUTRAL_PLATFORM_SETTINGS.get(str(platforms[0]), {}))
    return result

variant_neutral_transition = transition(
    implementation = _variant_neutral_impl,
    inputs = [_PLATFORMS],
    outputs = VARIANT_SETTINGS.keys() + [_PLATFORMS],
)

def _text_full_variant_neutral_impl(settings, _attr):
    result = dict(TEXT_FULL_VARIANT_SETTINGS)
    result[_PLATFORMS] = settings[_PLATFORMS]
    platforms = settings[_PLATFORMS]
    if len(platforms) == 1:
        result.update(_NEUTRAL_PLATFORM_SETTINGS.get(str(platforms[0]), {}))
    return result

text_full_variant_neutral_transition = transition(
    implementation = _text_full_variant_neutral_impl,
    inputs = [_PLATFORMS],
    outputs = TEXT_FULL_VARIANT_SETTINGS.keys() + [_PLATFORMS],
)
