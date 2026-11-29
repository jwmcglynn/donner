"""Bounded, content-addressed documentation storage on a data-only Git branch."""
from __future__ import annotations

import base64
import gzip
import hashlib
import io
import math
import os
import json
import re
from pathlib import Path
import subprocess
import tempfile
from urllib.parse import quote

from tools import docs_site as site
from tools.ci import github_rate_limit

REPO = "repos/jwmcglynn/donner"
BRANCH = "docs-snapshots"
CHUNK = 40 * 1024 * 1024
MAX_CONTROL = 64 * 1024 * 1024
RAW_CHUNK = 16 * 1024 * 1024


def automatic_context() -> None:
    site.require(os.environ.get("GITHUB_REPOSITORY") == "jwmcglynn/donner"
                 and os.environ.get("GITHUB_REF") == "refs/heads/main"
                 and os.environ.get("GITHUB_EVENT_NAME") == "workflow_run"
                 and os.environ.get("GITHUB_WORKFLOW_REF") ==
                     "jwmcglynn/donner/.github/workflows/deploy_docs.yaml@refs/heads/main"
                 and bool(site.SHA.fullmatch(os.environ.get("GITHUB_SHA", ""))),
                 "automatic docs require the trusted main workflow-run context")


def deployment_environment() -> str:
    if os.environ.get("GITHUB_EVENT_NAME") == "workflow_run":
        automatic_context()
        return "github-pages-main"
    return "github-pages"


def _owner_review_required(environment: dict) -> bool:
    rules = [rule for rule in environment.get("protection_rules", [])
             if rule.get("type") == "required_reviewers"]
    if len(rules) != 1 or rules[0].get("prevent_self_review") is not False:
        return False
    reviewers = [(entry.get("type"), entry.get("reviewer", {}).get("login"),
                  entry.get("reviewer", {}).get("id")) for entry in rules[0].get("reviewers", [])]
    return reviewers == [("User", "jwmcglynn", 103489)]


def _safe_diagnostic(value: str, data: dict | None) -> str:
    secrets = {os.environ.get(name, "") for name in
               ("GH_TOKEN", "GITHUB_TOKEN", "ACTIONS_ID_TOKEN_REQUEST_TOKEN")}
    secrets.update(value for key, value in (data or {}).items()
                   if isinstance(value, str) and any(word in key.lower() for word in ("token", "secret", "password")))
    for secret in sorted(secrets, key=len, reverse=True):
        if secret:
            value = value.replace(secret, "[REDACTED]")
    value = re.sub(r"(?:github_pat_|gh[pousr]_)[A-Za-z0-9_]+|eyJ[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+",
                   "[REDACTED]", value)
    return json.dumps(value[:1024], ensure_ascii=True).replace(":", "\\u003a")


def _validation_details(errors, data: dict | None) -> list[str]:
    if not isinstance(errors, list):
        return []
    details = []
    for error in errors[:8]:
        if isinstance(error, dict):
            details.extend(key + "=" + _safe_diagnostic(error[key], data) for key in ("resource", "field", "code")
                           if isinstance(error.get(key), str))
    return details


def _failure_detail(payload: bytes, stderr: bytes, data: dict | None) -> str:
    status = re.search(rb"HTTP ([1-5][0-9]{2})", stderr)
    details = ["HTTP " + status[1].decode() if status else "HTTP status unavailable"]
    try:
        value = json.loads(payload) if len(payload) <= 65536 else {}
    except (ValueError, UnicodeError):
        value = {}
    if isinstance(value, dict):
        if isinstance(value.get("message"), str):
            details.append("message=" + _safe_diagnostic(value["message"], data))
        details.extend(_validation_details(value.get("errors"), data))
    if len(details) == 1 and stderr:
        details.append("diagnostic=" + _safe_diagnostic(stderr.decode("utf-8", errors="replace"), data))
    return "; ".join(details)[:4096]


