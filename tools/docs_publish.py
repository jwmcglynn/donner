"""Select, retain and promote an approved complete documentation composition."""
from __future__ import annotations

import argparse
import base64
import datetime
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
import zlib

from tools import bcr_source
from tools import docs_site as site
from tools import docs_store as store
from tools import pages_artifact
from tools import release_branches
from tools import release_candidate as candidate
from tools import repository_identity
from tools.ci import github_rate_limit

WORKFLOW = ".github/workflows/deploy_docs.yaml"
SITE_URL = repository_identity.PAGES_ORIGIN + repository_identity.site_base()
# GitHub Pages CDN caches responses with Cache-Control: max-age=600; wait past one full TTL
# window so back-to-back main publications do not time out behind a warm edge cache.
LIVE_PROPAGATION_SECONDS = 660
LIVE_PROPAGATION_ATTEMPTS = 132
SITE_READ_ATTEMPTS = 3
SITE_READ_BACKOFF_SECONDS = 1.0
TERMINAL_FAILED_DEPLOYMENT_STATES = frozenset({
    "deployment_failed", "deployment_content_failed", "deployment_cancelled", "deployment_lost",
})
PUBLICATION_EVIDENCE_SCHEMA = 1
# GitHub Pages ends any deployment that takes longer than ten minutes. A request from a run that
# finished this long ago (144 times that limit) can no longer cut over, whatever its retained
# evidence says.
PAGES_REQUEST_WINDOW_SECONDS = 24 * 60 * 60


class _RequestWindowOpen(ValueError):
    """The bounded Pages request window of a pending run has not closed yet."""

    def __init__(self, closes: str):
        super().__init__("pending Pages request window is still open")
        self.closes = closes


class _PendingEvidenceAbsent(ValueError):
    """A complete artifact listing holds no unexpired evidence artifact for an attempt."""


class PendingRecoveryBlocked(ValueError):
    """A pending Pages request whose terminality is not positively proven."""

    # Whether the attempt's retained evidence is known in full: "fetched" when every file of its
    # artifact was verified and extracted, "absent" when GitHub's complete listing holds no
    # unexpired artifact for it, otherwise None (unknown).
    evidence: str | None = None

    def __init__(self, message: str, *, reason: str, attempt: int | None,
                 deployment_id: str | None = None, pages_status: str | None = None):
        super().__init__(message)
        self.reason = reason
        self.attempt = attempt
        self.deployment_id = deployment_id
        self.pages_status = pages_status


