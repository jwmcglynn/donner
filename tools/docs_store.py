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
import time
from urllib.parse import quote

from tools import docs_site as site
from tools import repository_identity
from tools.ci import github_rate_limit

REPO = "repos/" + repository_identity.current_name()
REMOTE_URL = "https://github.com/" + repository_identity.current_name() + ".git"
BRANCH = "docs-snapshots"
CHUNK = 40 * 1024 * 1024
MAX_CONTROL = 64 * 1024 * 1024
RAW_CHUNK = 16 * 1024 * 1024
TIP_CONFIRM_ATTEMPTS = 6
TIP_CONFIRM_BACKOFF_SECONDS = 1.0


def automatic_context() -> None:
    site.require(repository_identity.runs_in_donner()
                 and os.environ.get("GITHUB_REF") == "refs/heads/main"
                 and os.environ.get("GITHUB_EVENT_NAME") == "workflow_run"
                 and os.environ.get("GITHUB_WORKFLOW_REF") ==
                     repository_identity.current_name()
                     + "/.github/workflows/deploy_docs.yaml@refs/heads/main"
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


def _git_env(remote_url: str) -> tuple[dict[str, str], list[str]]:
    env = {key: os.environ[key] for key in (
        "PATH", "HOME", "TMPDIR", "SSL_CERT_FILE", "SSL_CERT_DIR", "GIT_SSL_CAINFO")
        if key in os.environ}
    env.update({
        "GIT_TERMINAL_PROMPT": "0",
        "GIT_NO_LAZY_FETCH": "1",
        "GIT_CONFIG_GLOBAL": os.devnull,
        "GIT_CONFIG_NOSYSTEM": "1",
        "GIT_AUTHOR_NAME": "github-actions[bot]",
        "GIT_AUTHOR_EMAIL": "41898282+github-actions[bot]@users.noreply.github.com",
        "GIT_COMMITTER_NAME": "github-actions[bot]",
        "GIT_COMMITTER_EMAIL": "41898282+github-actions[bot]@users.noreply.github.com",
    })
    extra_secrets: list[str] = []
    config_entries: list[tuple[str, str]] = [("pack.window", "0")]
    if remote_url.startswith("https://"):
        token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
        site.require(bool(token), "GitHub token required for snapshot push")
        basic = base64.b64encode(f"x-access-token:{token}".encode("utf-8")).decode("ascii")
        config_entries.append(("http.https://github.com/.extraheader", f"Authorization: Basic {basic}"))
        extra_secrets = [token, basic]
    env["GIT_CONFIG_COUNT"] = str(len(config_entries))
    for index, (key, value) in enumerate(config_entries):
        env[f"GIT_CONFIG_KEY_{index}"] = key
        env[f"GIT_CONFIG_VALUE_{index}"] = value
    return env, extra_secrets


def _run_git(args: list[str], *, cwd: Path, env: dict[str, str], extra_secrets: list[str],
             label: str, input_bytes: bytes | None = None, timeout: int = 300) -> bytes:
    try:
        result = subprocess.run(
            ["git", *args],
            cwd=cwd,
            env=env,
            input=input_bytes,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        raise ValueError(f"Git snapshot {label} outcome is unknown") from None
    if result.returncode:
        combined = " ".join(
            ((result.stderr or b"") + b" " + (result.stdout or b"")).decode("utf-8", errors="replace").split())
        for secret in sorted(extra_secrets, key=len, reverse=True):
            if secret:
                combined = combined.replace(secret, "[REDACTED]")
        raise ValueError(f"Git snapshot {label} failed: {_safe_diagnostic(combined, None)}")
    return result.stdout


def _check_path_collisions(existing_paths: set[str], new_paths: set[str]) -> None:
    all_paths = existing_paths | new_paths
    directories: set[str] = set()
    for path in all_paths:
        parts = path.split("/")
        for depth in range(1, len(parts)):
            directories.add("/".join(parts[:depth]))
    site.require(not (all_paths & directories), "conflicting file and directory paths")


class GitHub:
    def __init__(self, remote_url: str = REMOTE_URL) -> None:
        site.require(remote_url == REMOTE_URL or remote_url.startswith("file://"),
                     "invalid snapshot remote URL")
        self.remote_url = remote_url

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

    def push_commit(self, expected: str | None, files: dict[str, bytes]) -> str:
        site.require(expected is None or bool(site.SHA.fullmatch(expected)), "invalid snapshot commit")
        site.require(bool(files), "empty snapshot commit")
        for name in files:
            safe = site.safe_path(name)
            site.require(safe == name and (
                name == "index.json" or name.startswith(("objects/", "compositions/", "releases/"))),
                "invalid store namespace")
        _check_path_collisions(set(), set(files))
        env, extra_secrets = _git_env(self.remote_url)
        with tempfile.TemporaryDirectory() as temp:
            repo = Path(temp) / "snapshot.git"
            _run_git(["init", "--bare", str(repo)], cwd=Path(temp), env=env,
                     extra_secrets=extra_secrets, label="init")
            _run_git(["config", "pack.window", "0"], cwd=repo, env=env,
                     extra_secrets=extra_secrets, label="config")
            if expected is not None:
                _run_git(["fetch", "--no-tags", "--depth=1", "--filter=blob:none", "--",
                          self.remote_url, expected],
                         cwd=repo, env=env, extra_secrets=extra_secrets, label="fetch")
                fetched = _require_sha(
                    _run_git(["rev-parse", "--verify", "FETCH_HEAD^{commit}"],
                             cwd=repo, env=env, extra_secrets=extra_secrets,
                             label="rev-parse").decode("utf-8").strip(),
                    "invalid fetched snapshot commit")
                site.require(fetched == expected, "fetched snapshot commit differs")
                _run_git(["read-tree", expected], cwd=repo, env=env,
                         extra_secrets=extra_secrets, label="read-tree")
                listed = _run_git(["ls-files", "-z"], cwd=repo, env=env,
                                  extra_secrets=extra_secrets, label="ls-files").decode("utf-8")
                existing_paths = {entry for entry in listed.split("\0") if entry}
                _check_path_collisions(existing_paths, set(files))
            index_lines: list[str] = []
            for name, content in sorted(files.items()):
                blob_sha = _require_sha(
                    _run_git(["hash-object", "-w", "--stdin"], cwd=repo, env=env,
                             extra_secrets=extra_secrets, label="hash-object",
                             input_bytes=content).decode("utf-8").strip(),
                    "invalid local snapshot blob")
                index_lines.append(f"100644 blob {blob_sha}\t{name}\n")
            _run_git(["update-index", "--index-info"], cwd=repo, env=env,
                     extra_secrets=extra_secrets, label="update-index",
                     input_bytes="".join(index_lines).encode("utf-8"))
            tree_sha = _require_sha(
                _run_git(["write-tree", "--missing-ok"], cwd=repo, env=env,
                         extra_secrets=extra_secrets, label="write-tree").decode("utf-8").strip(),
                "invalid created snapshot tree")
            commit_args = ["commit-tree", tree_sha, *(["-p", expected] if expected else []),
                           "-m", "Retain verified documentation composition"]
            commit_sha = _require_sha(
                _run_git(commit_args, cwd=repo, env=env, extra_secrets=extra_secrets,
                         label="commit-tree").decode("utf-8").strip(),
                "invalid created snapshot commit")
            site.require(self.tip() == expected, "snapshot branch advanced before activation")
            lease = f"--force-with-lease=refs/heads/{BRANCH}:{expected or ''}"
            _run_git(["push", "--no-thin", "--porcelain", lease, "--", self.remote_url,
                      f"{commit_sha}:refs/heads/{BRANCH}"],
                     cwd=repo, env=env, extra_secrets=extra_secrets, label="push")
            return commit_sha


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


def _confirm_tip(api: GitHub, expected: str | None, created_sha: str) -> None:
    """Confirm the REST ref tip reflects the newly pushed commit, tolerating brief read lag."""
    for attempt in range(TIP_CONFIRM_ATTEMPTS):
        observed = api.tip()
        if observed == created_sha:
            return
        if observed != expected or attempt + 1 == TIP_CONFIRM_ATTEMPTS:
            break
        time.sleep(TIP_CONFIRM_BACKOFF_SECONDS * (attempt + 1))
    site.require(False, "snapshot activation is unconfirmed")


def commit(api: GitHub, expected: str | None, payload: Path, new_index: dict) -> str:
    site.require(api.tip() == expected, "snapshot branch advanced before write")
    api.require_protection()
    files: dict[str, bytes] = {}
    for path in sorted(payload.rglob("*")):
        if path.is_dir():
            continue
        site.require(not path.is_symlink() and path.stat().st_size <= CHUNK, "unsafe storage payload")
        name = site.safe_path(path.relative_to(payload).as_posix())
        site.require(name.startswith(("objects/", "compositions/", "releases/")), "invalid store namespace")
        data = path.read_bytes()
        if expected is not None:
            try:
                previous = api.file(expected, name)
            except ValueError as error:
                site.require(str(error).endswith("(404)"), "cannot inspect existing storage object")
            else:
                site.require(previous == data, "immutable storage entry would change")
                continue
        files[name] = data
    files["index.json"] = site.canonical(new_index)
    created_sha = _require_sha(api.push_commit(expected, files), "invalid created snapshot commit")
    _confirm_tip(api, expected, created_sha)
    return created_sha
