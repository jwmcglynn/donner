#!/usr/bin/env python3
"""Publish one release whose macOS editor ZIP was signed before publication.

`verify` holds no write access. It runs every check that the Release workflow runs, with the
release commit's own tools, and then swaps in the attested signed ZIP. `publish` runs only this
branch's code. It builds a complete draft and makes it public last, so any failure before that
leaves a draft or nothing.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

from tools import bcr_release
from tools import release_artifact_publisher
from tools import release_candidate
from tools import release_macos_editor as native
from tools import release_macos_signing as signing

REPOSITORY = signing.REPOSITORY
SIGNING_WORKFLOW = ".github/workflows/sign_macos_release.yml"
SIGNED_FILES = {signing.ARCHIVE, signing.ARCHIVE + ".sha256", "receipt.json", "verification.json"}


def payloads(version: str) -> dict[str, str]:
    """The published file of each release role; every one has a `.sha256` file beside it."""
    return {"source": f"donner-{version}.tar.gz", "cli-linux": "donner-svg_linux_x86_64",
            "cli-macos": "donner-svg_darwin_arm64", "editor-macos": signing.ARCHIVE}


def asset_names(version: str) -> set[str]:
    return {name + suffix for name in payloads(version).values() for suffix in ("", ".sha256")}


def compose_body(text: str, record: tuple[str, str, str]) -> str:
    """Return the reviewed release text with the one record line that this workflow adds."""
    text = text.replace("\r\n", "\n").strip()
    if "\n" not in text or "\0" in text:
        raise ValueError("the release text is empty, one line only, or not text")
    if re.search(r"<[A-Z][A-Z ]*>", text):
        raise ValueError("the release text still has a placeholder")
    if re.search(r"release-candidate-", text, re.IGNORECASE):
        raise ValueError("the release text must not name a candidate; the workflow adds that line")
    if re.search(r"\bad[\s\u2010-\u2015-]*hoc\b", text, re.IGNORECASE):
        raise ValueError("the release text describes the unsigned editor")
    body = f"{text}\n\nRelease-Candidate-Record: {record[0]}/{record[1]} sha256:{record[2]}\n"
    if bcr_release.candidate_ref(body) != tuple(record):
        raise ValueError("the release body does not name the approved record")
    return body


def github(path: str, *, method: str = "GET", body: dict | None = None, pages: bool = False):
    command = ["gh", "api", "--method", method, f"repos/{REPOSITORY}/{path}"]
    if body is not None:
        command += ["--input", "-"]
    if pages:
        command += ["--paginate", "--slurp"]
    result = subprocess.run(command, check=True, stdout=subprocess.PIPE, text=True,
                            input=None if body is None else json.dumps(body))
    return json.loads(result.stdout)


def attest(path: Path, workflow: str, commit: str, ref: str) -> None:
    subprocess.run(["gh", "attestation", "verify", str(path), "--repo", REPOSITORY,
                    "--signer-workflow", f"{REPOSITORY}/.github/workflows/{workflow}",
                    "--source-digest", commit, "--source-ref", ref, "--deny-self-hosted-runners"],
                   check=True, stdout=subprocess.DEVNULL)


def release_tool(root: Path, module: str, *args: str) -> None:
    subprocess.run([sys.executable, "-B", "-m", "tools." + module, *args], cwd=root, check=True)


def head_commit(root: Path) -> str:
    return subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()


def signed_package(directory: Path, selection: signing.Selection, original: Path,
                   signing_run: tuple[int, int], digest: str) -> Path:
    """Fetch one signing attempt's package, which must derive from the recorded original ZIP."""
    run_id, attempt = signing_run
    run = signing.successful_run(run_id, attempt, SIGNING_WORKFLOW, "main", "signing")
    _, files = signing.fetch_artifact(run, f"signed-editor-{run_id}-{attempt}", SIGNED_FILES,
                                      directory.with_suffix(".zip"), directory)
    if files[signing.ARCHIVE] != digest:
        raise ValueError("the signed ZIP does not match the approved digest")
    for name in sorted(SIGNED_FILES):
        attest(directory / name, "sign_macos_release.yml", run["head_sha"], "refs/heads/main")
    signing.check_verification(directory)
    signing.check_sidecar(directory, digest)
    receipt = json.loads((directory / "receipt.json").read_text())
    signing.check_receipt(receipt, selection)
    if ((receipt.get("archive_sha256"), receipt.get("run_id"), receipt.get("run_attempt"),
         receipt.get("workflow_commit")) != (digest, str(run_id), str(attempt), run["head_sha"])):
        raise ValueError("the signing receipt describes another signing result")
    if (signing.inspect(original, selection.tag) != receipt.get("original_files")
            or signing.inspect(directory / signing.ARCHIVE, selection.tag) != receipt.get("files")):
        raise ValueError("the signing receipt lists other files than the two ZIPs")
    signing.check_resources(receipt["original_files"], receipt["files"])
    return directory


