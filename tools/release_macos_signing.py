#!/usr/bin/env python3
"""Create a notarized derivative of an exact retained preflight editor ZIP without publishing it."""

from __future__ import annotations

import argparse
import base64
from contextlib import contextmanager
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import sys
from typing import NamedTuple
import zipfile

from tools import release_branches
from tools import release_candidate
from tools import release_macos_editor as native
from tools import repository_identity

REPOSITORY = repository_identity.current_name()
ARCHIVE = native.ARCHIVE
PREFLIGHT_WORKFLOW = ".github/workflows/bcr_preflight.yml"


class Release(NamedTuple):
    ref: str  # The one ref this release's preflight, record and signing input come from.
    external_resources: bool  # False: the bundle must embed its resources, as v0.8 editors do.


# The releases that may be signed before publication. A later release needs its own reviewed entry.
RELEASES = {"v0.8.1": Release(release_branches.source_ref("0.8.1"), external_resources=False)}
SECRET_NAMES = ("MACOS_CERTIFICATE_BASE64", "MACOS_CERTIFICATE_PASSWORD", "APPLE_ID",
                "APPLE_APP_SPECIFIC_PASSWORD", "APPLE_TEAM_ID")


DIAGNOSTIC_PATH: Path | None = None
DIAGNOSTIC_LIMIT = 65536


def command_identity(args: tuple[str, ...]) -> tuple[str, str]:
    tool = Path(args[0]).name
    if tool not in {"security", "codesign", "xcrun", "spctl", "gh"}:
        return "platform-tool", "execute"
    operations = {"create-keychain", "set-keychain-settings", "unlock-keychain", "import",
                  "set-key-partition-list", "find-identity", "delete-keychain", "notarytool",
                  "stapler", "api", "attestation"}
    operation = args[1] if len(args) > 1 and args[1] in operations else "execute"
    if tool == "xcrun" and len(args) > 2 and args[2] in {
            "store-credentials", "submit", "wait", "log", "staple", "validate"}:
        operation += "-" + args[2]
    return tool, operation


def failure_reason(failure: Exception, output: bytes) -> str:
    if isinstance(failure, subprocess.TimeoutExpired):
        return "timeout"
    if isinstance(failure, OSError):
        return "tool-unavailable"
    reasons = ((b"mac verification failed", "pkcs12-password-or-data"),
               (b"user interaction is not allowed", "keychain-interaction-required"),
               (b"errsecinternalcomponent", "keychain-signing-failure"),
               (b"the specified item could not be found", "signing-item-not-found"),
               (b"no identity found", "signing-identity-not-found"),
               (b"timestamp service is not available", "timestamp-service-unavailable"),
               (b"unable to build chain", "certificate-chain-incomplete"),
               (b"sealed resource is missing or invalid", "sealed-resource-invalid"),
               (b"ticket not found", "notarization-ticket-unavailable"),
               (b"http 401", "authentication-rejected"),
               (b"http 403", "permission-rejected"),
               (b"could not resolve", "network-name-resolution"))
    return next((reason for token, reason in reasons if token in output.lower()), "unclassified")


def retain_failure(args: tuple[str, ...], failure: Exception) -> dict:
    chunks = [getattr(failure, name, None) or b"" for name in ("stdout", "stderr")]
    chunks = [part.encode("utf-8", errors="replace") if isinstance(part, str) else part for part in chunks]
    output = b"".join(part[:DIAGNOSTIC_LIMIT] for part in chunks)[:DIAGNOSTIC_LIMIT]
    tool, operation = command_identity(args)
    code = getattr(failure, "returncode", None)
    record = {"tool": tool, "operation": operation, "reason": failure_reason(failure, output),
              "exit_code": code if type(code) is int else None,
              "output_truncated": sum(len(part) for part in chunks) > DIAGNOSTIC_LIMIT}
    print("Editor signing command failure: " + json.dumps(record), file=sys.stderr)
    if DIAGNOSTIC_PATH is not None:
        DIAGNOSTIC_PATH.parent.mkdir(parents=True, exist_ok=True)
        prior = json.loads(DIAGNOSTIC_PATH.read_text()) if DIAGNOSTIC_PATH.exists() else []
        DIAGNOSTIC_PATH.write_text(json.dumps((prior + [record])[-32:], indent=2) + "\n")
    return record


