"""The demand class of this run at the turnstile, with the retest rule applied.

admission.classify reads the planner's selection, which compares a pull request with its base.
A pull request that changes a library therefore selects hundreds of targets on every push, also
on a push that only corrects a test after a run that already built everything else. Such a
retest finishes in minutes, because its other actions are cached. This file recognizes it.

A run that is heavy only because of the size of its selection is light when all of this holds:

  * The push before this one was tested on the same base commit as this run.
  * That run's pool job succeeded, native platform build included, so its actions are cached. A
    job that failed or was cancelled may not have finished its build, and does not count.
  * Since that push, at most MAX_CHANGED_FILES files changed, and each is the source file of a
    test. Anything else (a header, a library source, a build file, a script) can reach more
    targets than the target limit allows, which only the planner can tell.
  * The pull request as a whole does not change the workflow or the planner (see below).

Everything that is missing, unreadable or unexpected, an unforeseen error of this check included,
leaves the run heavy, and the log says why.

Why the recorded base commit can be trusted. The planner reads the tested base commit from the
parents of the checked-out merge commit, and the workflow puts it in the name of a step of the
turnstile job. The runner writes that name when the step starts, and the Actions API returns it.
No title, description, commit message or branch name takes part, and a value that is not a full
commit hash is refused. The previous head comes from the push event, which GitHub writes.

A pull request that changes the workflow runs its own version of it, so its step names prove
nothing. A run of such a pull request never counts as a retest: its files are compared with the
base commit, and since the push after the previous run changed only tests, that comparison covers
the previous run too. Such a pull request could also replace this file, as it could always replace
the classifier. That is not a new power: only pull requests that pr-trust accepts reach this job,
and pull requests from forks run on hosted runners without a turnstile.
"""

from __future__ import annotations

import os
import re
import sys
import urllib.parse
from collections.abc import Mapping

import turnstile

admission = turnstile.admission
rate = turnstile.rate

WORKFLOW = "main.yml"
WORKFLOW_PATH = ".github/workflows/main.yml"
TURNSTILE_JOB = "linux-self-hosted-turnstile"
POOL_JOB = "linux-self-hosted"
BUILD_STEP = "Test Linux and macOS with native platform transitions"

# The step name that records the tested base commit: "... (tested base commit: <hash>)".
BASE_MARKER = "tested base commit:"
_BASE_PATTERN = re.compile(re.escape(BASE_MARKER) + r" ([0-9a-f]{40})\)$")
_COMMIT = re.compile(r"[0-9a-f]{40}")

# A test source reaches only its test, the platform variants of it and the suites that hold them,
# so this few files select far fewer targets than a library source does.
MAX_CHANGED_FILES = 2
_TEST_SOURCE = re.compile(r"(?:_|ref)tests?\.cc$")

# What decides the step names and the selection: the workflows, their actions and the planner.
WORKFLOW_PREFIXES = (".github/", "tools/ci/")
# The compare API returns at most this many files and does not say that it left some out.
COMPARE_FILE_LIMIT = 300


class NotARetest(Exception):
    """Why this run does not count as a retest."""


def _commit(value, what):
    if not isinstance(value, str) or not _COMMIT.fullmatch(value) or not value.strip("0"):
        raise NotARetest(f"{what} is not known")
    return value


def _records(payload, key, what):
    """The list of objects under `key`, all of them: a partial page is refused."""
    listed = payload.get(key) if isinstance(payload, dict) else None
    if not isinstance(listed, list) or not all(isinstance(item, dict) for item in listed):
        raise NotARetest(f"{what} cannot be read")
    total = payload.get("total_count", len(listed))
    if total != len(listed):
        raise NotARetest(f"{what} is not complete")
    return listed


def previous_run(payload, me, repository, head):
    """The id of the newest other pull request run of the workflow on the previous head."""
    ids = []
    for run in _records(payload, "workflow_runs", "the list of runs of the previous push"):
        source = run.get("head_repository")
        if (isinstance(run.get("id"), int) and run["id"] != me
                and run.get("event") == "pull_request" and run.get("path") == WORKFLOW_PATH
                and run.get("head_sha") == head
                and isinstance(source, dict) and source.get("full_name") == repository):
            ids.append(run["id"])
    if not ids:
        raise NotARetest("the previous push has no run of this workflow")
    return max(ids)


def _only(records, matches, what):
    found = [record for record in records if matches(record.get("name"))]
    if len(found) != 1:
        raise NotARetest(f"the previous run has {len(found)} of {what}, not one")
    return found[0]


def _steps(job):
    return _records({"steps": job.get("steps")}, "steps", "the step list of the previous run")