def run_release_checks(root: Path, work: Path, tag: str, commit: str, record: tuple[str, str, str]) -> dict:
    """Run the Release workflow's checks; stage its files in `work/release` and return the artifacts."""
    ref, selected = signing.RELEASES[tag].ref, work / "selected"
    release_tool(root, "bcr_release", "select-record", "--commit", commit, "--tag", tag,
                 "--release-body-file", str(work / "body.md"), "--github-output", str(selected))
    artifact_id = dict(line.split("=", 1) for line in selected.read_text().splitlines())["artifact_id"]
    staged = work / "release"
    release_tool(root, "release_candidate", "release", "--source-root", ".",
                 "--record-run-id", record[0], "--record-attempt", record[1],
                 "--record-artifact-id", artifact_id, "--record-sha256", record[2],
                 "--work", str(work / "candidate"), "--output", str(staged))
    record_file = work / "candidate/record/candidate.json"
    attest(record_file, "release_candidate.yml", commit, ref)
    artifacts = release_candidate.load_record(record_file.read_bytes(), record[2])["artifacts"]
    editor = artifacts["editor-macos"]
    identity = ("--commit", commit, "--run-id", str(editor["run_id"]), "--attempt", str(editor["attempt"]))
    release_tool(root, "bcr_source", "verify", "--artifacts", str(staged / "source"), *identity)
    release_tool(root, "release_cli", "verify-release", "--release", str(staged), *identity)
    release_tool(root, "release_macos_editor", "verify", "--artifacts", str(staged / "editor-macos"),
                 *identity)
    for role, name in payloads(tag[1:]).items():
        for suffix in ("",) if role == "source" else ("", ".bazel.lock", ".NOTICE.txt"):
            attest(staged / role / (name + suffix), "bcr_preflight.yml", commit, ref)
    return artifacts


def verify(root: Path, work: Path, tag: str, commit: str, record: tuple[str, str, str],
           signing_run: tuple[int, int], signed_sha256: str, text: str) -> dict[str, str]:
    """Stage the eight verified files in `work/assets` and return their digests."""
    if tag not in signing.RELEASES:
        raise ValueError("release tag is not in the signing allowlist")
    # Before any code of the release checkout runs.
    if head_commit(root) != commit:
        raise ValueError("the release tag does not name the approved commit")
    work.mkdir(parents=True)
    (work / "body.md").write_text(compose_body(text, record), encoding="utf-8")
    artifacts = run_release_checks(root, work, tag, commit, record)
    staged, editor = work / "release", artifacts["editor-macos"]
    selection = signing.Selection(tag, commit, editor["run_id"], editor["attempt"],
                                  editor["files"][signing.ARCHIVE])
    signed = signed_package(work / "signed", selection, staged / "editor-macos" / signing.ARCHIVE,
                            signing_run, signed_sha256)
    assets = work / "assets"
    assets.mkdir()
    manifest = {}
    for role, name in payloads(tag[1:]).items():
        source = signed if role == "editor-macos" else staged / role
        for item in (name, name + ".sha256"):
            shutil.copyfile(source / item, assets / item)
            manifest[item] = native.release_cli.digest(assets / item)
            if role != "editor-macos" and manifest[item] != artifacts[role]["files"][item]:
                raise ValueError(f"{item} differs from the candidate record")
    return manifest


def check_assets(release: dict, manifest: dict[str, str]) -> None:
    found = sorted((str(item.get("name")), str(item.get("state")), str(item.get("digest")))
                   for item in release.get("assets", []))
    if found != sorted((name, "uploaded", "sha256:" + digest) for name, digest in manifest.items()):
        raise ValueError("the release does not hold exactly the eight verified assets")