def run(*args: str, timeout: int = 120, with_stderr: bool = True) -> str:
    """Run a platform tool without echoing credential-bearing arguments on failure."""
    try:
        result = subprocess.run(args, check=True, capture_output=True, timeout=timeout)
    except (OSError, subprocess.SubprocessError) as failure:
        diagnostic = retain_failure(args, failure)
        raise ValueError("signing command failed: " + diagnostic["tool"] + ": " + diagnostic["reason"]) from None
    if len(result.stdout) + len(result.stderr) > native.MAX_CONTROL_BYTES:
        raise ValueError("signing platform command output exceeds its limit")
    return (result.stdout + (result.stderr if with_stderr else b"")).decode("utf-8")


def api(path: str) -> dict:
    value = json.loads(run("gh", "api", "repos/" + REPOSITORY + "/" + path))
    if not isinstance(value, dict):
        raise ValueError("GitHub metadata is not an object")
    return value


@dataclass(frozen=True)
class Selection:
    """The one retained preflight editor ZIP that a maintainer chose to sign."""

    tag: str
    commit: str
    run_id: int
    attempt: int
    digest: str

    def __post_init__(self):
        if self.tag not in RELEASES:
            raise ValueError("release tag is not in the signing allowlist")
        if not re.fullmatch(r"[0-9a-f]{40}", self.commit):
            raise ValueError("a full release source commit is required")
        if any(type(value) is not int or value <= 0 for value in (self.run_id, self.attempt)):
            raise ValueError("a preflight run ID and attempt are required")
        if not re.fullmatch(r"[0-9a-f]{64}", self.digest):
            raise ValueError("the expected original ZIP SHA-256 is required")

    @property
    def ref(self) -> str:
        return RELEASES[self.tag].ref

    @property
    def build_info(self) -> bytes:
        return f"{self.tag[1:]}\n{self.commit}\n".encode()


def successful_run(run_id: int, attempt: int, workflow: str, branch: str, label: str) -> dict:
    """Return one successful, manually dispatched attempt of `workflow` on `branch`."""
    run = api(f"actions/runs/{run_id}/attempts/{attempt}")
    if (run.get("id") != run_id or run.get("run_attempt") != attempt or run.get("path") != workflow
            or run.get("event") != "workflow_dispatch" or run.get("status") != "completed"
            or run.get("conclusion") != "success" or run.get("head_branch") != branch
            or not repository_identity.is_donner(run.get("repository"))):
        raise ValueError(f"the named run is not a successful {label} attempt")
    return run


def fetch_artifact(run: dict, name: str, names: set[str], archive: Path, output: Path) -> tuple[int, dict]:
    """Extract the run's one artifact with exactly these files; return its ID and file digests."""
    listing = api(f"actions/runs/{run['id']}/artifacts?per_page=100&name={name}")
    matches = [item for item in listing.get("artifacts", []) if item.get("name") == name
               and item.get("expired") is False and type(item.get("id")) is int
               and item.get("workflow_run", {}).get("id") == run["id"]
               and item["workflow_run"].get("head_sha") == run["head_sha"]]
    if len(matches) != 1:
        raise ValueError(f"the run must retain exactly one {name} artifact")
    release_candidate._download_checked(
        matches[0]["id"], release_candidate._artifact_digest(matches[0], name), archive,
        release_candidate._download_artifact, name)
    files = release_candidate._zip_inventory(archive)
    if set(files) != names:
        raise ValueError(f"the {name} artifact file set differs from its contract")
    release_candidate._extract_verified(archive, files, output)
    return matches[0]["id"], files


def check_sidecar(directory: Path, digest: str) -> None:
    if (directory / (ARCHIVE + ".sha256")).read_bytes() != f"{digest}  {ARCHIVE}\n".encode():
        raise ValueError("the checksum file does not match the ZIP")