class GitHub:
    def call(self, endpoint: str, method: str = "GET", data: dict | None = None,
             raw: bool = False, maximum: int = MAX_CONTROL) -> object:
        args = ["gh", "api", endpoint, "--method", method]
        if raw:
            args += ["-H", "Accept: application/vnd.github.raw"]
        with tempfile.TemporaryFile() as output:
            def restart() -> None:
                output.seek(0)
                output.truncate()
            # A rate-limit refusal is repeated after the reset (bounded); the request was not
            # applied, so repeating a write is safe.
            try:
                result = github_rate_limit.run_gh(
                    args + (["--input", "-"] if data is not None else []),
                    input=site.canonical(data) if data is not None else None, stdout=output,
                    timeout=180, check=False, runner=subprocess.run, prepare=restart,
                    echo_stderr=False, label="docs " + method + " " + endpoint.split("?")[0])
            except github_rate_limit.RateLimitExhausted:
                raise ValueError("GitHub API rate limit outlasted the wait: "
                                 + endpoint.split("?")[0]) from None
            except (OSError, subprocess.SubprocessError):
                raise ValueError("GitHub request outcome is unknown: " + endpoint.split("?")[0]) from None
            if result.returncode:
                output.seek(0)
                detail = _failure_detail(output.read(65537), result.stderr or b"", data)
                raise ValueError("GitHub request failed: " + method + " " + endpoint.split("?")[0]
                                 + "; " + detail
                                 + (" (404)" if b"HTTP 404" in result.stderr else ""))
            site.require(output.tell() <= maximum, "GitHub response is oversized")
            output.seek(0)
            payload = output.read(maximum + 1)
        return payload if raw else json.loads(payload)

    def tip(self) -> str | None:
        try:
            value = self.call(REPO + "/git/ref/heads/" + BRANCH)
        except ValueError as error:
            if str(error).endswith("(404)"):
                return None
            raise
        sha = value["object"]["sha"]
        site.require(site.SHA.fullmatch(sha), "invalid snapshot commit")
        return sha

    def require_protection(self) -> None:
        rules = self.call(REPO + "/rules/branches/" + BRANCH)
        site.require(isinstance(rules, list) and {"deletion", "non_fast_forward"}
                     <= {rule.get("type") for rule in rules},
                     "docs-snapshots needs active deletion and non-fast-forward protection")
        name = deployment_environment()
        environment = self.call(REPO + "/environments/" + name)
        reviewers = [rule for rule in environment.get("protection_rules", [])
                     if rule.get("type") == "required_reviewers"]
        if name == "github-pages":
            site.require(isinstance(environment.get("can_admins_bypass"), bool) and _owner_review_required(environment),
                         "github-pages required reviewers must name only its owner, with an explicit administrator bypass setting")
        else:
            site.require(isinstance(environment.get("can_admins_bypass"), bool) and not reviewers,
                         "github-pages-main needs automatic approval and an explicit administrator bypass setting")
        policy = environment.get("deployment_branch_policy") or {}
        site.require(policy == {"protected_branches": False, "custom_branch_policies": True},
                     "github-pages needs an explicit main-only branch policy")
        branches = self.call(REPO + "/environments/" + name + "/deployment-branch-policies")
        selected = branches.get("branch_policies", [])
        site.require(branches.get("total_count") == 1 and len(selected) == 1
                     and selected[0].get("name") == "main" and selected[0].get("type") == "branch",
                     "github-pages must allow only the main branch")

    def file(self, commit: str, name: str) -> bytes:
        site.require(site.SHA.fullmatch(commit), "invalid snapshot commit")
        site.safe_path(name)
        return self.call(REPO + "/contents/" + quote(name, safe="/") + "?ref=" + commit, raw=True)


def index(api: GitHub, expected: str | None) -> dict:
    site.require(api.tip() == expected, "snapshot branch advanced")
    if expected is None:
        return {"schema": 1, "releases": {}, "current": None, "previous": None}
    return read_index(api, expected)