def check_no_release_run(tag: str, commit: str, attempts: int = 6) -> None:
    """Fail if publication started the tag's own Release workflow, which knows only the unsigned ZIP."""
    for attempt in range(attempts):
        if attempt:
            time.sleep(10)
        runs = github("actions/workflows/release.yml/runs?event=release&per_page=100")["workflow_runs"]
        if any(run.get("head_branch") == tag or run.get("head_sha") == commit for run in runs):
            raise ValueError("the release is public, but the Release workflow started for its tag")


def check_files(tag: str, files: Path, manifest: dict[str, str], signed_sha256: str) -> None:
    """Require the eight files that `verify` reported, with the approved signed editor."""
    if set(manifest) != asset_names(tag[1:]) or {path.name for path in files.iterdir()} != set(manifest):
        raise ValueError("publication needs exactly the eight release files")
    if any(native.release_cli.digest(files / name) != digest for name, digest in manifest.items()):
        raise ValueError("a local file differs from its verified digest")
    # `verify` ran the release commit's tools beside its results, so check the approved ZIP again.
    if manifest[signing.ARCHIVE] != signed_sha256:
        raise ValueError("the editor ZIP is not the approved signed one")
    signing.check_sidecar(files, signed_sha256)


def check_draft(stored: dict, tag: str, manifest: dict[str, str], body: str) -> None:
    check_assets(stored, manifest)
    if (stored.get("draft") is not True or stored.get("tag_name") != tag
            or bcr_release.candidate_ref(stored.get("body") or "") != bcr_release.candidate_ref(body)):
        raise ValueError("the stored draft differs from the requested release")


def publish(tag: str, commit: str, files: Path, manifest: dict[str, str], signed_sha256: str,
            body: str) -> None:
    check_files(tag, files, manifest, signed_sha256)
    release_artifact_publisher.verify_remote_tag(tag, commit)
    if any(item.get("tag_name") == tag for page in github("releases?per_page=100", pages=True)
           for item in page):
        raise ValueError("a release or draft for this tag already exists; inspect it first")
    # Never send `target_commitish`. GitHub ignores it for an existing tag, but refuses the run's
    # own token when it names a commit whose workflow files differ from the default branch.
    draft = github("releases", method="POST", body={
        "tag_name": tag, "name": f"Donner SVG {tag}", "body": body, "draft": True, "prerelease": False})
    endpoint = f"releases/{draft['id']}"
    print(f"Created draft release {draft['id']}", flush=True)
    release_artifact_publisher.Publisher(REPOSITORY, str(draft["id"]), draft["upload_url"]).publish(
        # The editor first: a draft that holds the signed ZIP can never receive the unsigned one.
        [files / name for name in sorted(manifest, key=lambda name: (name != signing.ARCHIVE, name))])
    check_draft(github(endpoint), tag, manifest, body)
    release_artifact_publisher.verify_remote_tag(tag, commit)
    github(endpoint, method="PATCH", body={"draft": False, "make_latest": "true"})
    check_no_release_run(tag, commit)
    public = github(f"releases/tags/{tag}")
    check_assets(public, manifest)
    if public.get("id") != draft["id"] or public.get("draft") is not False:
        raise ValueError("the public release is not the verified draft")
    release_artifact_publisher.verify_remote_tag(tag, commit)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("verify", "publish"))
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--release-root", type=Path)
    args = parser.parse_args()
    environment = os.environ
    record = (*map(str, release_candidate._run_reference(environment["RECORD_RUN"], "record run")),
              environment["RECORD_SHA256"])
    text = environment["RELEASE_TEXT"]
    tag, commit = environment["RELEASE_TAG"], environment["RELEASE_COMMIT"]
    if args.operation == "verify":
        manifest = verify(args.release_root.resolve(), args.work.resolve(), tag, commit, record,
                          release_candidate._run_reference(environment["SIGNING_RUN"], "signing run"),
                          environment["SIGNED_ZIP_SHA256"], text)
        with open(environment["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
            output.write(f"manifest={json.dumps(manifest, sort_keys=True)}\n")
        print(json.dumps(manifest, indent=2, sort_keys=True))
    else:
        publish(tag, commit, args.work.resolve(),
                json.loads(environment["ASSET_MANIFEST"]), environment["SIGNED_ZIP_SHA256"],
                compose_body(text, record))


if __name__ == "__main__":
    main()