def _write_control(path: Path, value: dict) -> None:
    """Atomically persists one bounded control record before a following side effect."""
    data = site.canonical(value)
    site.require(len(data) <= store.MAX_CONTROL, "publication evidence is oversized")
    temporary = path.with_name(path.name + ".next")
    with temporary.open("xb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())
    os.replace(temporary, path)
    directory = os.open(path.parent, os.O_RDONLY)
    try:
        os.fsync(directory)
    finally:
        os.close(directory)


def _gh(argv: list[str], stream=None, **kwargs) -> subprocess.CompletedProcess:
    """Runs `gh`, repeating a rate-limited request after the reset (bounded, then fails).

    `stream` is the command's stdout; a file object is rewound before each attempt, while a
    descriptor such as `subprocess.DEVNULL` is passed through unchanged.
    """
    def restart() -> None:
        if hasattr(stream, "seek"):
            stream.seek(0)
            stream.truncate()
    try:
        return github_rate_limit.run_gh(argv, runner=subprocess.run, prepare=restart,
                                        echo_stderr=False, label="docs " + " ".join(argv[1:3]),
                                        timeout=180, **({"stdout": stream} if stream is not None else {}),
                                        **kwargs)
    except github_rate_limit.RateLimitExhausted as error:
        raise ValueError(str(error)) from None


def github_json(*args: str) -> dict:
    result = _gh(["gh", "api", *args], stdout=subprocess.PIPE, text=True)
    site.require(len(result.stdout) <= store.MAX_CONTROL, "GitHub JSON is oversized")
    return json.loads(result.stdout)


def download(artifact_id: int, output: Path) -> None:
    with output.open("wb") as stream:
        _gh(["gh", "api", f"{store.REPO}/actions/artifacts/{artifact_id}/zip"], stream)
    site.require(output.stat().st_size <= site.MAX_SITE, "artifact is oversized")


def _attestation_command(args: list[str]) -> bytes:
    try:
        with tempfile.TemporaryFile() as stream:
            _gh(args, stream)
            stream.seek(0)
            return stream.read()
    except subprocess.CalledProcessError as error:
        diagnostic = error.stderr or b""
        tokens = {os.environ.get(name, "") for name in
                  ("GH_TOKEN", "GITHUB_TOKEN", "ACTIONS_ID_TOKEN_REQUEST_TOKEN")}
        for token in sorted(tokens, key=len, reverse=True):
            if token:
                diagnostic = diagnostic.replace(token.encode(), b"[REDACTED]")
        # One check can fail once for each name of the repository, and both reports are kept.
        detail = json.dumps(diagnostic[:2048].decode("utf-8", errors="replace"))
        detail = detail.replace("#", "\\u0023")
        raise ValueError(f"GitHub attestation verification failed (exit {error.returncode}): {detail}") from None


def attestation(path: Path, workflow: str, commit: str, output: Path,
                ref: str = "refs/heads/main") -> None:
    output.write_bytes(repository_identity.verify_attestation(
        path, workflow=workflow, commit=commit, ref=ref,
        execute=_attestation_command))


def source_file(commit: str, name: str) -> str:
    site.require(site.SHA.fullmatch(commit), "invalid source commit")
    value = github_json(f"{store.REPO}/contents/{name}?ref={commit}")
    return base64.b64decode(value["content"], validate=False).decode("utf-8")


def identity(commit: str, run: int, attempt: int, archive: Path) -> dict:
    return {"version": bcr_source.module_values(source_file(commit, "MODULE.bazel"))["version"],
            "source_commit": commit, "run_id": run, "attempt": attempt,
            "archive_sha256": bcr_source.digest(archive)}


def release_source(reference: str, expected_digest: str, work: Path) -> tuple[Path, dict]:
    run, attempt = candidate._run_reference(reference, "release record")
    selected = candidate.docs_record(record_run_id=run, record_attempt=attempt,
                                     record_sha256=expected_digest, work=work / "record")
    record_path = Path(selected["record_path"])
    attestation(record_path, ".github/workflows/release_candidate.yml", selected["record_commit"],
                work / "record-attestation.json", ref=selected["record_ref"])
    shutil.copyfile(record_path, work / "release-candidate.json")
    record = candidate.load_record(record_path.read_bytes(), expected_digest)
    candidate.docs_selection(record_path=record_path, record_commit=selected["record_commit"],
                             record_sha256=expected_digest, work=work / "record-selection")
    version = record["source"]["version"]
    site.require(site.VERSION.fullmatch(version), "release needs a stable module version")
    release = github_json(f"{store.REPO}/releases/tags/v{version}")
    site.require(release.get("tag_name") == "v" + version and release.get("draft") is False
                 and release.get("prerelease") is False, "release docs need a published stable release")
    tag = github_json(f"{store.REPO}/git/ref/tags/v{version}")["object"]
    if tag["type"] == "tag":
        tag = github_json(f"{store.REPO}/git/tags/{tag['sha']}")["object"]
    site.require(tag["type"] == "commit" and tag["sha"] == record["source"]["commit"],
                 "release tag differs from candidate source")
    candidate.fetch_role(record, "docs", candidate.NO_SOURCE_CHECKOUT, work / "release.zip",
                         work / "release", branch=release_branches.source_branch(version))
    archive = work / "release/artifact.tar"
    entry = record["artifacts"]["docs"]
    value = identity(record["source"]["commit"], entry["run_id"], entry["attempt"], archive)
    site.require(value["version"] == version, "tag and module version differ")
    return archive, value


def main_source(reference: str, work: Path) -> tuple[Path, dict]:
    run_id, attempt = candidate._run_reference(reference, "main docs run")
    run = github_json(f"{store.REPO}/actions/runs/{run_id}/attempts/{attempt}")
    commit = run["head_sha"]
    pages_artifact.verify_source_run(run, {"run_id": run_id, "attempt": attempt, "source_commit": commit})
    roles = {}
    for role in ("docs-provenance", "docs"):
        path = work / (role + ".zip")
        entry = candidate._collect_artifact(role, commit, run_id, attempt, path, github_json, download)
        candidate._extract_verified(path, entry["files"], work / role)
        roles[role] = entry
    archive = work / "docs/artifact.tar"
    value = identity(commit, run_id, attempt, archive)
    pages_artifact.verify_provenance(work / "docs-provenance", {
        "run_id": run_id, "attempt": attempt, "source_commit": commit,
        "archive_sha256": value["archive_sha256"]}, source_file(commit, ".bazelversion").strip())
    pages_artifact.verify_metadata(github_json(f"{store.REPO}/actions/artifacts/{roles['docs']['artifact_id']}"),
                                   run, {**value, "artifact_id": roles["docs"]["artifact_id"],
                                         "artifact_digest": "sha256:" + roles["docs"]["zip_sha256"]})
    (work / "main-selection.json").write_bytes(site.canonical({"identity": value, "artifacts": roles}))
    return archive, value


def release_identity(record: dict, version: str) -> dict:
    source = record["source"]
    docs = record["artifacts"]["docs"]
    site.require(source["version"] == version, "signed record names another release version")
    value = {"version": version, "source_commit": source["commit"], "run_id": docs["run_id"],
             "attempt": docs["attempt"], "archive_sha256": docs["files"]["artifact.tar"]}
    site.validate_identity(value)
    return value


def require_release_binding(record: dict, version: str, value: dict, archive_digest: str) -> None:
    expected = release_identity(record, version)
    site.require(value == expected and archive_digest == expected["archive_sha256"],
                 "retained release differs from its independently signed source")


def _verify_retained_release(api, snapshot, version, entry, work):
    prefix = f"releases/{version}/"
    record_bytes = api.file(snapshot, prefix + "candidate.json")
    site.require(len(record_bytes) <= candidate.MAX_RECORD_BYTES, "retained candidate record is oversized")
    record = candidate.load_record(record_bytes, site.digest(record_bytes))
    proof = work / ("proof-" + version)
    proof.mkdir()
    path = proof / "candidate.json"
    path.write_bytes(record_bytes)
    _offline_attestation(path, api.file(snapshot, prefix + "record-attestation.json"),
                         record["source"]["commit"], proof,
                         workflow=".github/workflows/release_candidate.yml",
                         ref=release_branches.source_ref(version))
    require_release_binding(record, version, entry["identity"], entry["archive"]["sha256"])
    release = github_json(f"{store.REPO}/releases/tags/v{version}")
    site.require(release.get("tag_name") == "v" + version and release.get("draft") is False
                 and release.get("prerelease") is False, "retained release is not a published stable release")
    tag = github_json(f"{store.REPO}/git/ref/tags/v{version}")["object"]
    if tag["type"] == "tag":
        tag = github_json(f"{store.REPO}/git/tags/{tag['sha']}")["object"]
    site.require(tag["type"] == "commit" and tag["sha"] == record["source"]["commit"],
                 "retained release no longer matches its canonical tag")


def require_preserved_releases(manifest: dict, releases: dict) -> None:
    previous = {key: value["identity"] for key, value in manifest["versions"].items() if key != "main"}
    site.require(set(previous) <= set(releases), "snapshot index removed an existing release")
    for version, identity in previous.items():
        site.require(releases[version]["identity"] == identity,
                     "snapshot index changed an existing release")


def _verify_current_roster(api, snapshot, state, work):
    composition_id = state["current"]
    if composition_id is None:
        return
    _restore_composition(api, snapshot, composition_id, work / "current-roster")
    manifest = site.read_json(work / "current-roster/site/_docs/versions.json")
    require_preserved_releases(manifest, state["releases"])


def _composition_state(api, snapshot: str | None, pinned_snapshot: bool) -> dict:
    if pinned_snapshot:
        store.automatic_context()
        return store.read_index(api, snapshot)
    if snapshot is None:
        # Standalone preparation only creates an artifact. Seed and publication still require
        # their live compare-and-swap target; this cannot replace an existing store.
        return {"schema": 1, "releases": {}, "current": None, "previous": None}
    return store.index(api, snapshot)


def prepare(work: Path, main_run: str, release_run: str, record_sha256: str,
            snapshot: str | None, api=None, bootstrap: dict | None = None,
            pinned_snapshot: bool = False) -> None:
    api = api or store.GitHub()
    site.empty(work)
    state = _composition_state(api, snapshot, pinned_snapshot)
    _verify_current_roster(api, snapshot, state, work)
    if bootstrap is not None:
        _bootstrap_recovery(api, snapshot, state, bootstrap, work / "bootstrap")
    else:
        site.require(state["current"] is not None or not state["releases"],
                     "unactivated seed requires its approved bootstrap selection")
    payload = work / "payload"
    payload.mkdir()
    sources = {}
    for version, entry in state["releases"].items():
        site.require(site.VERSION.fullmatch(version) and set(entry) == {"identity", "archive"},
                     "invalid retained release")
        _verify_retained_release(api, snapshot, version, entry, work)
        archive = work / (version + ".tar")
        store.restore(entry["archive"], archive, lambda path: api.file(snapshot, path))
        sources[version] = (archive, entry["identity"])
    if release_run:
        archive, value = release_source(release_run, record_sha256, work)
        version = value["version"]
        if version in sources:
            site.require(sources[version][1] == value, "retained release is immutable")
        else:
            state["releases"][version] = {"identity": value,
                                           "archive": store.split_archive(archive, payload)}
            proof = payload / "releases" / version
            proof.mkdir(parents=True)
            shutil.copyfile(work / "release-candidate.json", proof / "candidate.json")
            shutil.copyfile(work / "record-attestation.json", proof / "record-attestation.json")
            sources[version] = (archive, value)
    else:
        site.require(not record_sha256, "unexpected release record digest")
    site.require(state["releases"], "first composition needs a verified release record")
    sources["main"] = main_source(main_run, work)
    stable = max(state["releases"], key=lambda value: tuple(map(int, value.split("."))))
    site.compose(sources, stable, work / "site")
    (payload / "selection.json").write_bytes(site.canonical({"base_snapshot_commit": snapshot,
        "previous_composition": state["current"], "releases": state["releases"],
        "source_inputs": {k: v[1] for k, v in sources.items()}, "bootstrap": bootstrap}))
    # Selection and validation evidence stay in the retained payload, never the public site.
    evidence = payload / "evidence"
    evidence.mkdir()
    for path in work.rglob("provenance.json"):
        shutil.copyfile(path, evidence / (str(len(list(evidence.iterdir()))) + "-provenance.json"))
    if (work / "main-selection.json").exists():
        shutil.copyfile(work / "main-selection.json", evidence / "main-selection.json")
    if (work / "record-attestation.json").exists():
        shutil.copyfile(work / "record-attestation.json", evidence / "release-attestation.json")
        shutil.copyfile(work / "release-candidate.json", evidence / "candidate.json")


def finalize(work: Path, archive: Path, artifact_id: int) -> None:
    payload = work / "payload"
    selected = site.read_json(payload / "selection.json")
    site.unpack(archive, work / "uploaded-site")
    marker = site.verify_site(work / "uploaded-site")
    metadata = github_json(f"{store.REPO}/actions/artifacts/{artifact_id}")
    record = {"schema": 1, "archive_sha256": bcr_source.digest(archive), "artifact_id": artifact_id,
        "artifact_digest": metadata["digest"], "run_id": int(os.environ["GITHUB_RUN_ID"]),
        "attempt": int(os.environ["GITHUB_RUN_ATTEMPT"]), "workflow_commit": os.environ["GITHUB_SHA"],
        "base_snapshot_commit": selected["base_snapshot_commit"],
        "previous_composition": selected["previous_composition"], "bootstrap": selected["bootstrap"],
        "manifest_sha256": marker["manifest_sha256"], "payload_files": site.inventory(payload, store.CHUNK)}
    (payload / "composition.json").write_bytes(site.canonical(record))


def fetch_composition(reference: str, expected: str, work: Path) -> dict:
    run_id, attempt = candidate._run_reference(reference, "composition run")
    site.require(site.DIGEST.fullmatch(expected), "invalid composition digest")
    run = github_json(f"{store.REPO}/actions/runs/{run_id}/attempts/{attempt}")
    site.require(run.get("id") == run_id and run.get("run_attempt") == attempt
                 and repository_identity.is_donner(run.get("repository"))
                 and run.get("path") == WORKFLOW and run.get("event") == "workflow_dispatch"
                 and run.get("head_branch") == "main" and site.SHA.fullmatch(run.get("head_sha", ""))
                 and run.get("status") == "completed" and run.get("conclusion") == "success",
                 "composition is not a successful trusted-main manual attempt")
    artifacts = github_json(f"{store.REPO}/actions/runs/{run_id}/artifacts?per_page=100")["artifacts"]
    matches = [a for a in artifacts if a["name"] == f"docs-site-payload-{attempt}" and not a["expired"]]
    site.require(len(matches) == 1, "composition needs one retained payload")
    path = work / "payload.zip"
    candidate._download_checked(matches[0]["id"], matches[0]["digest"].removeprefix("sha256:"),
                                path, download, "composition payload")
    _extract_payload(path, work / "payload")
    record_path = work / "payload/composition.json"
    site.require(bcr_source.digest(record_path) == expected, "approved composition record changed")
    attestation(record_path, WORKFLOW, run["head_sha"], work / "composition-attestation.json")
    record = site.read_json(record_path)
    site.require(record["run_id"] == run_id and record["attempt"] == attempt
                 and record["workflow_commit"] == run["head_sha"], "composition run differs")
    data = site.inventory(work / "payload", store.CHUNK)
    data.pop("composition.json")
    site.require(data == record["payload_files"], "composition payload changed")
    _fetch_pages(record, work)
    return record


def _extract_payload(archive: Path, output: Path) -> None:
    site.empty(output)
    total = 0
    with zipfile.ZipFile(archive) as zipped:
        seen = set()
        for info in zipped.infolist():
            name = site.safe_path(info.filename)
            total += info.file_size
            site.require(name not in seen and info.file_size <= store.CHUNK and total <= site.MAX_SITE
                         and len(seen) < site.MAX_FILES and not info.is_dir()
                         and ((info.external_attr >> 16) & 0o170000) in (0, 0o100000),
                         "unsafe composition payload")
            seen.add(name)
            target = output / name
            target.parent.mkdir(parents=True, exist_ok=True)
            with zipped.open(info) as source, target.open("xb") as destination:
                shutil.copyfileobj(source, destination, 1024 * 1024)


def _fetch_pages(record: dict, work: Path, bundle: Path | None = None) -> None:
    meta = github_json(f"{store.REPO}/actions/artifacts/{record['artifact_id']}")
    site.require(meta["name"] == "github-pages" and not meta["expired"]
                 and meta["digest"] == record["artifact_digest"]
                 and meta["workflow_run"]["id"] == record["run_id"]
                 and meta["workflow_run"]["head_sha"] == record["workflow_commit"],
                 "Pages artifact differs from composition")
    candidate._download_checked(record["artifact_id"], record["artifact_digest"].removeprefix("sha256:"),
                                work / "pages.zip", download, "composed Pages artifact")
    candidate._extract_verified(work / "pages.zip", {"artifact.tar": record["archive_sha256"]}, work / "pages")
    archive = work / "pages/artifact.tar"
    if bundle is None:
        attestation(archive, WORKFLOW, record["workflow_commit"], work / "pages-attestation.json")
    else:
        _bundle_attestation(archive, bundle, record["workflow_commit"], work / "pages-attestation.json")
    site.unpack(archive, work / "site")
    site.verify_site(work / "site", record["manifest_sha256"])
    _require_current_address(work / "site")


def _composed_base(root: Path) -> str | None:
    manifest = root / "_docs/versions.json"
    return site.read_json(manifest).get("base") if manifest.is_file() else None


def _require_current_address(root: Path) -> None:
    """Refuse to deploy a verified site whose selector, styles and version links are dead here.

    They name the address that the site was composed for, and the live checks compare only hashes.
    """
    site.require(_composed_base(root) == repository_identity.site_base(),
                 "the site was composed for another address; "
                 "compose it again and publish that composition")


class _NoRedirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        raise ValueError("HTTPS redirects are not allowed")


def _https_response(url: str, headers: dict, timeout: float = 30):
    parsed = urllib.parse.urlsplit(url)
    site.require(parsed.scheme == "https" and bool(parsed.hostname)
                 and not parsed.username and not parsed.password and not parsed.fragment
                 and parsed.port in (None, 443), "request requires a direct HTTPS URL")
    request = urllib.request.Request(url, headers=headers)
    return urllib.request.build_opener(_NoRedirects()).open(request, timeout=timeout)


def _site_pause(seconds: float) -> None:
    time.sleep(seconds)


def _read_site_once(url: str, limit: int, deadline: float | None,
                    check_prefix: str | None) -> bytes:
    with _https_response(url, {"Cache-Control": "no-cache"},
                         timeout=_request_timeout(deadline)) as response:
        if check_prefix is not None:
            site.require(response.geturl().startswith(check_prefix),
                         "live file redirected outside docs")
        return _read_body(response, limit, deadline)


def _retry_backoff_delay(attempt: int, deadline: float | None) -> float | None:
    if attempt >= SITE_READ_ATTEMPTS - 1:
        return None
    delay = SITE_READ_BACKOFF_SECONDS * (2 ** attempt)
    if deadline is not None and (deadline - time.monotonic()) <= delay:
        return None
    return delay


def _read_site_url(url: str, limit: int, *, deadline: float | None = None,
                   allow_not_found: bool = False, check_prefix: str | None = None) -> bytes | None:
    for attempt in range(SITE_READ_ATTEMPTS):
        try:
            return _read_site_once(url, limit, deadline, check_prefix)
        except urllib.error.HTTPError as error:
            if allow_not_found and error.code == 404:
                return None
            if error.code < 500 and error.code != 429:
                raise
            transient: Exception = error
        except (TimeoutError, urllib.error.URLError, http.client.HTTPException, OSError) as error:
            transient = error
        delay = _retry_backoff_delay(attempt, deadline)
        if delay is None:
            raise transient
        _site_pause(delay)
    raise AssertionError("unreachable")


def live_marker(url: str = SITE_URL, *, deadline: float | None = None) -> dict | None:
    data = _read_site_url(url + "docs-site.json", site.MAX_FILE,
                          deadline=deadline, allow_not_found=True)
    if data is None:
        return None
    site.require(len(data) <= site.MAX_FILE, "live marker is oversized")
    return json.loads(data)


def deploy(artifact_id: int, commit: str, api, wait=time.sleep, receipt: Path | None = None,
           before_post=None) -> str:
    site.require(isinstance(commit, str) and site.SHA.fullmatch(commit), "invalid Pages execution commit")
    api.require_protection()
    token = _oidc_token()
    if before_post is not None:
        before_post()
    value = api.call(store.REPO + "/pages/deployments", "POST", {
        "artifact_id": artifact_id, "pages_build_version": commit,
        "oidc_token": token, "environment": store.deployment_environment()})
    site.require(isinstance(value, dict), "Pages returned no deployment identity")
    deployment_id = str(value.get("id") or str(value.get("status_url", "")).rsplit("/", 1)[-1])
    site.require(bool(__import__("re").fullmatch(r"[A-Za-z0-9-]{1,128}", deployment_id)),
                 "Pages returned an invalid deployment identity")
    if receipt is not None:
        _write_control(receipt, {"deployment_id": deployment_id, "artifact_id": artifact_id,
                                 "execution_commit": commit,
                                 "run_id": int(os.environ["GITHUB_RUN_ID"]),
                                 "attempt": int(os.environ["GITHUB_RUN_ATTEMPT"])})
    page_url = value.get("page_url", "")
    if page_url and not page_url.startswith("https://"):
        page_url = "https://" + page_url
    site.require(page_url.rstrip("/") == SITE_URL.rstrip("/"), "Pages returned an unexpected site URL")
    deadline = time.monotonic() + 600
    while time.monotonic() < deadline:
        status = api.call(store.REPO + "/pages/deployments/" + deployment_id)["status"]
        if status == "succeed":
            return deployment_id
        site.require(status not in {"deployment_failed", "deployment_content_failed", "deployment_cancelled",
                                    "deployment_lost"}, "Pages deployment failed: " + deployment_id)
        wait(5)
    raise ValueError("Pages deployment timeout: " + deployment_id)


def _oidc_token() -> str:
    # The token travels only to GitHub Pages; it is never persisted or printed.
    url = os.environ["ACTIONS_ID_TOKEN_REQUEST_URL"]
    headers = {"Authorization": "Bearer " + os.environ["ACTIONS_ID_TOKEN_REQUEST_TOKEN"]}
    with _https_response(url, headers) as response:
        return json.load(response)["value"]


def _restore_composition(api, snapshot: str, target: str, work: Path) -> tuple[dict, dict]:
    site.require(bool(site.DIGEST.fullmatch(target)), "invalid composition content address")
    site.empty(work)
    prefix = f"compositions/{target}/"
    record_bytes = api.file(snapshot, prefix + "composition.json")
    record = json.loads(record_bytes)
    site.require(record["archive_sha256"] == target, "stored composition content address differs")
    path = work / "composition.json"
    path.write_bytes(record_bytes)
    _offline_attestation(path, api.file(snapshot, prefix + "composition-attestation.json"),
                         record["workflow_commit"], work)
    selected_bytes = api.file(snapshot, prefix + "selection.json")
    site.require(site.digest(selected_bytes) == record["payload_files"]["selection.json"],
                 "stored signed selection changed")
    descriptor = json.loads(api.file(snapshot, prefix + "archive.json"))
    site.require(descriptor["sha256"] == target, "prior archive differs from approved content address")
    pages = work / "pages"
    pages.mkdir()
    store.restore(descriptor, pages / "artifact.tar", lambda name: api.file(snapshot, name))
    _offline_attestation(pages / "artifact.tar", api.file(snapshot, prefix + "pages-attestation.json"),
                         record["workflow_commit"], work)
    site.unpack(pages / "artifact.tar", work / "site")
    site.verify_site(work / "site", record["manifest_sha256"])
    return record, json.loads(selected_bytes)


def _previous(api, snapshot: str, prior: str, work: Path) -> tuple[dict, dict]:
    _restore_composition(api, snapshot, prior, work / "prior-proof")
    shutil.copytree(work / "prior-proof/pages", work / "previous-pages")
    marker = site.verify_site(work / "prior-proof/site")
    return marker, {"kind": "composition", "marker": marker}


def validate_bootstrap(value: dict | None) -> None:
    if value is None:
        return
    site.require(isinstance(value, dict) and set(value) == {
        "recovery_archive_sha256", "observed_index_sha256", "approve_initial_release_recovery"}
        and value["approve_initial_release_recovery"] is True,
        "bootstrap needs an explicit initial release recovery approval")
    for key in ("recovery_archive_sha256", "observed_index_sha256"):
        site.require(isinstance(value[key], str) and bool(site.DIGEST.fullmatch(value[key])),
                     "bootstrap needs exact recovery and observed index digests")


def _recovery_sources(record, selected, work, api, snapshot) -> None:
    site.require(record.get("bootstrap") is None and selected.get("bootstrap") is None,
                 "recovery composition cannot itself depend on bootstrap")
    releases = selected["releases"]
    site.require(len(releases) == 1, "initial recovery needs exactly one stable release")
    version = next(iter(releases))
    site.require(bool(site.VERSION.fullmatch(version)), "initial recovery needs a stable release")
    value = releases[version]["identity"]
    site.require(selected["source_inputs"] == {version: value, "main": value},
                 "both recovery routes must use the same signed release source")
    manifest = site.read_json(work / "site/_docs/versions.json")
    site.require(set(manifest["versions"]) == {version, "main"} and manifest["stable"] == version
                 and manifest.get("recovery_release") == version
                 and all(entry["identity"] == value for entry in manifest["versions"].values()),
                 "recovery site must label and bind both routes to its release snapshot")
    _verify_retained_release(api, snapshot, version, releases[version], work)
    source = work / "release-source.tar"
    store.restore(releases[version]["archive"], source, lambda name: api.file(snapshot, name))
    site.read_source(source, value, work / "release-source")


def _bootstrap_recovery(api, snapshot, current, approved, work):
    validate_bootstrap(approved)
    site.require(approved is not None and snapshot is not None
                 and current["current"] is None and current["previous"] is None,
                 "bootstrap is allowed only before a composition is activated")
    target = approved["recovery_archive_sha256"]
    metadata = json.loads(api.file(snapshot, f"compositions/{target}/bootstrap.json"))
    site.require(metadata == approved, "bootstrap selection differs from the immutable seed")
    record, selected = _restore_composition(api, snapshot, target, work)
    _recovery_sources(record, selected, work, api, snapshot)
    site.require(current["releases"] == selected["releases"], "bootstrap release roster changed")
    return {"kind": "composition", "marker": site.verify_site(work / "site")}


def _live_identity(expected: dict, *, deadline: float | None = None) -> bool:
    deadline = deadline if deadline is not None else time.monotonic() + 120
    if expected["kind"] == "composition":
        try:
            _verify_live(expected["marker"]["manifest_sha256"], expected["marker"], deadline=deadline)
            return True
        except ValueError:
            return False
    data = _live_file("index.html", deadline=deadline)
    return site.digest(data) == expected["index_sha256"] and live_marker(deadline=deadline) is None


def _awaits_first_publication(prior: Path) -> bool:
    """Whether the repository was renamed and nothing is published at its new address yet.

    GitHub does not say whether a deployed site moves along with a rename. If it does not, no
    prior site can be live, and requiring one would block every publication. `prior` is the
    verified current composition. Only one composed for a former address counts, and only while
    the new address has neither a marker nor an index page. GitHub's cache can repeat a 404 for
    about ten minutes after a publication, also for a request that asks for a fresh answer.

    The first publication that becomes current ends this state, and a rollback cannot bring it
    back, because it refuses a composition for a former address.
    """
    base = _composed_base(prior)
    if base == repository_identity.site_base() or base not in repository_identity.SITE_BASES:
        return False
    deadline = time.monotonic() + 120
    return all(_read_site_url(SITE_URL + name, site.MAX_FILE, deadline=deadline,
                              allow_not_found=True, check_prefix=SITE_URL) is None
               for name in ("docs-site.json", "index.html"))


def _prior_allows_publication(identity: dict, work: Path) -> bool:
    return _live_identity(identity) or _awaits_first_publication(work / "prior-proof/site")


def _candidate_identity(record: dict, work: Path) -> dict:
    marker = site.read_json(work / "site/docs-site.json")
    site.require(marker.get("manifest_sha256") == record.get("manifest_sha256"),
                 "candidate marker differs from its signed composition")
    return {"kind": "composition", "marker": marker}


def _verify_retained_live_candidate(api, snapshot, record, selected, current, manifest,
                                    incoming_identity, work):
    composition_id = record["archive_sha256"]
    retained_record, retained_selected = _restore_composition(
        api, snapshot, composition_id, work)
    _resolve_pending_origin(retained_record)
    site.require(retained_record["archive_sha256"] == composition_id
                 and retained_record["manifest_sha256"] == record["manifest_sha256"],
                 "retained live candidate differs from the incoming composition")
    site.require(retained_record["previous_composition"] == current["current"],
                 "retained live candidate is stale")
    site.require(retained_selected["source_inputs"] == selected["source_inputs"],
                 "retained live candidate source differs from the incoming composition")
    _automatic_scope(retained_record, retained_selected, current, manifest)
    _verify_retained_auto_source(retained_selected["source_inputs"]["main"])
    for version, entry in retained_selected["releases"].items():
        _verify_retained_release(api, snapshot, version, entry, work)
    retained_marker = site.verify_site(work / "site", record["manifest_sha256"])
    retained_identity = {"kind": "composition", "marker": retained_marker}
    site.require(retained_identity == incoming_identity,
                 "retained live candidate marker differs from the incoming composition")
    return retained_identity


def _wait_for_live(expected: dict, wait=None) -> None:
    pause = wait or time.sleep
    deadline = time.monotonic() + LIVE_PROPAGATION_SECONDS
    for attempt in range(LIVE_PROPAGATION_ATTEMPTS):
        if time.monotonic() >= deadline:
            break
        try:
            if _live_identity(expected, deadline=deadline) and time.monotonic() < deadline:
                return
        except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException):
            pass
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        if attempt < LIVE_PROPAGATION_ATTEMPTS - 1:
            pause(min(5, remaining))
    raise ValueError("public site did not converge within the bounded propagation window")