def read_index(api: GitHub, commit: str) -> dict:
    site.require(bool(site.SHA.fullmatch(commit)), "invalid pinned snapshot commit")
    value = json.loads(api.file(commit, "index.json"))
    fields = {"schema", "releases", "current", "previous"}
    site.require(set(value) in (fields, fields | {"pending"})
                 and value["schema"] == 1 and isinstance(value["releases"], dict)
                 and len(value["releases"]) <= site.MAX_VERSIONS, "invalid snapshot index")
    for key in ("current", "previous"):
        site.require(value[key] is None or site.DIGEST.fullmatch(value[key]), "invalid composition ID")
    if "pending" in value:
        pending = value["pending"]
        site.require(isinstance(pending, str) and bool(site.DIGEST.fullmatch(pending))
                     and value["current"] is not None and pending != value["current"],
                     "invalid pending composition ID")
    return value


def split_archive(archive: Path, payload: Path) -> dict:
    site.require(0 < archive.stat().st_size <= site.MAX_SITE, "archive exceeds storage limit")
    parts = []
    with archive.open("rb") as source:
        while raw := source.read(RAW_CHUNK):
            compressed = io.BytesIO()
            with gzip.GzipFile(fileobj=compressed, mode="wb", mtime=0) as zipper:
                zipper.write(raw)
            data = compressed.getvalue()
            site.require(len(data) <= CHUNK, "compressed chunk exceeds storage limit")
            compressed_sha = site.digest(data)
            name = f"objects/{compressed_sha}/0000.part"
            path = payload / name
            path.parent.mkdir(parents=True, exist_ok=True)
            if path.exists():
                site.require(path.read_bytes() == data, "stored chunk collision")
            else:
                path.write_bytes(data)
            parts.append({"path": name, "sha256": compressed_sha, "size": len(data),
                          "raw_sha256": site.digest(raw), "raw_size": len(raw)})
    return {"schema": 2, "sha256": _file_digest(archive), "size": archive.stat().st_size,
            "chunks": parts}


def _file_digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def _validate_archive_v1(record: dict) -> None:
    site.require(set(record) == {"sha256", "size", "compressed_sha256", "chunks"},
                 "unexpected stored archive fields")
    site.require(site.DIGEST.fullmatch(record["sha256"])
                 and site.DIGEST.fullmatch(record["compressed_sha256"])
                 and type(record["size"]) is int and 0 < record["size"] <= site.MAX_SITE,
                 "invalid stored archive")
    site.require(isinstance(record["chunks"], list) and 0 < len(record["chunks"]) <= 32,
                 "invalid stored chunks")
    for number, part in enumerate(record["chunks"]):
        name = f"objects/{record['compressed_sha256']}/{number:04}.part"
        site.require(set(part) == {"path", "sha256", "size"} and part["path"] == name
                     and site.DIGEST.fullmatch(part["sha256"])
                     and type(part["size"]) is int and 0 < part["size"] <= CHUNK,
                     "invalid stored chunk")


def validate_archive(record: dict) -> None:
    if "schema" not in record:
        _validate_archive_v1(record)
        return
    site.require(set(record) == {"schema", "sha256", "size", "chunks"} and record["schema"] == 2,
                 "unexpected stored archive format")
    site.require(bool(site.DIGEST.fullmatch(record["sha256"])) and type(record["size"]) is int
                 and 0 < record["size"] <= site.MAX_SITE and isinstance(record["chunks"], list)
                 and 0 < len(record["chunks"]) <= math.ceil(site.MAX_SITE / RAW_CHUNK),
                 "invalid stored archive")
    for part in record["chunks"]:
        site.require(set(part) == {"path", "sha256", "size", "raw_sha256", "raw_size"}
                     and bool(site.DIGEST.fullmatch(part["sha256"]))
                     and part["path"] == f"objects/{part['sha256']}/0000.part"
                     and bool(site.DIGEST.fullmatch(part["raw_sha256"]))
                     and type(part["size"]) is int and 0 < part["size"] <= CHUNK
                     and type(part["raw_size"]) is int and 0 < part["raw_size"] <= RAW_CHUNK,
                     "invalid stored chunk")
    site.require(sum(part["raw_size"] for part in record["chunks"]) == record["size"],
                 "stored raw chunk sizes differ")


