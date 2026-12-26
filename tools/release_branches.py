"""The one place that says which releases were built on their own branch instead of main.

This is a closed table: an entry lets signing and the documentation site take that release, and no
other, from its branch. Every other release comes from main. Add an entry only with its own review.
"""

from __future__ import annotations

from types import MappingProxyType

MAIN = "main"
RELEASE_BRANCHES = MappingProxyType({"0.8.1": "release/v0.8.1"})


def source_branch(version: str) -> str:
    """The only branch whose runs may have built `version`."""
    return RELEASE_BRANCHES.get(version, MAIN)


def source_ref(version: str) -> str:
    """The only ref that the attestations of `version` may name."""
    return "refs/heads/" + source_branch(version)