def preflight(reference: str, expected: str, prior: str | None, work: Path, api=None,
              bootstrap: dict | None = None) -> None:
    api = api or store.GitHub()
    site.empty(work)
    record = fetch_composition(reference, expected, work)
    _preflight_record(record, prior, work, api, bootstrap)


def _write_preflight_plan(work: Path, plan: dict) -> None:
    data = site.canonical(plan)
    site.require(len(data) <= store.MAX_CONTROL, "preflight plan is oversized")
    with (work / "preflight.json").open("xb") as stream:
        stream.write(data)


def _read_preflight_plan(work: Path) -> dict:
    return site.read_json(work / "preflight.json", maximum=store.MAX_CONTROL)


def _preflight_record(record, prior, work, api, bootstrap=None):
    current = store.index(api, record["base_snapshot_commit"])
    site.require("pending" not in current, "unfinished publication must be reconciled first")
    site.require(prior == current["current"] and record["previous_composition"] == prior,
                 "approved prior composition differs")
    site.require(record.get("bootstrap") == bootstrap, "publication differs from signed bootstrap selection")
    if bootstrap is None:
        site.require(prior is not None, "bootstrap needs an explicitly approved recovery seed")
        _, prior_identity = _previous(api, record["base_snapshot_commit"], prior, work)
        recovery_identity = None
    else:
        recovery_identity = _bootstrap_recovery(api, record["base_snapshot_commit"], current,
                                                bootstrap, work / "bootstrap")
        site.require(record["archive_sha256"] != bootstrap["recovery_archive_sha256"],
                     "initial candidate must differ from its recovery selection")
        shutil.copytree(work / "bootstrap/pages", work / "previous-pages")
        prior_identity = {"kind": "legacy", "index_sha256": bootstrap["observed_index_sha256"]}
    site.require(_prior_allows_publication(prior_identity, work),
                 "live site differs from the approved prior")
    plan = {"record": record, "current": current, "prior": prior,
            "prior_identity": prior_identity,
            "previous_archive_sha256": bcr_source.digest(work / "previous-pages/artifact.tar")}
    if recovery_identity is not None and recovery_identity != prior_identity:
        plan["recovery_identity"] = recovery_identity
    _write_preflight_plan(work, plan)


def _verified_previous(artifact_id: int, plan: dict, work: Path) -> None:
    meta = github_json(f"{store.REPO}/actions/artifacts/{artifact_id}")
    site.require(not meta["expired"] and meta["name"] == "docs-rollback-" + os.environ["GITHUB_RUN_ATTEMPT"]
                 and meta["workflow_run"]["id"] == int(os.environ["GITHUB_RUN_ID"])
                 and meta["workflow_run"]["head_sha"] == os.environ["GITHUB_SHA"],
                 "rollback upload is not from this trusted run")
    candidate._download_checked(artifact_id, meta["digest"].removeprefix("sha256:"),
                                work / "rollback.zip", download, "rollback upload")
    candidate._extract_verified(work / "rollback.zip", {"artifact.tar": plan["previous_archive_sha256"]},
                                work / "rollback-verified")
    site.validate_pages_archive(work / "pages/artifact.tar")
    site.validate_pages_archive(work / "rollback-verified/artifact.tar")