def restore(record: dict, output: Path, read) -> None:
    validate_archive(record)
    if "schema" not in record:
        _restore_v1(record, output, read)
        return
    site.require(not output.exists(), "restore output already exists")
    with output.open("xb") as destination:
        for part in record["chunks"]:
            data = read(part["path"])
            site.require(len(data) == part["size"] and site.digest(data) == part["sha256"],
                         "stored chunk changed")
            with gzip.GzipFile(fileobj=io.BytesIO(data)) as source:
                raw = source.read(part["raw_size"] + 1)
            site.require(len(raw) == part["raw_size"] and site.digest(raw) == part["raw_sha256"],
                         "stored raw chunk changed")
            destination.write(raw)
    site.require(output.stat().st_size == record["size"] and _file_digest(output) == record["sha256"],
                 "restored archive changed")


def _restore_v1(record: dict, output: Path, read) -> None:
    validate_archive(record)
    site.require(not output.exists(), "restore output already exists")
    with tempfile.TemporaryFile() as compressed:
        for part in record["chunks"]:
            data = read(part["path"])
            site.require(len(data) == part["size"] and site.digest(data) == part["sha256"],
                         "stored chunk changed")
            compressed.write(data)
        compressed.seek(0)
        site.require(hashlib.file_digest(compressed, "sha256").hexdigest() == record["compressed_sha256"],
                     "compressed archive changed")
        compressed.seek(0)
        with gzip.GzipFile(fileobj=compressed) as source, output.open("xb") as destination:
            total = 0
            while block := source.read(1024 * 1024):
                total += len(block)
                site.require(total <= record["size"], "stored archive expands beyond its limit")
                destination.write(block)
    site.require(output.stat().st_size == record["size"] and _file_digest(output) == record["sha256"],
                 "restored archive changed")


def _require_sha(value: object, message: str) -> str:
    site.require(isinstance(value, str) and bool(site.SHA.fullmatch(value)), message)
    return value


def _existing_subtree_sha(api: GitHub, expected: str, path: str) -> str | None:
    try:
        resp = api.call(REPO + "/git/trees/" + expected + ":" + quote(path, safe="/"))
    except ValueError as error:
        if str(error).endswith("(404)"):
            return None
        raise
    sha = resp.get("sha") if isinstance(resp, dict) else None
    return _require_sha(sha, "invalid snapshot subtree")


def _root_subtrees(api: GitHub, root_tree: str, touched: set[str]) -> dict[str, str]:
    listing = api.call(REPO + "/git/trees/" + root_tree)
    site.require(isinstance(listing, dict) and listing.get("truncated") is False
                 and isinstance(listing.get("tree"), list),
                 "invalid or truncated snapshot root tree listing")
    subtrees: dict[str, str] = {}
    for entry in listing["tree"]:
        name = entry.get("path") if isinstance(entry, dict) else None
        if name not in touched:
            continue
        site.require(entry.get("type") == "tree", "snapshot root entry conflicts with directory")
        subtrees[name] = _require_sha(entry.get("sha"), "invalid snapshot root subtree")
    return subtrees


def _partition_files(files: dict[str, str]) -> tuple[dict[str, str], dict[str, dict[str, str]]]:
    blobs: dict[str, str] = {}
    subdirs: dict[str, dict[str, str]] = {}
    for path, sha in files.items():
        if "/" not in path:
            blobs[path] = sha
        else:
            head, tail = path.split("/", 1)
            subdirs.setdefault(head, {})[tail] = sha
    return blobs, subdirs