def fetch(work: Path, selection: Selection) -> tuple[int, str]:
    """Download the attested preflight package to `work/original`; return its ID and attestation."""
    if work.exists():
        raise ValueError("signing work directory must be new")
    work.mkdir(parents=True)
    original = work / "original"
    preflight = successful_run(selection.run_id, selection.attempt, PREFLIGHT_WORKFLOW,
                               selection.ref.removeprefix("refs/heads/"), "preflight")
    if preflight.get("head_sha") != selection.commit:
        raise ValueError("the preflight attempt built another commit")
    artifact_id, files = fetch_artifact(
        preflight, f"donner-editor-darwin-arm64-{selection.commit}-{selection.attempt}",
        set(native.NAMES), work / "package.zip", original)
    if files[ARCHIVE] != selection.digest:
        raise ValueError("the retained ZIP does not match the approved digest")
    check_sidecar(original, selection.digest)
    attestation = repository_identity.verify_attestation(
        original / ARCHIVE, workflow=PREFLIGHT_WORKFLOW, commit=selection.commit,
        ref=selection.ref, execute=lambda command: run(*command, with_stderr=False))
    return artifact_id, attestation


def inspect(archive: Path, tag: str) -> dict:
    """Return the ZIP's checked inventory, whose bundle layout must be the one `tag` shipped."""
    return native.inspect_archive(archive, external_resources=RELEASES[tag].external_resources)


def extract(archive: Path, destination: Path, tag: str) -> dict:
    files = inspect(archive, tag)
    destination.mkdir()
    with zipfile.ZipFile(archive) as source:
        for name, record in files.items():
            target = destination / name
            target.parent.mkdir(parents=True, exist_ok=True)
            with source.open(name) as reader, target.open("xb") as writer:
                shutil.copyfileobj(reader, writer, length=1024 * 1024)
            target.chmod(record["mode"])
    return files