def promote(work: Path, previous_id: int, api=None) -> dict:
    api = api or store.GitHub()
    plan = _read_preflight_plan(work)
    record = plan["record"]
    site.require(store.index(api, plan.get("snapshot", record["base_snapshot_commit"])) == plan["current"],
                 "snapshot index changed after preflight")
    prior_live = _prior_allows_publication(plan["prior_identity"], work)
    candidate_live = (
        plan.get("candidate_live") is True
        and plan.get("automatic") is True
        and _live_identity(_candidate_identity(record, work))
    )
    site.require(prior_live or candidate_live, "live site changed after preflight")
    _verified_previous(previous_id, plan, work)
    candidate_id = int(os.environ["VERIFIED_CANDIDATE_ARTIFACT_ID"])
    _verified_candidate(candidate_id, record["archive_sha256"], work)
    site.verify_site(work / "site", record["manifest_sha256"])
    site.require(bcr_source.digest(work / "pages/artifact.tar") == record["archive_sha256"],
                 "selected archive changed after preflight")
    return _retain_and_deploy(record, plan, previous_id, work, api, candidate_id=candidate_id)


def _retain_composition(record, work):
    payload = work / "payload"
    data = site.inventory(payload, store.CHUNK)
    data.pop("composition.json")
    site.require(data == record["payload_files"], "selected payload changed after preflight")
    composition_id = record["archive_sha256"]
    durable = work / "durable"
    durable.mkdir()
    for directory in ("objects", "releases"):
        if (payload / directory).exists():
            shutil.copytree(payload / directory, durable / directory)
    archive_record = store.split_archive(work / "pages/artifact.tar", durable)
    prefix = durable / "compositions" / composition_id
    prefix.mkdir(parents=True)
    (prefix / "archive.json").write_bytes(site.canonical(archive_record))
    shutil.copyfile(payload / "composition.json", prefix / "composition.json")
    shutil.copyfile(payload / "selection.json", prefix / "selection.json")
    for name in ("composition-attestation.json", "pages-attestation.json"):
        shutil.copyfile(work / name, prefix / name)
    if (payload / "evidence").exists():
        shutil.copytree(payload / "evidence", prefix / "evidence")
    return durable, archive_record


def _record_publication_stage(work: Path, result: dict, candidate_id: int, phase: str) -> None:
    result.update(evidence_schema=PUBLICATION_EVIDENCE_SCHEMA, deployment_phase=phase,
                  run_id=int(os.environ["GITHUB_RUN_ID"]),
                  attempt=int(os.environ["GITHUB_RUN_ATTEMPT"]), artifact_id=candidate_id,
                  execution_commit=os.environ["GITHUB_SHA"])
    _write_control(work / "result.json", result)


def _retain_and_deploy(record, plan, previous_id, work, api, *, candidate_id):
    selected = site.read_json(work / "payload/selection.json")
    composition_id = record["archive_sha256"]
    candidate_was_live = plan.get("candidate_live") is True
    site.require(not candidate_was_live or plan.get("automatic") is True,
                 "live candidate reconciliation is automatic-only")
    site.require(not candidate_was_live or os.environ.get("GITHUB_EVENT_NAME") == "workflow_run",
                 "live candidate reconciliation needs the automatic workflow context")
    if os.environ.get("GITHUB_EVENT_NAME") == "workflow_run":
        store.automatic_context()
        site.require(plan.get("automatic") is True, "automatic publication plan missing")
        manifest = site.read_json(work / "prior-proof/site/_docs/versions.json")
        _automatic_scope(record, selected, plan["current"], manifest)
        _verify_auto_source(selected["source_inputs"]["main"])
    candidate_identity = _candidate_identity(record, work)
    if candidate_was_live:
        retained_identity = _verify_retained_live_candidate(
            api, plan["snapshot"], record, selected, plan["current"], manifest,
            candidate_identity, work / "promotion-live-candidate")
        site.require(_live_identity(retained_identity),
                     "live candidate changed before activation")
        result = {"candidate": composition_id, "prior": plan["prior"],
                  "snapshot_commit": plan["snapshot"]}
        _activate_published_candidate(
            record, plan, work, api, plan["snapshot"], plan["current"], result,
            selected["releases"])
        _write_control(work / "result.json", result)
        site.require(result["status"] == "published",
                     "promotion did not publish; inspect result.json")
        return result
    durable, archive_record = _retain_composition(record, work)
    track_pending = (
        record.get("bootstrap") is None and plan["current"]["current"] is not None
    )
    new_index = dict(plan["current"])
    result = {"candidate": composition_id, "prior": plan["prior"],
              "snapshot_commit": plan.get("snapshot", record["base_snapshot_commit"])}
    _record_publication_stage(work, result, candidate_id, "retention-ready")
    if track_pending:
        new_index["pending"] = composition_id
    tip = store.commit(api, plan.get("snapshot", record["base_snapshot_commit"]), durable, new_index)
    store.restore(archive_record, work / "retained.tar", lambda path: api.file(tip, path))
    result["snapshot_commit"] = tip
    if track_pending:
        # Keep the retention commit even when later cleanup advances snapshot_commit.
        result["pending_snapshot_commit"] = tip
    _record_publication_stage(work, result, candidate_id, "pre-post")

    def record_request_intent() -> None:
        _record_publication_stage(work, result, candidate_id, "request-intent")

    try:
        deployment_id = deploy(candidate_id, os.environ["GITHUB_SHA"], api,
                               receipt=work / "candidate-deployment.json",
                               before_post=record_request_intent)
        result["deployment_id"] = deployment_id
        _record_publication_stage(work, result, candidate_id, "request-accepted")
        _wait_for_live(candidate_identity)
    except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException,
            subprocess.SubprocessError) as error:
        _failed_publication(record, plan, previous_id, work, api, error, tip, new_index,
                            result, selected["releases"])
    else:
        _activate_published_candidate(record, plan, work, api, tip, new_index, result,
                                      selected["releases"])
    _write_control(work / "result.json", result)
    site.require(result["status"] == "published", "promotion did not publish; inspect result.json")
    return result


def _activate_published_candidate(record, plan, work, api, tip, new_index, result,
                                  releases=None):
    desired = dict(new_index)
    desired.update(current=record["archive_sha256"], previous=plan["prior"],
                   releases=releases if releases is not None else new_index["releases"])
    desired.pop("pending", None)
    activation = work / "activation"
    activation.mkdir()
    try:
        result["snapshot_commit"] = _activate(api, tip, activation, desired)
        result["status"] = "published"
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        result.update(status="recovery-required",
                      error="Healthy candidate; snapshot activation unconfirmed: " + str(error))


def _failed_publication(record, plan, previous_id, work, api, error, tip, new_index, result,
                        releases=None):
    track_pending = plan.get("automatic") is True or "pending" in new_index
    candidate_identity = _candidate_identity(record, work) if track_pending else None
    result.update(_recover(record, plan["prior_identity"], previous_id, api, str(error),
                           tip, _deployment_id(work), recovery_identity=plan.get("recovery_identity"),
                           candidate_identity=candidate_identity))
    if result["status"] == "candidate-live":
        _activate_published_candidate(record, plan, work, api, tip, new_index, result, releases)
        return
    if track_pending and result["status"] in {"unchanged", "restored"}:
        activation = work / "recovery-activation"
        activation.mkdir()
        try:
            result["snapshot_commit"] = _activate(api, tip, activation, plan["current"])
        except (ValueError, OSError, subprocess.SubprocessError) as failure:
            result.update(status="recovery-required", recovery_error=
                          "Healthy prior; pending publication cleanup unconfirmed: " + str(failure))
    if result["status"] == "restored" and record.get("bootstrap") is not None:
        activation = work / "recovery-activation"
        activation.mkdir()
        new_index.update(current=record["bootstrap"]["recovery_archive_sha256"], previous=None)
        try:
            result["snapshot_commit"] = store.commit(api, tip, activation, new_index)
            result["status"] = "recovered-to-bootstrap"
        except (ValueError, OSError, subprocess.SubprocessError) as failure:
            result.update(status="recovery-required", recovery_error=
                          "Healthy bootstrap recovery; snapshot activation unconfirmed: " + str(failure))


def _activate(api, expected: str, work: Path, desired: dict) -> str:
    try:
        return store.commit(api, expected, work, desired)
    except (ValueError, OSError, subprocess.SubprocessError):
        tip = api.tip()
        if tip == expected:
            raise
        committed = github_json(f"{store.REPO}/commits/{tip}")
        site.require([parent["sha"] for parent in committed["parents"]] == [expected]
                     and len(committed["files"]) == 1 and committed["files"][0]["filename"] == "index.json"
                     and store.read_index(api, tip) == desired,
                     "activation outcome is unknown after an unrelated snapshot advance")
        return tip


def _request_timeout(deadline: float | None) -> float:
    if deadline is None:
        return 30
    remaining = deadline - time.monotonic()
    site.require(remaining > 0, "live health deadline expired")
    return min(5, remaining)


def _read_body(response, limit: int, deadline: float | None) -> bytes:
    if deadline is None:
        return response.read(limit + 1)
    data = bytearray()
    while len(data) <= limit:
        _request_timeout(deadline)
        part = response.read1(min(65536, limit + 1 - len(data)))
        _request_timeout(deadline)
        if not part:
            break
        data.extend(part)
    return bytes(data)


def _live_file(name: str, limit=site.MAX_FILE, *, deadline: float | None = None) -> bytes:
    site.safe_path(name)
    data = _read_site_url(SITE_URL + name, limit, deadline=deadline, check_prefix=SITE_URL)
    site.require(data is not None and len(data) <= limit, "live file is oversized")
    return data


def _verify_live(manifest: str, expected_marker: dict, *, deadline: float | None = None) -> None:
    marker = live_marker(deadline=deadline)
    site.require(marker == expected_marker and marker["manifest_sha256"] == manifest, "live composition differs")
    raw = _live_file("_docs/versions.json", 65536, deadline=deadline)
    site.require(site.digest(raw) == manifest, "live version manifest differs")
    versions = json.loads(raw)["versions"]
    names = ["index.html", "_docs/selector.js", "_docs/selector.css"]
    for version in versions:
        site.require(version == "main" or site.VERSION.fullmatch(version), "invalid live version")
        names += [version + "/index.html", version + "/docs-build.json"]
    for name in names:
        site.require(site.digest(_live_file(name, deadline=deadline)) == marker["files"][name], "live content differs: " + name)


def _offline_attestation(path: Path, raw: bytes, commit: str, work: Path,
                         workflow: str = WORKFLOW, ref: str = "refs/heads/main") -> None:
    site.require(isinstance(commit, str) and site.SHA.fullmatch(commit), "invalid attested source commit")
    site.require(len(raw) <= site.MAX_FILE, "stored attestation is oversized")
    values = json.loads(raw)
    site.require(isinstance(values, list) and bool(values), "stored attestation is missing")
    bundle = work / (path.name + ".bundle.json")
    bundle.write_bytes(site.canonical(values[0]["attestation"]["bundle"]))
    repository_identity.verify_attestation(path, workflow=workflow, commit=commit,
                                           ref=ref, bundle=bundle,
                                           execute=_attestation_command)


def rollback_preflight(target: str, snapshot: str, prior: str, work: Path, api=None) -> None:
    api = api or store.GitHub()
    site.require(site.DIGEST.fullmatch(target) and target != prior, "invalid rollback target")
    site.empty(work)
    current = store.index(api, snapshot)
    site.require("pending" not in current, "unfinished publication must be reconciled first")
    site.require(current["current"] == prior, "prior composition differs")
    record, _ = _restore_composition(api, snapshot, target, work / "target")
    _require_current_address(work / "target/site")
    shutil.copytree(work / "target/pages", work / "pages")
    shutil.copytree(work / "target/site", work / "site")
    _, prior_identity = _previous(api, snapshot, prior, work)
    site.require(_live_identity(prior_identity), "live site differs from prior")
    plan = {"record": record, "current": current, "snapshot": snapshot, "prior": prior,
            "prior_identity": prior_identity, "rollback": True,
            "previous_archive_sha256": bcr_source.digest(work / "previous-pages/artifact.tar")}
    _write_preflight_plan(work, plan)