def _child_base_tree(api: GitHub, expected: str | None, base_tree: str | None,
                     prefix: str, head: str, root_children: dict[str, str]) -> str | None:
    if not expected or not base_tree:
        return None
    if not prefix:
        return root_children.get(head)
    return _existing_subtree_sha(api, expected, f"{prefix}/{head}")


def _write_tree(api: GitHub, expected: str | None, base_tree: str | None,
                prefix: str, files: dict[str, str]) -> str:
    blobs, subdirs = _partition_files(files)
    site.require(not (set(blobs) & set(subdirs)), "conflicting file and directory paths")
    root_children = (_root_subtrees(api, base_tree, set(subdirs))
                     if (not prefix and subdirs and base_tree) else {})
    tree_entries = [{"path": name, "mode": "100644", "type": "blob", "sha": sha}
                    for name, sha in sorted(blobs.items())]
    for head in sorted(subdirs):
        child_prefix = f"{prefix}/{head}" if prefix else head
        child_base = _child_base_tree(api, expected, base_tree, prefix, head, root_children)
        child_sha = _write_tree(api, expected, child_base, child_prefix, subdirs[head])
        tree_entries.append({"path": head, "mode": "040000", "type": "tree", "sha": child_sha})
    tree_entries.sort(key=lambda entry: entry["path"])
    payload: dict[str, object] = {"tree": tree_entries}
    if base_tree is not None:
        payload["base_tree"] = base_tree
    created = api.call(REPO + "/git/trees", "POST", payload)
    sha = created.get("sha") if isinstance(created, dict) else None
    return _require_sha(sha, "invalid created snapshot tree")


def commit(api: GitHub, expected: str | None, payload: Path, new_index: dict) -> str:
    site.require(api.tip() == expected, "snapshot branch advanced before write")
    api.require_protection()
    files: dict[str, str] = {}
    for path in sorted(payload.rglob("*")):
        if path.is_dir():
            continue
        site.require(not path.is_symlink() and path.stat().st_size <= CHUNK, "unsafe storage payload")
        name = site.safe_path(path.relative_to(payload).as_posix())
        site.require(name.startswith(("objects/", "compositions/", "releases/")), "invalid store namespace")
        if expected is not None:
            try:
                previous = api.file(expected, name)
            except ValueError as error:
                site.require(str(error).endswith("(404)"), "cannot inspect existing storage object")
            else:
                site.require(previous == path.read_bytes(), "immutable storage entry would change")
                continue
        blob = api.call(REPO + "/git/blobs", "POST", {
            "encoding": "base64", "content": base64.b64encode(path.read_bytes()).decode()})
        files[name] = blob["sha"]
    blob = api.call(REPO + "/git/blobs", "POST", {"encoding": "utf-8", "content": site.canonical(new_index).decode()})
    files["index.json"] = blob["sha"]
    base_tree = (_require_sha(api.call(REPO + "/git/commits/" + expected)["tree"]["sha"],
                              "invalid snapshot root tree")
                 if expected else None)
    tree_sha = _write_tree(api, expected, base_tree, "", files)
    created = api.call(REPO + "/git/commits", "POST", {
        "message": "Retain verified documentation composition", "tree": tree_sha,
        "parents": [expected] if expected else []})
    site.require(api.tip() == expected, "snapshot branch advanced before activation")
    if expected:
        api.call(REPO + "/git/refs/heads/" + BRANCH, "PATCH", {"sha": created["sha"], "force": False})
    else:
        api.call(REPO + "/git/refs", "POST", {"ref": "refs/heads/" + BRANCH, "sha": created["sha"]})
    site.require(api.tip() == created["sha"], "snapshot activation is unconfirmed")
    return created["sha"]