def check_previous_jobs(payload, base):
    """Raises unless the previous run finished its build on the base commit `base`."""
    jobs = _records(payload, "jobs", "the job list of the previous run")
    gate = _only(jobs, TURNSTILE_JOB.__eq__, "the turnstile job")
    record = _only(_steps(gate), lambda name: isinstance(name, str) and BASE_MARKER in name,
                   "the step that records the base commit")
    recorded = _BASE_PATTERN.search(record["name"])
    if not recorded or record.get("conclusion") != "success":
        raise NotARetest("the base commit of the previous run cannot be read")
    if recorded.group(1) != base:
        raise NotARetest("the previous run tested another base commit")
    pool = _only(jobs, POOL_JOB.__eq__, "the pool job")
    build = _only(_steps(pool), BUILD_STEP.__eq__, "the native platform build")
    if pool.get("conclusion") != "success" or build.get("conclusion") != "success":
        raise NotARetest("the previous run did not finish its build with success")


def _changed_files(payload, what):
    files = _records({"files": payload.get("files") if isinstance(payload, dict) else None},
                     "files", what)
    if len(files) >= COMPARE_FILE_LIMIT:
        raise NotARetest(f"{what} is too long to be complete")
    if not all(isinstance(item.get("filename"), str) for item in files):
        raise NotARetest(f"{what} cannot be read")
    return files


def check_push(payload):
    """Raises unless the push only changed the sources of a few tests."""
    files = _changed_files(payload, "the list of files changed since the previous run")
    if payload.get("status") not in ("ahead", "identical"):
        raise NotARetest("the push does not continue the commit of the previous run")
    if len(files) > MAX_CHANGED_FILES:
        raise NotARetest(f"{len(files)} files changed since the previous run, "
                         f"more than {MAX_CHANGED_FILES}")
    for item in files:
        if item.get("status") != "modified" or not _TEST_SOURCE.search(item["filename"]):
            raise NotARetest("the push changed more than the sources of existing tests")
    return len(files)


def check_pull_request(payload):
    """Raises when the pull request changes what decides its step names or its selection."""
    for item in _changed_files(payload, "the list of files of the pull request"):
        names = (item["filename"], item.get("previous_filename") or "")
        if any(str(name).startswith(WORKFLOW_PREFIXES) for name in names):
            raise NotARetest("the pull request changes the workflow or the planner")


def retest_reason(environ: Mapping[str, str], client) -> str:
    """Why this run is a retest; raises NotARetest, or an API error, when it is not."""
    base = _commit(environ.get("TESTED_BASE"), "the tested base commit")
    before = _commit(environ.get("PREVIOUS_HEAD"), "the previous head commit")
    head = _commit(environ.get("HEAD"), "the head commit")
    repository = environ["GITHUB_REPOSITORY"]
    api = (environ.get("GITHUB_API_URL") or "https://api.github.com") + "/repos/" + repository

    query = urllib.parse.urlencode({"head_sha": before, "event": "pull_request", "per_page": 100})
    runs = client.get_json(f"{api}/actions/workflows/{WORKFLOW}/runs?{query}")
    previous = previous_run(runs, int(environ["GITHUB_RUN_ID"]), repository, before)
    check_previous_jobs(client.get_json(f"{api}/actions/runs/{previous}/jobs?per_page=100"), base)
    changed = check_push(client.get_json(f"{api}/compare/{before}...{head}"))
    check_pull_request(client.get_json(f"{api}/compare/{base}...{head}"))
    return (f"run {previous} finished its build on the same base commit, and {changed} test "
            "sources changed since")


def classify(environ: Mapping[str, str], client) -> admission.Verdict:
    """admission.classify_environment, made light for a retest."""
    verdict = admission.classify_environment(environ)
    if not verdict.only_large:
        return verdict
    try:
        return admission.Verdict(admission.LIGHT, retest_reason(environ, client))
    except NotARetest as error:
        why = str(error)
    except (rate.ApiError, rate.RateLimited) as error:
        why = f"the Actions API did not answer ({type(error).__name__})"
    except (KeyError, ValueError) as error:
        why = f"this run's own environment cannot be read ({type(error).__name__})"
    except Exception as error:  # Such as a connection cut while an error's body is read.
        why = f"the check stopped with an unexpected error ({type(error).__name__})"
    return admission.Verdict(admission.HEAVY, f"{verdict.reason}; not a retest: {why}")


def main() -> int:
    verdict = classify(os.environ, rate.ApiClient(os.environ.get("TURNSTILE_TOKEN") or ""))
    # The workflow takes standard output as the class, so the reason goes to the log only.
    print(verdict.cls)
    print(f"turnstile: this run is {verdict.cls}: {verdict.reason}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