def prepare(work: Path, selection: Selection) -> None:
    artifact_id, attestation = fetch(work, selection)
    original = work / "original"
    (original / "attestation.json").write_text(attestation)
    files = extract(original / ARCHIVE, work / "bundle", selection.tag)
    native._check_embedded_build_info(original / ARCHIVE, selection.build_info)
    native.validate_native(work / "bundle" / native.BUNDLE)
    receipt = {"schema": 2, "repository": REPOSITORY, "tag": selection.tag,
               "source_commit": selection.commit, "source_ref": selection.ref,
               "preflight": {"run_id": selection.run_id, "attempt": selection.attempt,
                             "artifact_id": artifact_id},
               "original_sha256": selection.digest,
               "original_files": files, "workflow_commit": os.environ["GITHUB_SHA"],
               "run_id": os.environ["GITHUB_RUN_ID"],
               "run_attempt": os.environ["GITHUB_RUN_ATTEMPT"]}
    (original / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")


def check_receipt(receipt: dict, selection: Selection) -> None:
    """Require the receipt of a derivative of exactly the selected original."""
    preflight = receipt.get("preflight", {})
    if ((receipt.get("tag"), receipt.get("source_commit"), receipt.get("source_ref"),
         preflight.get("run_id"), preflight.get("attempt"), receipt.get("original_sha256"))
            != (selection.tag, selection.commit, selection.ref, selection.run_id, selection.attempt,
                selection.digest)):
        raise ValueError("the signing receipt names another original")
    if receipt.get("archive_sha256") == selection.digest:
        raise ValueError("the unsigned original cannot stand in for the signed ZIP")


def check_signature(text: str, team: str) -> None:
    lines = text.splitlines()
    if ("TeamIdentifier=" + team not in lines
            or "Authority=Developer ID Certification Authority" not in lines
            or "Authority=Apple Root CA" not in lines
            or not any(line.startswith("Authority=Developer ID Application:") for line in lines)
            or not any("flags=" in line and "runtime" in line for line in lines)
            or not any(line.startswith("Timestamp=") for line in lines)
            or "Signature=adhoc" in lines):
        raise ValueError("signed image lacks the expected Developer ID, timestamp or hardened runtime")


def verify_signed(app: Path, team: str, *, notarized: bool) -> None:
    run("/usr/bin/codesign", "--verify", "--deep", "--strict", str(app))
    images = [app, *sorted((app / "Contents/Frameworks").glob("*.dylib"))]
    for image in images:
        check_signature(run("/usr/bin/codesign", "--display", "--verbose=4", str(image)), team)
    if notarized:
        run("/usr/bin/xcrun", "stapler", "validate", str(app))
        assessment = run("/usr/sbin/spctl", "--assess", "--type", "execute", "--verbose=4", str(app))
        if "source=Notarized Developer ID" not in assessment:
            raise ValueError("Gatekeeper did not accept a notarized Developer ID app")


def signing_identity(text: str, team: str) -> str:
    pattern = r'\s*\d+\) ([0-9A-F]{40}) "Developer ID Application: [^"\n]+ \(' + team + r'\)"'
    matches = re.findall(pattern, text)
    if len(matches) != 1:
        raise ValueError("temporary keychain must contain exactly one valid Developer ID identity")
    return matches[0]


@contextmanager
def signing_keychain(work: Path):
    private = work / "private"
    private.mkdir(mode=0o700)
    keychain = private / "signing.keychain-db"
    certificate = private / "identity.p12"
    password = secrets.token_hex(32)
    try:
        certificate.write_bytes(base64.b64decode("".join(os.environ[SECRET_NAMES[0]].split()), validate=True))
        certificate.chmod(0o600)
        run("/usr/bin/security", "create-keychain", "-p", password, str(keychain))
        run("/usr/bin/security", "set-keychain-settings", "-lut", "3600", str(keychain))
        run("/usr/bin/security", "unlock-keychain", "-p", password, str(keychain))
        run("/usr/bin/security", "import", str(certificate), "-k", str(keychain),
            "-P", os.environ[SECRET_NAMES[1]], "-T", "/usr/bin/codesign")
        run("/usr/bin/security", "set-key-partition-list", "-S", "apple-tool:,apple:",
            "-s", "-k", password, str(keychain))
        yield keychain
    finally:
        try:
            if keychain.exists():
                run("/usr/bin/security", "delete-keychain", str(keychain))
        finally:
            if certificate.exists():
                certificate.unlink()
            for name in SECRET_NAMES:
                os.environ.pop(name, None)


def notary_log_summary(raw: str) -> dict:
    value = json.loads(raw)
    if not isinstance(value, dict):
        raise ValueError("invalid Apple notarization log")
    issues = value.get("issues") or []
    if not isinstance(issues, list) or len(issues) > 100:
        raise ValueError("Apple notarization issues exceed the bounded log contract")
    records = []
    for issue in issues:
        if not isinstance(issue, dict):
            raise ValueError("invalid Apple notarization issue")
        message = str(issue.get("message", ""))[:2048]
        for name in SECRET_NAMES:
            secret = os.environ.get(name)
            if secret:
                message = message.replace(secret, "[redacted]")
        records.append({"severity": str(issue.get("severity", ""))[:32], "message": message})
    return {"issues": records}


def wait_notarization(work: Path, keychain: Path, request_id: str) -> dict:
    args = ["/usr/bin/xcrun", "notarytool", "wait", request_id,
            "--keychain-profile", "donner-notarization", "--keychain", str(keychain),
            "--timeout", "20m", "--output-format", "json"]
    status = {"id": request_id, "status": "Unknown"}
    try:
        result = subprocess.run(args, check=False, capture_output=True, timeout=1260)
        if len(result.stdout) <= native.MAX_CONTROL_BYTES:
            value = json.loads(result.stdout)
            if isinstance(value, dict) and value.get("status") in ("Accepted", "Invalid", "In Progress", "Rejected"):
                status["status"] = value["status"]
    except (OSError, subprocess.SubprocessError, ValueError):
        pass
    (work / "notary-status.json").write_text(json.dumps(status) + "\n")
    if status["status"] in ("Accepted", "Invalid", "Rejected"):
        log = run("/usr/bin/xcrun", "notarytool", "log", request_id,
                  "--keychain-profile", "donner-notarization", "--keychain", str(keychain))
        (work / "notary-log.json").write_text(json.dumps(notary_log_summary(log), indent=2) + "\n")
    if status["status"] != "Accepted":
        raise ValueError("Apple did not accept the submission; retained request ID permits recovery")
    return status


def notarize(work: Path, app: Path, keychain: Path) -> dict:
    submission = work / "submission.zip"
    native._write_zip(app, work / "bundle/LICENSE", work / "bundle/NOTICE.txt", submission)
    run("/usr/bin/xcrun", "notarytool", "store-credentials", "donner-notarization",
        "--keychain", str(keychain), "--apple-id", os.environ["APPLE_ID"],
        "--team-id", os.environ["APPLE_TEAM_ID"],
        "--password", os.environ["APPLE_APP_SPECIFIC_PASSWORD"])
    result = json.loads(run("/usr/bin/xcrun", "notarytool", "submit", str(submission),
                            "--keychain-profile", "donner-notarization", "--keychain", str(keychain),
                            "--output-format", "json", timeout=300))
    request_id = result.get("id", "")
    if not re.fullmatch(r"[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}", request_id):
        raise ValueError("Apple returned an invalid notarization request identity")
    status = {"id": request_id, "status": "Submitted",
              "submission_sha256": native.release_cli.digest(submission)}
    (work / "notary-submission.json").write_text(json.dumps(status) + "\n")
    status.update(wait_notarization(work, keychain, request_id))
    run("/usr/bin/xcrun", "stapler", "staple", str(app), timeout=180)
    return status


def check_resources(original: dict, final: dict) -> None:
    prefix = native.BUNDLE + "/Contents/"
    mutable = {prefix + "MacOS/Donner", prefix + "_CodeSignature/CodeResources",
               prefix + "CodeResources"}
    mutable.update(name for name in original if name.startswith(prefix + "Frameworks/")
                   and name.endswith(".dylib"))
    if set(final) - set(original) - {prefix + "CodeResources"} or set(original) - set(final):
        raise ValueError("signing changed the bundle file inventory")
    for name, record in original.items():
        if final[name]["mode"] != record["mode"]:
            raise ValueError("signing changed a retained executable mode")
        if name not in mutable and final.get(name) != record:
            raise ValueError("signing changed an application resource or license")


def sign(work: Path) -> None:
    if any(not os.environ.get(name) for name in SECRET_NAMES):
        raise ValueError("all signing environment secrets must be configured")
    team = os.environ["APPLE_TEAM_ID"]
    if not re.fullmatch(r"[A-Z0-9]{10}", team):
        raise ValueError("invalid Apple team identifier")
    receipt = json.loads((work / "original/receipt.json").read_text())
    app = work / "bundle" / native.BUNDLE
    with signing_keychain(work) as keychain:
        identity = signing_identity(run("/usr/bin/security", "find-identity", "-v", "-p",
                                        "codesigning", str(keychain)), team)
        for image in [*sorted((app / "Contents/Frameworks").glob("*.dylib")), app]:
            run("/usr/bin/codesign", "--force", "--sign", identity, "--keychain", str(keychain),
                "--options", "runtime", "--timestamp", str(image))
        verify_signed(app, team, notarized=False)
        receipt["notarization"] = notarize(work, app, keychain)
    finish(work, receipt, team, identity)


def finish(work: Path, receipt: dict, team: str, identity: str) -> None:
    output = work / "signed"
    output.mkdir()
    app = work / "bundle" / native.BUNDLE
    native._write_zip(app, work / "bundle/LICENSE", work / "bundle/NOTICE.txt", output / ARCHIVE)
    files = extract(output / ARCHIVE, work / "roundtrip", receipt["tag"])
    check_resources(receipt["original_files"], files)
    restored = work / "roundtrip" / native.BUNDLE
    verify_signed(restored, team, notarized=True)
    checksum = native.release_cli.digest(output / ARCHIVE)
    (output / (ARCHIVE + ".sha256")).write_text(f"{checksum}  {ARCHIVE}\n")
    receipt.update({"team_id": team, "signing_identity_sha1": identity, "files": files,
                    "archive_sha256": checksum, "archive_size": (output / ARCHIVE).stat().st_size,
                    "checks": {"signature": "Developer ID", "hardened_runtime": True,
                               "timestamp": True, "stapled_roundtrip": True,
                               "gatekeeper": "Notarized Developer ID"}})
    (output / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")


def verify_artifact(work: Path, selection: Selection) -> None:
    """Exercise signed bytes only on a separate runner without signing or attestation access."""
    archive, receipt_path = work / ARCHIVE, work / "receipt.json"
    receipt_digest = native.release_cli.digest(receipt_path)
    checksum_path = work / (ARCHIVE + ".sha256")
    checksum_digest = native.release_cli.digest(checksum_path)
    receipt = json.loads(receipt_path.read_text())
    digest = native.release_cli.digest(archive)
    if digest != receipt["archive_sha256"]:
        raise ValueError("signed artifact does not match its derivation receipt")
    check_receipt(receipt, selection)
    check_sidecar(work, digest)
    files = extract(archive, work / "verified-bundle", selection.tag)
    if files != receipt["files"]:
        raise ValueError("signed archive inventory differs from receipt")
    check_resources(receipt["original_files"], files)
    app = work / "verified-bundle" / native.BUNDLE
    verify_signed(app, receipt["team_id"], notarized=True)
    native._check_embedded_build_info(archive, selection.build_info)
    native._check_entrypoint(app, environment={"PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
                                             "HOME": str(work / "verified-bundle"),
                                             "TMPDIR": str(work / "verified-bundle")})
    if (native.release_cli.digest(archive) != digest
            or native.release_cli.digest(receipt_path) != receipt_digest
            or native.release_cli.digest(checksum_path) != checksum_digest):
        raise ValueError("artifact changed during executable verification")
    proof = {"archive_sha256": digest, "receipt_sha256": receipt_digest,
             "checksum_sha256": checksum_digest, "entrypoint": True}
    (work / "verification.json").write_text(json.dumps(proof, indent=2) + "\n")


def check_verification(work: Path) -> None:
    proof = json.loads((work / "verification.json").read_text())
    expected = {"archive_sha256": native.release_cli.digest(work / ARCHIVE),
                "receipt_sha256": native.release_cli.digest(work / "receipt.json"),
                "checksum_sha256": native.release_cli.digest(work / (ARCHIVE + ".sha256")),
                "entrypoint": True}
    if proof != expected:
        raise ValueError("verification evidence does not bind the artifacts being attested")


def main() -> None:
    global DIAGNOSTIC_PATH
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("fetch", "prepare", "sign", "verify",
                                                "check-verification"))
    parser.add_argument("--work", type=Path, required=True)
    for name in ("tag", "commit", "preflight-run", "zip-sha256"):
        parser.add_argument("--" + name, default="")
    args = parser.parse_args()
    work = args.work.resolve()
    if args.operation in ("fetch", "prepare", "verify"):
        run_id, attempt = release_candidate._run_reference(args.preflight_run, "preflight run")
        selection = Selection(args.tag, args.commit, run_id, attempt, args.zip_sha256)
    DIAGNOSTIC_PATH = work / "signing-errors.json"
    if args.operation == "fetch":
        fetch(work, selection)
    elif args.operation == "prepare":
        prepare(work, selection)
    elif args.operation == "sign":
        sign(work)
    elif args.operation == "verify":
        verify_artifact(work, selection)
    else:
        check_verification(work)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, subprocess.SubprocessError) as error:
        # Only `sign` holds secrets, so every other operation may name the check that failed.
        reason = f" ({error})" if isinstance(error, ValueError) and "sign" not in sys.argv[1:2] else ""
        raise SystemExit("Editor signing failed; inspect retained validation and notarization "
                         "evidence." + reason) from None