def rollback(work: Path, candidate_id: int, previous_id: int, api=None) -> dict:
    api = api or store.GitHub()
    plan = _read_preflight_plan(work)
    site.require(plan.get("rollback") is True and store.index(api, plan["snapshot"]) == plan["current"],
                 "rollback selection changed")
    record = plan["record"]
    _verified_previous(previous_id, plan, work)
    _verified_candidate(candidate_id, record["archive_sha256"], work)
    site.require(_live_identity(plan["prior_identity"]), "live site changed after preflight")
    result = {"candidate": record["archive_sha256"], "prior": plan["prior"]}
    try:
        result["deployment_id"] = deploy(candidate_id, os.environ["GITHUB_SHA"], api,
                                         receipt=work / "candidate-deployment.json")
        _wait_for_live(_candidate_identity(record, work))
    except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException, subprocess.SubprocessError) as error:
        result.update(_recover(record, plan["prior_identity"], previous_id, api, str(error),
                               plan["snapshot"], _deployment_id(work)))
    else:
        payload = work / "activation"
        payload.mkdir()
        state = {**plan["current"], "current": record["archive_sha256"], "previous": plan["prior"]}
        try:
            result["snapshot_commit"] = store.commit(api, plan["snapshot"], payload, state)
            result["status"] = "published"
        except (ValueError, OSError, subprocess.SubprocessError) as error:
            result.update(status="recovery-required", error="Healthy candidate; snapshot activation unconfirmed: " + str(error))
    _write_control(work / "result.json", result)
    site.require(result["status"] == "published", "rollback did not publish; inspect result.json")
    return result


def _verified_candidate(artifact_id: int, expected: str, work: Path) -> None:
    meta = github_json(f"{store.REPO}/actions/artifacts/{artifact_id}")
    site.require(not meta["expired"] and meta["name"] == "docs-candidate-" + os.environ["GITHUB_RUN_ATTEMPT"]
                 and meta["workflow_run"]["id"] == int(os.environ["GITHUB_RUN_ID"])
                 and meta["workflow_run"]["head_sha"] == os.environ["GITHUB_SHA"],
                 "candidate upload is not from this trusted run")
    candidate._download_checked(artifact_id, meta["digest"].removeprefix("sha256:"),
                                work / "candidate.zip", download, "candidate upload")
    candidate._extract_verified(work / "candidate.zip", {"artifact.tar": expected}, work / "candidate-verified")


def _deployment_id(work: Path) -> str | None:
    path = work / "candidate-deployment.json"
    return site.read_json(path)["deployment_id"] if path.exists() else None


def _recover(record, prior_identity, previous_id, api, error, expected_tip=None, deployment_id=None,
             recovery_identity=None, candidate_identity=None):
    try:
        site.require(expected_tip is not None and api.tip() == expected_tip,
                     "snapshot branch advanced or recovery scope is unknown")
        site.require(deployment_id is not None, "candidate deployment identity is unknown")
        if site.SHA.fullmatch(str(deployment_id)):
            site.require(deployment_id == os.environ.get("GITHUB_SHA"),
                         "SHA deployment identity differs from the trusted execution commit")
            site.require(isinstance(candidate_identity, dict)
                         and candidate_identity.get("kind") == "composition"
                         and isinstance(candidate_identity.get("marker"), dict)
                         and candidate_identity["marker"].get("manifest_sha256")
                         == record.get("manifest_sha256"),
                         "SHA deployment status is not bound to the current artifact request; "
                         "candidate identity is missing or unrelated")
            site.require(_live_identity(candidate_identity),
                         "SHA deployment candidate is not the exact live site")
            return {"status": "candidate-live", "error": error}
        candidate_state = api.call(store.REPO + "/pages/deployments/" + str(deployment_id))["status"]
        site.require(candidate_state in {"succeed", "deployment_failed", "deployment_content_failed",
                                         "deployment_cancelled", "deployment_lost"},
                     "candidate Pages request is still in flight")
        if _live_identity(prior_identity):
            site.require(candidate_state != "succeed", "successful deployment has not shown a stable live identity")
            return {"status": "unchanged", "error": error}
        observed = live_marker()
        if observed is None or observed.get("manifest_sha256") != record["manifest_sha256"]:
            return {"status": "recovery-required", "error": error, "observed": observed}
        site.require(api.tip() == expected_tip, "snapshot branch advanced before recovery")
        deployment_id = deploy(previous_id, os.environ["GITHUB_SHA"], api)
        _wait_for_live(recovery_identity or prior_identity)
        return {"status": "restored", "error": error, "recovery_deployment_id": deployment_id}
    except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException, subprocess.SubprocessError) as failure:
        return {"status": "recovery-required", "error": error, "recovery_error": str(failure)}


def seed_recovery(reference: str, expected: str, approved: dict, work: Path, api=None) -> str:
    api = api or store.GitHub()
    validate_bootstrap(approved)
    site.require(approved is not None, "seed needs explicit initial release recovery approval")
    site.require(api.tip() is None, "recovery seed is only allowed before the snapshot branch exists")
    site.empty(work)
    record = fetch_composition(reference, expected, work)
    site.require(record["base_snapshot_commit"] is None and record["previous_composition"] is None
                 and record["archive_sha256"] == approved["recovery_archive_sha256"],
                 "seed differs from approved standalone recovery composition")
    selected = site.read_json(work / "payload/selection.json")
    class Payload:
        def file(self, commit, name):
            return (work / "payload" / site.safe_path(name)).read_bytes()
    _recovery_sources(record, selected, work, Payload(), None)
    before = {"kind": "legacy", "index_sha256": approved["observed_index_sha256"]}
    site.require(_live_identity(before), "observed pre-marker site has changed")
    durable, archive = _retain_composition(record, work)
    prefix = durable / "compositions" / record["archive_sha256"]
    (prefix / "bootstrap.json").write_bytes(site.canonical(approved))
    state = {"schema": 1, "releases": selected["releases"], "current": None, "previous": None}
    tip = store.commit(api, None, durable, state)
    store.restore(archive, work / "retained.tar", lambda name: api.file(tip, name))
    return tip


def _automatic_trigger() -> dict:
    store.automatic_context()
    event = site.read_json(Path(os.environ["GITHUB_EVENT_PATH"]))
    trigger = event.get("workflow_run") or {}
    run_id, attempt = trigger.get("id"), trigger.get("run_attempt")
    site.require(type(run_id) is int and 0 < run_id <= 9_007_199_254_740_991
                 and type(attempt) is int and 0 < attempt <= 9_007_199_254_740_991,
                 "automatic docs need a specific source attempt")
    run = github_json(f"{store.REPO}/actions/runs/{run_id}/attempts/{attempt}")
    source = run.get("head_sha", "")
    site.require(bool(site.SHA.fullmatch(source))
                 and repository_identity.is_donner(run.get("head_repository")),
                 "automatic docs source repository differs")
    pages_artifact.verify_source_run(run, {"run_id": run_id, "attempt": attempt,
                                         "source_commit": source})
    return {"source_commit": source, "run_id": run_id, "attempt": attempt}


def _source_order(previous: str, incoming: str) -> bool:
    site.require(bool(site.SHA.fullmatch(previous)) and bool(site.SHA.fullmatch(incoming)),
                 "invalid automatic source commit")
    if incoming == previous:
        return False
    compared = github_json(f"{store.REPO}/compare/{previous}...{incoming}")
    if compared.get("status") == "behind":
        return False
    site.require(compared.get("status") == "ahead"
                 and compared.get("merge_base_commit", {}).get("sha") == previous,
                 "automatic main source does not descend from the published source")
    return True


def _verify_auto_source(value: dict) -> None:
    selected = _automatic_trigger()
    site.require(all(value[key] == selected[key] for key in selected),
                 "automatic candidate differs from the successful triggering source")
    head = github_json(f"{store.REPO}/git/ref/heads/main")["object"]["sha"]
    if head != selected["source_commit"]:
        site.require(_source_order(selected["source_commit"], head),
                     "automatic source is no longer on main")


def _verify_retained_auto_source(value: dict) -> None:
    run = github_json(f"{store.REPO}/actions/runs/{value['run_id']}/attempts/{value['attempt']}")
    pages_artifact.verify_source_run(run, value)
    site.require(repository_identity.is_donner(run.get("head_repository")),
                 "retained automatic source repository differs")
    head = github_json(f"{store.REPO}/git/ref/heads/main")["object"]["sha"]
    site.require(head == value["source_commit"] or _source_order(value["source_commit"], head),
                 "retained automatic source is no longer on main")


def _pending_metadata(path: str) -> dict:
    response = github_json(path)
    site.require(isinstance(response, dict), "pending metadata must be an object")
    return response


def _pending_origins(record: dict, *, allow_manual: bool = False) -> list[tuple[dict, int]]:
    run_id = record["run_id"]
    site.require(type(run_id) is int and run_id > 0 and type(record.get("attempt")) is int
                 and record["attempt"] > 0, "pending publication identity is invalid")
    if os.environ.get("GITHUB_RUN_ID") == str(run_id):
        latest = int(os.environ["GITHUB_RUN_ATTEMPT"]) - 1
    else:
        latest = _pending_metadata(f"{store.REPO}/actions/runs/{run_id}").get("run_attempt")
    site.require(type(latest) is int and latest >= record["attempt"],
                 "pending publication attempt is invalid")
    origins = []
    for attempt in range(record["attempt"], latest + 1):
        origin = _pending_metadata(f"{store.REPO}/actions/runs/{run_id}/attempts/{attempt}")
        site.require(isinstance(origin.get("repository"), dict),
                     "pending origin has no repository identity")
        common = (type(origin.get("id")) is int and origin["id"] == run_id
                  and type(origin.get("run_attempt")) is int and origin["run_attempt"] == attempt
                  and origin.get("path") == WORKFLOW
                  and origin.get("head_branch") == "main"
                  and origin.get("head_sha") == record["workflow_commit"]
                  and repository_identity.is_donner(origin.get("repository"))
                  and origin.get("status") == "completed")
        if (allow_manual and attempt == record["attempt"]
                and origin.get("event") == "workflow_dispatch"):
            site.require(common and origin.get("conclusion") == "success",
                         "pending publication is not a successful trusted-main manual attempt")
            return [(origin, attempt)]
        site.require(common and origin.get("event") == "workflow_run",
                     "pending publication is not a completed trusted automatic run")
        origins.append((origin, attempt))
    return origins


def _resolve_pending_origin(record: dict) -> tuple[dict, int]:
    return _pending_origins(record)[-1]


def _pending_artifact(run_id: int, attempt: int) -> dict:
    listing = _pending_metadata(f"{store.REPO}/actions/runs/{run_id}/artifacts?per_page=100")
    artifacts = listing.get("artifacts")
    site.require(isinstance(artifacts, list) and all(isinstance(item, dict) for item in artifacts)
                 and type(listing.get("total_count")) is int
                 and listing["total_count"] == len(artifacts),
                 "pending artifact listing is incomplete or malformed")
    name = f"docs-automatic-evidence-{attempt}"
    site.require(all(isinstance(item.get("name"), str) and type(item.get("expired")) is bool
                     for item in artifacts),
                 "pending artifact listing is incomplete or malformed")
    named = [item for item in artifacts if item["name"] == name]
    selected = [item for item in named if not item["expired"]]
    if not selected:
        # Only this well-formed, complete listing shows that no evidence can be retrieved.
        raise _PendingEvidenceAbsent("pending automatic publication evidence is missing")
    site.require(len(selected) == 1, "pending automatic publication evidence is ambiguous")
    artifact = selected[0]
    site.require(type(artifact.get("id")) is int and artifact["id"] > 0
                 and isinstance(artifact.get("digest"), str)
                 and site.DIGEST.fullmatch(artifact["digest"].removeprefix("sha256:")),
                 "invalid pending artifact identity")
    return artifact


