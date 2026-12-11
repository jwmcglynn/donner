"""Example-only dav1d release with the Bazel Central Registry build definitions."""

load("@bazel_tools//tools/build_defs/repo:http.bzl", "http_archive")

def _dav1d_impl(_ctx):
    # The Debian pool URL in the BCR entry expires when Debian drops that source version.
    overlay = "https://bcr.bazel.build/modules/dav1d/1.5.4/overlay/"
    files = {
        "BUILD.bazel": "sha256-15jN7ahE5VTrkOWV2mRf6NInzv9Lmu8APYhj6pdrKxE=",
        "config.h": "sha256-PqzIhCLB5uyZtbzBYBARLBzMdb2epTm6pxSsY+SvZ0M=",
        "include/vcs_version.h": "sha256-qiZpUPiYHIQl6YskSudw3H8algUCLxaRYYOie3q0ASg=",
        "tests/decoder_test.c": "sha256-xvF1D3sgzGzDBfcJQiU4tgL8sLwCPMbG/pLfYqOvNLw=",
    }
    http_archive(
        name = "dav1d",
        integrity = "sha256-aGYWt8aeuI1ERZORqyXKwTtmR6OyiINcV4TnHBUUpcU=",
        remote_file_integrity = files,
        remote_file_urls = {path: [overlay + path] for path in files},
        strip_prefix = "dav1d-1.5.4",
        urls = ["https://download.videolan.org/pub/videolan/dav1d/1.5.4/dav1d-1.5.4.tar.xz"],
    )

dav1d_deps = module_extension(implementation = _dav1d_impl)
