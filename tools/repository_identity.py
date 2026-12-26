#!/usr/bin/env python3
"""The one place that says which GitHub repository is Donner's.

GitHub keeps a repository's numeric ID when the repository is renamed, and gives every fork and
every other repository its own ID. Trust decisions therefore compare the ID. Names serve only as
addresses, and to check attestations, whose certificates keep the name of the signing day.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable, Mapping
import json
import os
from pathlib import Path
import subprocess
import sys

ID = 161747980
NAME = "jwmcglynn/donner-svg"
# Every name the repository has had, newest first.
NAMES = (NAME, "jwmcglynn/donner")
PAGES_ORIGIN = "https://jwmcglynn.github.io"
# The path of the documentation site under each name.
SITE_BASES = tuple("/" + name.split("/")[1] + "/" for name in NAMES)


def current_name(environ: Mapping[str, str] = os.environ) -> str:
    """The name GitHub Actions reports, if it is one of ours; otherwise the newest name."""
    name = environ.get("GITHUB_REPOSITORY")
    return name if name in NAMES else NAME


def site_base(environ: Mapping[str, str] = os.environ) -> str:
    """The path that GitHub Pages serves the documentation under."""
    return SITE_BASES[NAMES.index(current_name(environ))]


def is_donner(repository: object) -> bool:
    """Whether a `repository` object of the GitHub API is this repository."""
    return (isinstance(repository, dict) and type(repository.get("id")) is int
            and repository["id"] == ID)


def runs_in_donner(environ: Mapping[str, str] = os.environ) -> bool:
    """Whether the running workflow belongs to this repository."""
    return environ.get("GITHUB_REPOSITORY_ID") == str(ID)


def _require_certificates(output: str | bytes) -> None:
    """Require every verified attestation to come from this repository's ID."""
    try:
        certificates = [value["verificationResult"]["signature"]["certificate"]
                        for value in json.loads(output)]
        identifiers = {value.get("sourceRepositoryIdentifier") for value in certificates}
    except (ValueError, TypeError, KeyError, AttributeError):
        raise ValueError("gh returned no readable attestation certificate") from None
    if identifiers != {str(ID)}:
        raise ValueError("the attestation certificate names another repository ID")


def _gh(command: list[str]) -> bytes:
    return subprocess.run(command, check=True, stdout=subprocess.PIPE).stdout


def verify_attestation(path: Path, *, workflow: str, commit: str, ref: str,
                       bundle: Path | None = None,
                       execute: Callable[[list[str]], str | bytes] = _gh) -> str | bytes:
    """Require `workflow` of this repository to have attested `path`; return gh's JSON output.

    `gh attestation verify` compares names as text, and a certificate keeps the name that the
    repository had when it was signed. So each name gets gh's complete check, and the certificate
    must then carry the repository's ID. `execute` runs one command and raises when it fails.
    """
    current = current_name()
    failures = []
    for name in (current, *(other for other in NAMES if other != current)):
        command = ["gh", "attestation", "verify", str(path)]
        if bundle is not None:
            command += ["--bundle", str(bundle)]
        command += ["--repo", name, "--signer-workflow", f"{name}/{workflow}",
                    "--source-digest", commit, "--source-ref", ref,
                    "--deny-self-hosted-runners", "--format", "json"]
        try:
            output = execute(command)
        except (ValueError, OSError, subprocess.SubprocessError) as error:
            failures.append(str(error))
            continue
        _require_certificates(output)
        if failures:
            print(f"The attestation is valid under the repository's other name, {name}. "
                  "The failure reported before it is expected.", file=sys.stderr)
        return output
    raise ValueError("; ".join(dict.fromkeys(failures)))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="operation", required=True)
    verify = commands.add_parser("verify-attestation")
    verify.add_argument("path", type=Path)
    verify.add_argument("--workflow", required=True)
    verify.add_argument("--commit", required=True)
    verify.add_argument("--ref", required=True)
    args = parser.parse_args()
    verify_attestation(args.path, workflow=args.workflow, commit=args.commit, ref=args.ref)
    print("Verified the attestation of", args.path.name)


if __name__ == "__main__":
    main()