def _fetch_pending_evidence(run_id: int, attempt: int, work: Path) -> Path:
    artifact = _pending_artifact(run_id, attempt)
    site.empty(work)
    archive = work / f"docs-automatic-evidence-{attempt}.zip"
    candidate._download_checked(artifact["id"], artifact["digest"].removeprefix("sha256:"),
                                archive, download, "automatic publication evidence")
    # The evidence directory appears only once every member has been extracted.
    staging = work / "evidence.partial"
    try:
        _extract_payload(archive, staging)
    except (zipfile.BadZipFile, zlib.error, EOFError, RuntimeError) as error:
        raise ValueError("automatic publication evidence archive is unreadable") from error
    evidence = work / "evidence"
    staging.rename(evidence)
    return evidence


def _block_pending(message: str, *, reason: str, attempt: int,
                   deployment_id: str | None = None,
                   pages_status: str | None = None) -> None:
    raise PendingRecoveryBlocked(message, reason=reason, attempt=attempt,
                                 deployment_id=deployment_id, pages_status=pages_status)


def _verified_retention_commit(api, evidence: Path, result: dict, current: dict, snapshot: str,
                               *, historical: bool) -> str:
    """Bind an earlier request to its own index, without changing the live CAS target."""
    retained = result.get("pending_snapshot_commit", result.get("snapshot_commit"))
    site.require(isinstance(retained, str) and site.SHA.fullmatch(retained),
                 "pending publication stage evidence differs at the retention commit")
    if retained == snapshot:
        return retained
    site.require(historical, "latest request does not identify the pending snapshot")
    plan = _read_preflight_plan(evidence)
    parent = plan.get("snapshot")
    basis = plan.get("current")
    site.require(isinstance(parent, str) and site.SHA.fullmatch(parent)
                 and isinstance(basis, dict) and "pending" not in basis
                 and {**basis, "pending": current["pending"]} == current,
                 "historical preflight has a different publication basis")
    commit = _pending_metadata(f"{store.REPO}/commits/{retained}")
    parents = commit.get("parents")
    site.require(commit.get("sha") == retained and isinstance(parents, list)
                 and len(parents) == 1 and isinstance(parents[0], dict)
                 and parents[0].get("sha") == parent,
                 "historical retention has an unexpected parent")
    _verify_retention_ancestry(retained, snapshot)
    site.require(store.read_index(api, parent) == basis and store.read_index(api, retained) == current,
                 "historical publication index does not match the candidate")
    return retained


def _verify_retention_ancestry(retained: str, snapshot: str) -> None:
    comparison = _pending_metadata(f"{store.REPO}/compare/{retained}...{snapshot}")
    common = comparison.get("merge_base_commit")
    site.require(comparison.get("status") == "ahead" and isinstance(common, dict)
                 and common.get("sha") == retained,
                 "historical retention is outside the current snapshot history")


def _verify_pending_result(result: dict, record: dict, current: dict, snapshot: str,
                           attempt: int) -> None:
    required = {
        "evidence_schema": PUBLICATION_EVIDENCE_SCHEMA,
        "candidate": record["archive_sha256"],
        "prior": current["current"],
        "run_id": record["run_id"],
        "attempt": attempt,
        "execution_commit": record["workflow_commit"],
    }
    site.require(isinstance(result.get("snapshot_commit"), str)
                 and site.SHA.fullmatch(result["snapshot_commit"])
                 and result.get("pending_snapshot_commit", result["snapshot_commit"]) == snapshot
                 and all(type(result.get(key)) is type(value) and result[key] == value
                     for key, value in required.items())
                 and type(result.get("artifact_id")) is int and result["artifact_id"] > 0,
                 "pending publication stage evidence differs")


def _pending_attempt_evidence(record: dict, current: dict, attempt: int, work: Path,
                              fetched: set[int] | None = None) -> Path:
    evidence = _fetch_pending_evidence(record["run_id"], attempt, work / f"attempt-{attempt}")
    if fetched is not None:
        fetched.add(attempt)
    if not (evidence / "preflight.json").is_file():
        _block_pending("pending automatic publication preflight evidence is missing",
                       reason="missing-preflight-evidence", attempt=attempt)
    plan = _read_preflight_plan(evidence)
    if not (plan.get("automatic") is True and plan.get("record") == record
            and plan.get("prior") == current["current"]):
        _block_pending("pending automatic publication preflight evidence differs",
                       reason="preflight-evidence-mismatch", attempt=attempt)
    return evidence


def _block_ambiguous_sha_receipt(api, record: dict, receipt: dict | None, attempt: int) -> None:
    if receipt is None:
        return
    deployment_id = receipt.get("deployment_id")
    artifact_id = receipt.get("artifact_id")
    if not (isinstance(deployment_id, str) and site.SHA.fullmatch(deployment_id)
            and receipt.get("execution_commit") == record["workflow_commit"]
            and type(artifact_id) is int and artifact_id > 0):
        return
    try:
        response = api.call(store.REPO + "/pages/deployments/" + deployment_id)
        status = response.get("status") if isinstance(response, dict) else None
        pages_status = status if isinstance(status, str) and len(status) <= 64 else None
    except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException,
            subprocess.SubprocessError):
        pages_status = None
    _block_pending("SHA Pages request remains ambiguous; exact request terminality is required",
                   reason="ambiguous-sha-pages-handle", attempt=attempt,
                   deployment_id=deployment_id, pages_status=pages_status)


def _pending_pages_status(api, deployment_id: str, attempt: int) -> str:
    try:
        response = api.call(store.REPO + "/pages/deployments/" + deployment_id)
    except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException,
            subprocess.SubprocessError) as error:
        raise PendingRecoveryBlocked(
            "pending Pages status could not be read", reason="pages-status-unreadable",
            attempt=attempt, deployment_id=deployment_id) from error
    status = response.get("status") if isinstance(response, dict) else None
    if not isinstance(status, str) or not status or len(status) > 64:
        _block_pending("pending Pages status is missing or malformed",
                       reason="pages-status-malformed", attempt=attempt,
                       deployment_id=deployment_id)
    return status


def _verify_pending_attempt(api, record: dict, current: dict, snapshot: str, origin: dict,
                            attempt: int, work: Path, *, historical: bool,
                            fetched: set[int] | None = None) -> None:
    if origin.get("conclusion") not in {"failure", "cancelled", "timed_out"}:
        _block_pending("completed automatic run lacks a terminal failure conclusion",
                       reason="run-not-terminal-failure", attempt=attempt)
    evidence = _pending_attempt_evidence(record, current, attempt, work, fetched)
    receipt_path = evidence / "candidate-deployment.json"
    receipt = site.read_json(receipt_path) if receipt_path.exists() else None
    _block_ambiguous_sha_receipt(api, record, receipt, attempt)
    result_path = evidence / "result.json"
    if not result_path.is_file():
        _block_pending("pending run has no positive pre-POST stage evidence",
                       reason="missing-positive-pre-post-evidence", attempt=attempt)
    result = site.read_json(result_path)
    try:
        retained = _verified_retention_commit(api, evidence, result, current, snapshot,
                                              historical=historical)
        _verify_pending_result(result, record, current, retained, attempt)
    except ValueError as error:
        _block_pending(str(error), reason="publication-stage-evidence-mismatch", attempt=attempt)
    if receipt is None:
        if result.get("deployment_phase") != "pre-post" or "deployment_id" in result:
            _block_pending("pending Pages request has intent but no bound response",
                           reason="pages-request-outcome-unknown", attempt=attempt)
        return
    deployment_id = receipt.get("deployment_id")
    if not (isinstance(deployment_id, str)
            and bool(re.fullmatch(r"[A-Za-z0-9-]{1,128}", deployment_id))
            and receipt.get("execution_commit") == record["workflow_commit"]
            and type(receipt.get("run_id")) is int and receipt["run_id"] == record["run_id"]
            and type(receipt.get("attempt")) is int and receipt["attempt"] == attempt
            and type(receipt.get("artifact_id")) is int
            and receipt["artifact_id"] == result["artifact_id"]
            and result.get("deployment_phase") in {"request-intent", "request-accepted"}):
        _block_pending("pending automatic deployment receipt is invalid",
                       reason="deployment-receipt-mismatch", attempt=attempt)
    state = _pending_pages_status(api, deployment_id, attempt)
    if state not in TERMINAL_FAILED_DEPLOYMENT_STATES:
        _block_pending("pending automatic Pages deployment is not in a terminal failed state",
                       reason="pages-request-not-terminal-failure", attempt=attempt,
                       deployment_id=deployment_id, pages_status=state)


def _pending_attempt_blocks(api, record: dict, current: dict, snapshot: str,
                            origins: list[tuple[dict, int]],
                            work: Path) -> list[PendingRecoveryBlocked]:
    """Returns, for every attempt, why its evidence cannot prove that its request has stopped.

    Each block records whether that attempt's retained evidence is known in full.
    """
    blocks = []
    fetched: set[int] = set()
    for origin, attempt in origins:
        try:
            _verify_pending_attempt(api, record, current, snapshot, origin, attempt, work,
                                    historical=attempt < origins[-1][1], fetched=fetched)
            continue
        except PendingRecoveryBlocked as error:
            failure = error
        except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException,
                subprocess.SubprocessError) as error:
            failure = PendingRecoveryBlocked(
                "pending attempt evidence could not be verified",
                reason="pending-attempt-evidence-unreadable", attempt=attempt)
            failure.__cause__ = error
        if attempt in fetched:
            failure.evidence = "fetched"
        elif isinstance(failure.__cause__, _PendingEvidenceAbsent):
            failure.evidence = "absent"
        blocks.append(failure)
    return blocks


