"""Xcode identities shared by the remote platform and its Darwin transition."""

# The approved (version, build) pairs of tools/ci_macos_xcode.txt, in its preference order.
PINNED_XCODES = [
    ("27.1", "27A9275"),
    ("27.2", "27B52"),
]

def _ci_xcode(selected):
    """The approved `(version, build)` selected by a version, build or full-version alias."""
    for version, build in PINNED_XCODES:
        parts = version.split(".")
        dotted = ".".join(parts + ["0"] * (3 - len(parts)))
        if selected in (version, dotted, build, dotted + "." + build):
            return version, build
    fail("Unapproved remote Xcode: " + selected)

def ci_xcode_environment(selected):
    """The public side-by-side Xcode paths and identity for an approved selection."""
    version, build = _ci_xcode(selected)
    developer_dir = "/Applications/Xcode_" + version + ".app/Contents/Developer"
    return [
        "DEVELOPER_DIR=" + developer_dir,
        "SDKROOT=" + developer_dir + "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
        "DONNER_CI_XCODE_IDENTITY=" + version + "-" + build,
    ]