def _github_time(value: object) -> datetime.datetime:
    site.require(isinstance(value, str) and bool(re.fullmatch(
        r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z", value, re.ASCII)),
        "invalid GitHub timestamp")
    return datetime.datetime.strptime(value, "%Y-%m-%dT%H:%M:%SZ").replace(
        tzinfo=datetime.timezone.utc)


def _pending_window_end(origins: list[tuple[dict, int]]) -> datetime.datetime:
    """Returns when the last request any attempt of the pending run could have sent expires."""
    site.require(bool(origins) and all(
        origin.get("conclusion") in {"failure", "cancelled", "timed_out"}
        for origin, _ in origins), "pending run lacks a terminal failure conclusion")
    finished = max(_github_time(origin.get("updated_at")) for origin, _ in origins)
    return finished + datetime.timedelta(seconds=PAGES_REQUEST_WINDOW_SECONDS)


def _closed_pages_status(api, handle: str, prior_record: dict) -> str:
    """Reads a status that is consistent with no request under `handle` still running."""
    response = api.call(store.REPO + "/pages/deployments/" + handle)
    status = response.get("status") if isinstance(response, dict) else None
    site.require(isinstance(status, str), "pending Pages status is missing or malformed")
    # Pages answers an empty status for a build version it no longer tracks and for one it has
    # never seen, so this only corroborates the closed window; it rules out a reported active
    # deployment. A success can only belong to the verified live prior when that prior was
    # published under the same handle.
    site.require(status == "" or status in TERMINAL_FAILED_DEPLOYMENT_STATES
                 or (status == "succeed" and prior_record.get("workflow_commit") == handle),
                 "Pages still reports an active or unexplained deployment")
    return status


def _attempt_retained_handles(record: dict, attempt: int, work: Path) -> list[object]:
    """Lists every deployment handle, other than the build version, in an attempt's files.

    `recovery_deployment_id` is left out on purpose: that request republishes the verified prior,
    so a late cutover of it leaves exactly the site the live check requires.
    """
    evidence = work / f"attempt-{attempt}" / "evidence"
    site.require(evidence.is_dir() and not evidence.is_symlink(),
                 "fetched attempt evidence is missing")
    handles = []
    for name in ("candidate-deployment.json", "result.json"):
        path = evidence / name
        if path.exists() or path.is_symlink():
            payload = site.read_json(path)
            if payload.get("deployment_id", record["workflow_commit"]) != record["workflow_commit"]:
                handles.append(payload["deployment_id"])
    return handles


def _require_retained_handles_failed(api, record: dict, origins: list[tuple[dict, int]],
                                     blocks: list[PendingRecoveryBlocked], work: Path) -> None:
    """Blocks on any retained deployment handle that Pages does not report as terminally failed.

    This reads the retained files themselves, so a handle counts even when the attempt's other
    evidence is missing or invalid. An attempt whose evidence is not known in full (a listing,
    download or extraction that failed, or a file that cannot be read) may hide a handle and
    blocks as well. Only an attempt that GitHub's complete listing shows to have no unexpired
    evidence artifact has no handle to examine.
    """
    known = {block.attempt: block.evidence for block in blocks}
    for _, attempt in origins:
        # An attempt without a block passed full verification, which fetched its evidence.
        state = known.get(attempt, "fetched")
        try:
            site.require(state in {"fetched", "absent"}, "attempt evidence is not known in full")
            handles = [] if state == "absent" else _attempt_retained_handles(record, attempt, work)
        except (ValueError, OSError):
            _block_pending("retained deployment evidence could not be read",
                           reason="pending-attempt-evidence-unreadable", attempt=attempt)
        for handle in handles:
            if not (isinstance(handle, str)
                    and bool(re.fullmatch(r"[A-Za-z0-9-]{1,128}", handle))):
                _block_pending("retained deployment handle is invalid",
                               reason="deployment-receipt-mismatch", attempt=attempt)
            status = _pending_pages_status(api, handle, attempt)
            if status not in TERMINAL_FAILED_DEPLOYMENT_STATES:
                _block_pending("retained Pages deployment is not in a terminal failed state",
                               reason="pages-request-not-terminal-failure", attempt=attempt,
                               deployment_id=handle, pages_status=status)


def _closed_request_window(api, record: dict, prior_record: dict,
                           origins: list[tuple[dict, int]],
                           blocks: list[PendingRecoveryBlocked], work: Path) -> dict:
    """Shows from GitHub's own clock and Pages status that the pending run cannot cut over.

    Every attempt sent its request, if any, before that attempt completed, and this run started
    after the Pages deployment limit had passed many times over. Both times come from GitHub.
    `blocks` holds every attempt whose evidence left its request unproven. Raises
    PendingRecoveryBlocked for a retained deployment handle that is not known to have failed.
    """
    site.require(bool(origins) and bool(blocks), "no unproven pending attempt to examine")
    closes = _pending_window_end(origins)
    run_id, attempt = os.environ.get("GITHUB_RUN_ID", ""), os.environ.get("GITHUB_RUN_ATTEMPT", "")
    site.require(all(re.fullmatch(r"[0-9]+", value, re.ASCII) for value in (run_id, attempt)),
                 "publication run identity is missing")
    this_run = _pending_metadata(f"{store.REPO}/actions/runs/{run_id}/attempts/{attempt}")
    if _github_time(this_run.get("run_started_at")) < closes:
        raise _RequestWindowOpen(closes.strftime("%Y-%m-%dT%H:%M:%SZ"))
    handle = record.get("workflow_commit")
    site.require(isinstance(handle, str) and bool(site.SHA.fullmatch(handle)),
                 "pending build version is invalid")
    # A deployment handle other than the build version must be known to have failed.
    _require_retained_handles_failed(api, record, origins, blocks, work)
    return {"proof": "pages-request-window-closed", "unproven_reason": blocks[0].reason,
            "request_window_closed": closes.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "pages_status": _closed_pages_status(api, handle, prior_record)}


def _write_pending_recovery_required(work: Path, snapshot: str, current: dict, pending: str,
                                     record: dict, failure: PendingRecoveryBlocked,
                                     window_closes: str | None = None) -> None:
    evidence = {"status": "recovery-required", "reason": failure.reason,
                "candidate": pending, "current": current["current"],
                "snapshot_commit": snapshot, "run_id": record["run_id"]}
    if window_closes is not None:
        evidence["request_window_closes"] = window_closes
    if failure.attempt is not None:
        evidence["attempt"] = failure.attempt
    if failure.deployment_id is not None:
        evidence["deployment_id"] = failure.deployment_id
    if failure.pages_status is not None:
        evidence["unbound_pages_status"] = failure.pages_status
    _write_control(work.parent / "recovery.json", evidence)


def _reconcile_abandoned_pending(api, snapshot: str, current: dict, pending: str, record: dict,
                                 prior_record: dict, origins: list[tuple[dict, int]],
                                 work: Path) -> tuple[str, dict]:
    proof: dict = {}
    blocks = _pending_attempt_blocks(api, record, current, snapshot, origins, work)
    if blocks:
        try:
            proof = _closed_request_window(api, record, prior_record, origins, blocks, work)
        except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException,
                subprocess.SubprocessError) as error:
            # A retained handle that still blocks is named itself, not the first unproven attempt.
            failure = error if isinstance(error, PendingRecoveryBlocked) else blocks[0]
            _write_pending_recovery_required(
                work, snapshot, current, pending, record, failure,
                error.closes if isinstance(error, _RequestWindowOpen) else None)
            raise failure from None
    prior_marker = site.verify_site(work / "prior/site", prior_record["manifest_sha256"])
    if not _awaits_first_publication(work / "prior/site"):
        _verify_live(prior_record["manifest_sha256"], prior_marker)
    site.require(store.index(api, snapshot) == current, "pending publication changed during recovery")
    desired = dict(current)
    desired.pop("pending")
    activation = work / "activation"
    activation.mkdir()
    tip = _activate(api, snapshot, activation, desired)
    _write_control(work.parent / "recovery.json", {"status": "cleared",
        "abandoned_candidate": pending, "current": current["current"], "snapshot_commit": tip,
        **proof})
    return tip, desired


def _manifest_identities(manifest: object, message: str) -> dict:
    site.require(isinstance(manifest, dict), message)
    versions = manifest.get("versions")
    site.require(isinstance(versions, dict), message)
    identities = {}
    for key, value in versions.items():
        site.require(isinstance(value, dict) and "identity" in value, message)
        identities[key] = value["identity"]
    return identities


def _release_identities(releases: object, message: str, *, require_schema: bool = False) -> dict:
    site.require(isinstance(releases, dict), message)
    if require_schema:
        site.require(bool(releases), message)
    identities = {}
    for version, entry in releases.items():
        site.require(isinstance(entry, dict) and "identity" in entry, message)
        if require_schema:
            site.require(isinstance(version, str) and bool(site.VERSION.fullmatch(version))
                         and set(entry) == {"identity", "archive"}, message)
        identities[version] = entry["identity"]
    return identities


def _require_subset_identities(subset: dict, superset: dict, message: str) -> None:
    site.require(set(subset) <= set(superset)
                 and all(superset[version] == identity for version, identity in subset.items()),
                 message)


def _manual_pending_scope(record: dict, selected: dict, current: dict, manifest: dict,
                          candidate_manifest: dict) -> None:
    site.require(isinstance(selected, dict), "pending manual publication metadata must be objects")
    site.require(current["current"] is not None and record.get("bootstrap") is None
                 and selected.get("bootstrap") is None,
                 "pending manual publication cannot bootstrap")
    release_ids = _release_identities(
        selected.get("releases"), "pending manual publication has invalid releases",
        require_schema=True)
    current_ids = _release_identities(
        current.get("releases"), "pending manual snapshot releases are invalid")
    prior_ids = _manifest_identities(manifest, "pending manual prior manifest is invalid")
    prior_ids.pop("main", None)
    # After rollback() to an older composition, current["releases"] may retain newer releases
    # absent from the rolled-back prior manifest. Require preservation rather than equality.
    _require_subset_identities(
        prior_ids, current_ids,
        "pending manual publication prior manifest differs from snapshot index")
    require_preserved_releases(manifest, selected["releases"])
    _require_subset_identities(
        current_ids, release_ids,
        "pending manual publication removed an existing snapshot release")
    source_inputs = selected.get("source_inputs")
    site.require(isinstance(source_inputs, dict)
                 and source_inputs == {**release_ids, "main": source_inputs.get("main")},
                 "pending manual release source differs from its signed roster")
    site.require(record.get("base_snapshot_commit") == selected.get("base_snapshot_commit")
                 and record.get("previous_composition") == selected.get("previous_composition")
                 and selected.get("previous_composition") == current["current"],
                 "pending manual assembly provenance differs")
    candidate_ids = _manifest_identities(candidate_manifest, "pending manual manifest is invalid")
    site.require("main" in candidate_ids, "pending manual manifest is invalid")
    candidate_main = candidate_ids.pop("main")
    site.require(candidate_ids == release_ids and candidate_main == source_inputs["main"],
                 "pending manual manifest differs from its signed selection")


def _reconcile_pending(api, snapshot: str, current: dict, work: Path) -> tuple[str, dict]:
    if "pending" not in current:
        return snapshot, current
    site.empty(work)
    pending = current["pending"]
    record, selected = _restore_composition(api, snapshot, pending, work / "candidate")
    prior_record, _ = _restore_composition(api, snapshot, current["current"], work / "prior")
    manifest = site.read_json(work / "prior/site/_docs/versions.json")
    try:
        origins = _pending_origins(record, allow_manual=True)
    except (ValueError, OSError, urllib.error.URLError, http.client.HTTPException,
            subprocess.SubprocessError) as error:
        attempt = record.get("attempt")
        validated_attempt = attempt if type(attempt) is int and attempt > 0 else None
        failure = PendingRecoveryBlocked(
            "pending attempt origin could not be verified",
            reason="pending-origin-evidence-unreadable", attempt=validated_attempt)
        _write_pending_recovery_required(work, snapshot, current, pending, record, failure)
        raise
    is_manual = origins[-1][0].get("event") == "workflow_dispatch"
    if is_manual:
        candidate_manifest = site.read_json(work / "candidate/site/_docs/versions.json")
        _manual_pending_scope(record, selected, current, manifest, candidate_manifest)
    else:
        _automatic_scope(record, selected, current, manifest)
        source = selected["source_inputs"]["main"]
        _verify_retained_auto_source(source)
        site.require(_source_order(manifest["versions"]["main"]["identity"]["source_commit"],
                                   source["source_commit"]), "pending source is not a forward update")
    for version, entry in selected["releases"].items():
        _verify_retained_release(api, snapshot, version, entry, work / "candidate")
    marker = site.verify_site(work / "candidate/site", record["manifest_sha256"])
    try:
        _verify_live(record["manifest_sha256"], marker)
    except ValueError:
        if is_manual:
            # Fail closed: record["run_id"] names the compose run rather than the publishing run,
            # so abandoned-attempt evidence cannot prove the publishing request stopped.
            failure = PendingRecoveryBlocked(
                "pending manual publication is not the live site",
                reason="pending-manual-live-mismatch",
                attempt=origins[-1][1])
            _write_pending_recovery_required(work, snapshot, current, pending, record, failure)
            raise failure from None
        return _reconcile_abandoned_pending(api, snapshot, current, pending, record,
                                            prior_record, origins, work)
    site.require(store.index(api, snapshot) == current, "pending publication changed during recovery")
    desired = {**current, "current": pending, "previous": current["current"],
               "releases": selected["releases"]}
    desired.pop("pending")
    activation = work / "activation"
    activation.mkdir()
    tip = _activate(api, snapshot, activation, desired)
    _write_control(work.parent / "recovery.json", {"status": "activated",
        "candidate": pending, "prior": current["current"], "snapshot_commit": tip})
    return tip, desired


def _automatic_scope(record: dict, selected: dict, current: dict, manifest: dict) -> None:
    published = {key: value["identity"] for key, value in manifest["versions"].items() if key != "main"}
    site.require(published == {key: value["identity"] for key, value in current["releases"].items()},
                 "automatic publication cannot activate a pending manual release")
    site.require(current["current"] is not None and record.get("bootstrap") is None
                 and selected.get("bootstrap") is None and selected["releases"] == current["releases"],
                 "automatic publication cannot bootstrap or change the release roster")
    site.require(set(selected["source_inputs"]) == set(current["releases"]) | {"main"}
                 and all(selected["source_inputs"][version] == entry["identity"]
                         for version, entry in current["releases"].items()),
                 "automatic release source differs from the current signed roster")
    site.require(record["base_snapshot_commit"] == selected["base_snapshot_commit"]
                 and record["previous_composition"] == selected["previous_composition"],
                 "automatic assembly provenance differs")


def _automatic_ready(ready: bool, reason: str) -> None:
    output = os.environ.get("GITHUB_OUTPUT")
    if output:
        with open(output, "a", encoding="utf-8") as stream:
            stream.write("ready=" + str(ready).lower() + "\n")
    print(reason)


def prepare_auto(work: Path, api=None) -> None:
    api = api or store.GitHub()
    source = _automatic_trigger()
    snapshot = api.tip()
    state = store.read_index(api, snapshot) if snapshot is not None else {"current": None}
    if state["current"] is None:
        _automatic_ready(False, "Initial versioned publication has not been activated; skipping.")
        return
    _restore_composition(api, snapshot, state["current"], work / "current")
    manifest = site.read_json(work / "current/site/_docs/versions.json")
    if not _source_order(manifest["versions"]["main"]["identity"]["source_commit"], source["source_commit"]):
        _automatic_ready(False, "The triggering source is already published or superseded; skipping.")
        return
    prepare(work / "candidate", f"{source['run_id']}/{source['attempt']}", "", "", snapshot, api,
            pinned_snapshot=True)
    _automatic_ready(True, "Prepared a complete site with unchanged release snapshots.")


def _bundle_attestation(path: Path, bundle: Path, commit: str, output: Path) -> None:
    site.require(bundle.is_file() and not bundle.is_symlink() and bundle.stat().st_size <= site.MAX_FILE,
                 "automatic attestation bundle is missing or oversized")
    output.write_bytes(repository_identity.verify_attestation(
        path, workflow=WORKFLOW, commit=commit, ref="refs/heads/main", bundle=bundle,
        execute=_attestation_command))


def _auto_artifact(name: str, work: Path, output: Path,
                   artifacts: list[dict] | None = None) -> None:
    if artifacts is None:
        run_id = int(os.environ["GITHUB_RUN_ID"])
        artifacts = github_json(f"{store.REPO}/actions/runs/{run_id}/artifacts?per_page=100")["artifacts"]
    selected = [value for value in artifacts
                if value.get("name") == name and value.get("expired") is False]
    site.require(len(selected) == 1, "automatic handoff artifact is missing or ambiguous")
    archive = work / (name + ".zip")
    candidate._download_checked(selected[0]["id"], selected[0]["digest"].removeprefix("sha256:"),
                                archive, download, "automatic handoff")
    _extract_payload(archive, output)


def _trusted_auto_run_attempt(run: dict, run_id: int, attempt: int, commit: str,
                              *, require_in_progress: bool) -> bool:
    return (run.get("id") == run_id and run.get("run_attempt") == attempt
            and run.get("path") == WORKFLOW and run.get("event") == "workflow_run"
            and run.get("head_branch") == "main" and run.get("head_sha") == commit
            and repository_identity.is_donner(run.get("repository"))
            and (not require_in_progress or run.get("status") == "in_progress"))


def _prior_handoff_attempt(counts: dict[str, int], attempt: int) -> int:
    prefix = "docs-site-payload-"
    candidates = []
    for name, count in counts.items():
        if not name.startswith(prefix) or count != 1:
            continue
        suffix = name[len(prefix):]
        if not (suffix.isascii() and suffix.isdecimal() and not suffix.startswith("0")):
            continue
        prior_attempt = int(suffix)
        if 1 <= prior_attempt < attempt and counts.get(f"docs-site-attestation-{prior_attempt}") == 1:
            candidates.append(prior_attempt)
    site.require(bool(candidates), "automatic handoff artifact is missing or ambiguous")
    return max(candidates)


def _resolve_auto_handoff_attempt(artifacts: list[dict], run_id: int, attempt: int, commit: str) -> int:
    counts: dict[str, int] = {}
    for value in artifacts:
        if value.get("expired") is False:
            name = value.get("name", "")
            counts[name] = counts.get(name, 0) + 1
    current_payload = f"docs-site-payload-{attempt}"
    current_proof = f"docs-site-attestation-{attempt}"
    if counts.get(current_payload, 0) > 0 or counts.get(current_proof, 0) > 0:
        site.require(counts.get(current_payload) == 1 and counts.get(current_proof) == 1,
                     "automatic handoff artifact is missing or ambiguous")
        return attempt
    handoff_attempt = _prior_handoff_attempt(counts, attempt)
    source_run = github_json(f"{store.REPO}/actions/runs/{run_id}/attempts/{handoff_attempt}")
    site.require(_trusted_auto_run_attempt(source_run, run_id, handoff_attempt, commit,
                                           require_in_progress=False),
                 "automatic handoff is not this trusted workflow run")
    return handoff_attempt


def _fetch_auto_composition(expected: str, work: Path) -> dict:
    store.automatic_context()
    site.require(bool(site.DIGEST.fullmatch(expected)), "invalid automatic composition digest")
    run_id, attempt = int(os.environ["GITHUB_RUN_ID"]), int(os.environ["GITHUB_RUN_ATTEMPT"])
    commit = os.environ["GITHUB_SHA"]
    run = github_json(f"{store.REPO}/actions/runs/{run_id}/attempts/{attempt}")
    site.require(_trusted_auto_run_attempt(run, run_id, attempt, commit, require_in_progress=True),
                 "automatic handoff is not this trusted workflow run")
    artifacts = github_json(f"{store.REPO}/actions/runs/{run_id}/artifacts?per_page=100")["artifacts"]
    handoff_attempt = _resolve_auto_handoff_attempt(artifacts, run_id, attempt, commit)
    _auto_artifact(f"docs-site-payload-{handoff_attempt}", work, work / "payload", artifacts=artifacts)
    _auto_artifact(f"docs-site-attestation-{handoff_attempt}", work, work / "proof", artifacts=artifacts)
    site.require(set(site.inventory(work / "proof")) == {"bundle.json"}, "unexpected automatic proof files")
    bundle = work / "proof/bundle.json"
    path = work / "payload/composition.json"
    site.require(bcr_source.digest(path) == expected, "automatic composition record differs")
    _bundle_attestation(path, bundle, commit, work / "composition-attestation.json")
    record = site.read_json(path)
    site.require(record["run_id"] == run_id and record["attempt"] == handoff_attempt
                 and record["workflow_commit"] == commit, "automatic composition identity differs")
    files = site.inventory(work / "payload", store.CHUNK)
    files.pop("composition.json")
    site.require(files == record["payload_files"], "automatic handoff payload changed")
    site.require(not (work / "payload/releases").exists() and not (work / "payload/objects").exists(),
                 "automatic handoff cannot introduce release storage")
    _fetch_pages(record, work, bundle)
    return record


def preflight_auto(expected: str, work: Path, api=None) -> None:
    api = api or store.GitHub()
    site.empty(work)
    record = _fetch_auto_composition(expected, work)
    selected = site.read_json(work / "payload/selection.json")
    snapshot = api.tip()
    current = store.index(api, snapshot)
    snapshot, current = _reconcile_pending(api, snapshot, current, work / "pending-recovery")
    site.require(current["current"] is not None, "automatic publication cannot initialize the site")
    prior = current["current"]
    _, prior_identity = _previous(api, snapshot, prior, work)
    manifest = site.read_json(work / "prior-proof/site/_docs/versions.json")
    _automatic_scope(record, selected, current, manifest)
    _verify_auto_source(selected["source_inputs"]["main"])
    prior_live = _prior_allows_publication(prior_identity, work)
    if not _source_order(manifest["versions"]["main"]["identity"]["source_commit"],
                         selected["source_inputs"]["main"]["source_commit"]):
        site.require(prior_live, "stale automatic candidate cannot reconcile a live mismatch")
        _automatic_ready(False, "A later source is already published; skipping stale candidate.")
        return
    candidate_live = False
    if not prior_live:
        candidate_identity = _candidate_identity(record, work)
        candidate_live = _live_identity(candidate_identity)
        site.require(candidate_live, "current durable composition is not the live site")
        _verify_retained_live_candidate(
            api, snapshot, record, selected, current, manifest, candidate_identity,
            work / "retained-live-candidate")
    plan = {"record": record, "current": current, "snapshot": snapshot, "prior": prior,
            "prior_identity": prior_identity, "automatic": True,
            "previous_archive_sha256": bcr_source.digest(work / "previous-pages/artifact.tar")}
    if candidate_live:
        plan["candidate_live"] = True
    _write_preflight_plan(work, plan)
    _automatic_ready(True, "Verified the signed candidate against the current publication snapshot.")


REQUEST_FIELDS = {
    "compose": {"snapshot_commit", "main_run", "release_record_run", "release_record_sha256", "bootstrap"},
    "publish": {"composition_run", "composition_sha256", "prior_composition", "bootstrap"},
    "rollback": {"target_composition", "snapshot_commit", "prior_composition"},
    "seed": {"composition_run", "composition_sha256", "bootstrap"},
}


def workflow_request(mode: str) -> dict:
    raw = os.environ["DOCS_REQUEST"]
    site.require(len(raw) <= 4096, "docs request is oversized")
    value = json.loads(raw)
    site.require(isinstance(value, dict) and set(value) == REQUEST_FIELDS[mode], "unexpected docs request fields")
    for key, item in value.items():
        if key == "bootstrap":
            validate_bootstrap(item)
        else:
            site.require(isinstance(item, str), "invalid docs request value")
    return value


def workflow_context() -> None:
    site.require(repository_identity.runs_in_donner()
                 and os.environ.get("GITHUB_REF") == "refs/heads/main"
                 and os.environ.get("GITHUB_EVENT_NAME") == "workflow_dispatch",
                 "docs publication runs only through a manual trusted-main workflow")


def command_prepare(args):
    request = workflow_request("compose")
    value = request["snapshot_commit"]
    site.require(value == "none" or site.SHA.fullmatch(value), "snapshot commit must be pinned")
    prepare(args.work, request["main_run"], request["release_record_run"],
            request["release_record_sha256"], None if value == "none" else value,
            bootstrap=request["bootstrap"])


def command_preflight(args):
    request = workflow_request("publish")
    preflight(request["composition_run"], request["composition_sha256"],
              None if request["prior_composition"] == "none" else request["prior_composition"],
              args.work, bootstrap=request["bootstrap"])


def command_rollback_preflight(args):
    request = workflow_request("rollback")
    rollback_preflight(request["target_composition"], request["snapshot_commit"],
                       request["prior_composition"], args.work)


def command_seed(args):
    request = workflow_request("seed")
    seed_recovery(request["composition_run"], request["composition_sha256"],
                  request["bootstrap"], args.work)


def command_finalize(args):
    site.require(args.archive is not None and args.artifact_id is not None, "finalize inputs missing")
    finalize(args.work, args.archive, args.artifact_id)
    digest = bcr_source.digest(args.work / "payload/composition.json")
    output = os.environ.get("GITHUB_OUTPUT")
    if output:
        with open(output, "a", encoding="utf-8") as stream:
            stream.write("record_sha256=" + digest + "\n")
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as output:
            output.write("Composition record SHA-256: `" + digest + "`\n")


def command_promote(args):
    site.require(args.artifact_id is not None, "verified rollback artifact ID required")
    promote(args.work, args.artifact_id)


def command_rollback(args):
    site.require(args.artifact_id is not None, "verified rollback artifact ID required")
    rollback(args.work, int(os.environ["VERIFIED_CANDIDATE_ARTIFACT_ID"]), args.artifact_id)


def main() -> None:
    commands = {"prepare": command_prepare, "finalize": command_finalize,
                "preflight": command_preflight, "promote": command_promote,
                "seed": command_seed, "rollback-preflight": command_rollback_preflight,
                "rollback": command_rollback, "prepare-auto": lambda args: prepare_auto(args.work),
                "finalize-auto": command_finalize,
                "preflight-auto": lambda args: preflight_auto(os.environ["COMPOSITION_SHA256"], args.work),
                "promote-auto": command_promote}
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=commands)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--archive", type=Path)
    parser.add_argument("--artifact-id", type=int)
    args = parser.parse_args()
    if args.operation.endswith("-auto"):
        store.automatic_context()
    else:
        workflow_context()
    commands[args.operation](args)


if __name__ == "__main__":
    main()
