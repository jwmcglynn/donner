"""The remote-execution turnstile's wait loop: fetch Actions API pages, apply admission.py.

admission.py owns who may take a slot. This file owns how often to ask and what each ask
costs, because every workflow in the repository shares one hourly API budget with it. A
burst of waiting runs used to poll every 30 seconds, each poll listing every active run of the
pool workflows and fetching each one's job list, so the cost grew with waiters times active
runs and exhausted the budget for unrelated steps. The loop now:

  * Confirms free capacity after the short confirmation interval rather than a base interval.
    A clear poll is followed by exactly one confirming poll (see _after_admit) wherever the
    run is in the queue, so the usual clear, clear, admit path makes the same requests as
    before, only sooner. A confirming poll that finds the pool blocked again now comes after
    the short interval too, so a run flapping between clear and blocked polls more often than
    before, but each such cycle is still one short wait followed by a full blocked interval.
  * Polls at the base interval only at the head of the queue. A run that needs N slot releases
    before it can be admitted waits N base intervals between polls, up to the maximum
    interval. This trades a little admission latency far back in the queue (several runners
    can finish within one interval) for a poll rate that no longer grows with the queue.
  * Remembers runs whose pool jobs finished, per run attempt. Such a run holds no slot until
    it is rerun, which shows as a new attempt, so its job list is not fetched again. During a
    backlog most active runs are waiting for other runners with their pool job long finished.
  * Sends conditional requests (ETags). An unchanged page answers 304, which GitHub does not
    count against the budget.
  * Waits for the reset when the budget is exhausted or nearly so, instead of polling into
    refusals, and keeps the gate closed meanwhile. The reserve leaves room for steps that make
    a few calls and cannot wait as long as the turnstile can.

The safety deadline is unchanged: past it the turnstile proceeds (fail-open) rather than block.
Inputs arrive through TURNSTILE_* environment variables set by action.yml.

`turnstile.py verify-rerun` is the fail-closed, one-shot counterpart used as the first step of a
rerun pool job. A whole-workflow rerun may use a successful turnstile that its own attempt
performed. A targeted job rerun has only an inherited success, which the Actions API lists again
under the new attempt, so the verifier tells the two apart by when the wait ran (see
admission.ran_in_attempt). The inherited case must observe free capacity twice before it does any
remote-execution work. It never loops on the constrained runner.
"""

from __future__ import annotations

import importlib.util
import math
import os
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable, Mapping

_HERE = Path(__file__).absolute().parent
# Every caller's checkout holds the shared helper too: the rerun step's sparse checkout names it.
sys.path.insert(0, str(_HERE.parents[2] / "tools" / "ci"))
import github_rate_limit as rate  # noqa: E402


def _load_admission():
    spec = importlib.util.spec_from_file_location("turnstile_admission", _HERE / "admission.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


admission = _load_admission()

STATUSES = ("queued", "in_progress", "requested", "waiting", "pending")
PAGE_SIZE = 100


# What a refused rerun shows on the run page, beside the reason in the step log.
RERUN_REFUSED = ("Pool admission could not be confirmed for this rerun, so the job stopped before "
                 "checkout. Rerun the whole workflow: it waits for a pool slot on a hosted runner.")


def _log(message: str) -> None:
    # Flushed, so a long wait shows each poll in the live job log rather than at exit.
    print(message, flush=True)


class _WaitState:
    """What one wait remembers between polls."""

    def __init__(self) -> None:
        self.clear_observations = 0
        self.failures = 0
        self.last_blockers = ""


def reserve(window: rate.RateLimit) -> int:
    """Requests the turnstile leaves unused for other steps: a tenth of the limit, at least 50."""
    return max(50, (window.limit or 0) // 10)


def poll_interval(base: float, maximum: float, deficit: int) -> float:
    """Seconds until the next poll for a run that needs `deficit` slot releases."""
    return float(min(maximum, base * max(1, deficit)))


DEFAULT_CONFIRM_SECONDS = 10.0


def confirm_seconds(value: str | None, base: float) -> float:
    """The confirmation interval: a positive number of seconds, never longer than `base`.

    A missing, unparsable, non-finite or non-positive value takes the default, so a typo in a
    caller cannot turn the confirming poll into an immediate one.
    """
    try:
        seconds = float(value or DEFAULT_CONFIRM_SECONDS)
    except ValueError:
        seconds = DEFAULT_CONFIRM_SECONDS
    if not math.isfinite(seconds) or seconds <= 0:
        seconds = DEFAULT_CONFIRM_SECONDS
    return min(seconds, base)


def class_settings(environ: Mapping[str, str], lane: str) -> tuple[int | None, str, str]:
    """(heavy capacity, own class, turnstile job name) for admission by demand class.

    Admission is by class (admission.decide_by_class) only when a heavy cap is given; otherwise
    the heavy capacity is None and every run takes one of `capacity` slots, as before. Anything
    but "light" is heavy, and the turnstile job defaults to the lane followed by "-turnstile".
    """
    heavy = (environ.get("TURNSTILE_HEAVY_CAPACITY") or "").strip()
    own = environ.get("TURNSTILE_CLASS")
    job = (environ.get("TURNSTILE_JOB") or "").strip()
    return (int(heavy) if heavy else None,
            admission.LIGHT if own == admission.LIGHT else admission.HEAVY,
            job or lane + "-turnstile")


def rerun_trusted(environ: Mapping[str, str]) -> bool:
    """Re-run the canonical base-pinned PR trust classifier for this targeted rerun."""
    classifier = _HERE.parent / "pr-trust" / "classify.sh"
    if not classifier.is_file():
        return False
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory) / "trust-output"
        # The classifier starts interpreters of its own: the runner's environment gives them no
        # module path, startup file or user site directory.
        trusted_env = {name: value for name, value in environ.items()
                       if not name.startswith("PYTHON")}
        trusted_env.update({
            "PYTHONNOUSERSITE": "1",
            "ACTOR": environ.get("GITHUB_ACTOR") or "",
            "EVENT_NAME": environ.get("GITHUB_EVENT_NAME") or "",
            "REPOSITORY_ID": environ.get("GITHUB_REPOSITORY_ID") or "",
            "TRIGGERING_ACTOR": environ.get("GITHUB_TRIGGERING_ACTOR") or "",
            "GITHUB_OUTPUT": str(output),
        })
        result = subprocess.run(["bash", str(classifier)], env=trusted_env, check=False,
                                capture_output=True, text=True)
        if result.returncode != 0 or not output.is_file():
            return False
        values = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines()
                      if "=" in line)
        return values.get("trusted_pr") == "true" and values.get("renovate_pr") == "false"


class Turnstile:
    def __init__(self, environ: Mapping[str, str], client, *,
                 sleep: Callable[[float], None] = time.sleep,
                 clock: Callable[[], float] = time.time,
                 jitter: Callable[[], float] = lambda: random.uniform(0, 4),
                 log: Callable[[str], None] = _log,
                 rerun_trust: Callable[[], bool] | None = None) -> None:
        self.api = environ.get("GITHUB_API_URL") or "https://api.github.com"
        self.repo = environ["GITHUB_REPOSITORY"]
        self.me = int(environ["GITHUB_RUN_ID"])
        self.attempt = int(environ.get("GITHUB_RUN_ATTEMPT", "0"))
        self.lane = environ["TURNSTILE_LANE"]
        names = (environ.get("TURNSTILE_POOL") or "").split() or [self.lane]
        self.pool = names
        self.pool_workflows = (environ.get("TURNSTILE_POOL_WORKFLOWS") or "").split()
        # Jobs a pool job needs, for a pool whose runs may never create their pool job (see
        # admission.upstream_state). Empty keeps every run without a pool job holding a slot.
        self.upstream = (environ.get("TURNSTILE_POOL_UPSTREAM") or "").split()
        self.grace = float(environ.get("TURNSTILE_UPSTREAM_GRACE_MINUTES") or "5") * 60
        self.capacity = int(environ.get("TURNSTILE_CAPACITY") or "1")
        self.heavy_capacity, self.run_class, self.turnstile_job = class_settings(environ,
                                                                                self.lane)
        self.base = float(environ.get("TURNSTILE_POLL_SECONDS") or "60")
        self.maximum = max(self.base, float(environ.get("TURNSTILE_MAX_POLL_SECONDS") or "300"))
        self.confirm = confirm_seconds(environ.get("TURNSTILE_CONFIRM_SECONDS"), self.base)
        self.deadline = clock() + float(environ.get("TURNSTILE_TIMEOUT_MINUTES") or "150") * 60
        # "skip" fails closed for an advisory lane: a timeout reports admitted=false, which its
        # dependent job reads. The default keeps the gating lanes' fail-open behavior.
        self.fail_closed = environ.get("TURNSTILE_TIMEOUT_RESULT") == "skip"
        self.output = environ.get("GITHUB_OUTPUT") if self.fail_closed else None
        self.summary = environ.get("GITHUB_STEP_SUMMARY")
        self.explicit_priority = int(environ.get("TURNSTILE_PRIORITY") or "0")
        self.priority_label = (environ.get("TURNSTILE_PRIORITY_LABEL") or "").strip()
        self.auto_priority_prefixes = tuple(
            (environ.get("TURNSTILE_AUTO_PRIORITY_PREFIXES") or "").split()
        )
        self.client = client
        self.sleep = sleep
        self.clock = clock
        self.jitter = jitter
        self.log = log
        self.rerun_trust = rerun_trust or (lambda: rerun_trusted(environ))
        # run id -> run attempt whose pool jobs have all finished.
        self.finished: dict[int, int] = {}
        self.run_meta: dict[int, dict] = {}
        self.pr_files_priority: dict[tuple[int, str], int] = {}

    def _url(self, path: str) -> str:
        return f"{self.api}/repos/{self.repo}/{path}"

    def _wait(self, seconds: float) -> None:
        """Sleeps, but never past the safety deadline."""
        self.sleep(max(0.0, min(seconds, self.deadline - self.clock())))

    def _poll_wait(self, delay: float) -> None:
        """Waits `delay` plus jitter. The jitter is sized for the base interval, so a shorter
        wait gets a proportionally smaller share of it rather than one that rivals the wait."""
        jitter = self.jitter()
        if 0 < delay < self.base:
            jitter *= delay / self.base
        self._wait(delay + jitter)

    def _expired(self) -> bool:
        return self.clock() >= self.deadline

    def _wait_for_reset(self, window: rate.RateLimit, why: str, *,
                        until_reset: bool = False) -> None:
        # At least one base interval, with jitter, so a reset reported in the past cannot
        # turn into a tight loop and waiters do not all return at the same instant.
        delay = max(rate.delay_until_reset(window, self.clock(), until_reset=until_reset),
                    self.base) + self.jitter()
        self.log(f"turnstile: {why} ({window.describe()}); keeping the gate closed and "
                 f"waiting {int(delay)}s for the window to reset")
        self._wait(delay)
        # The recorded window is now stale; the next response reports the new one.
        self.client.window = rate.RateLimit()

    def _record_run_meta(self, run_id: int, run: dict) -> None:
        prs = [
            pr["number"]
            for pr in run.get("pull_requests") or []
            if isinstance(pr, dict) and isinstance(pr.get("number"), int)
        ]
        head_repo = run.get("head_repository")
        self.run_meta[run_id] = {
            "pr_numbers": prs,
            "head_sha": run.get("head_sha") if isinstance(run.get("head_sha"), str) else "",
            "head_branch": (
                run.get("head_branch") if isinstance(run.get("head_branch"), str) else ""
            ),
            "head_repo": head_repo.get("full_name") if isinstance(head_repo, dict) else "",
        }

    def workflow_ids(self) -> list[int]:
        me = self.client.get_json(self._url(f"actions/runs/{self.me}"))
        if isinstance(me, dict):
            self._record_run_meta(self.me, me)
        own = me.get("workflow_id") if isinstance(me, dict) else None
        if not isinstance(own, int):
            raise rate.ApiError(self._url(f"actions/runs/{self.me}"), 200, "no workflow_id")
        if not self.pool_workflows:
            return [own]
        workflows = self.client.get_json(self._url("actions/workflows?per_page=100"))
        ids = admission.workflow_ids(workflows, self.pool_workflows)
        if not ids:
            raise rate.ApiError(self._url("actions/workflows"), 200, "no pool workflow matched")
        return ids

    def candidates(self, workflow_ids: list[int]) -> dict[int, int]:
        """Every nonterminal run of the pool workflows, as run id -> run attempt.

        Each nonterminal status is filtered server-side, so an old active run is never hidden
        behind a page of newer runs.
        """
        runs: dict[int, int] = {}
        for workflow_id in workflow_ids:
            for status in STATUSES:
                runs.update(self._list_runs(workflow_id, status))
        return runs

    def _list_runs(self, workflow_id: int, status: str) -> dict[int, int]:
        runs: dict[int, int] = {}
        page = 1
        while True:
            body = self.client.get_json(self._url(
                f"actions/workflows/{workflow_id}/runs?status={status}"
                f"&per_page={PAGE_SIZE}&page={page}"))
            listed = body.get("workflow_runs") if isinstance(body, dict) else None
            if not isinstance(listed, list):
                raise rate.ApiError(self._url("actions/workflows/runs"), 200, "malformed run list")
            for run in listed:
                run_id = run.get("id")
                if isinstance(run_id, int):
                    runs[run_id] = int(run.get("run_attempt") or 1)
                    self._record_run_meta(run_id, run)
            if len(listed) < PAGE_SIZE:
                return runs
            page += 1

    def _list_open_pulls(self) -> list[dict] | None:
        pulls: list[dict] = []
        page = 1
        while True:
            try:
                listed = self.client.get_json(
                    self._url(f"pulls?state=open&per_page={PAGE_SIZE}&page={page}")
                )
            except rate.ApiError:
                return None
            if not isinstance(listed, list):
                return None
            pulls.extend(pr for pr in listed if isinstance(pr, dict))
            if len(listed) < PAGE_SIZE:
                return pulls
            page += 1

    def _index_open_pulls(self, pulls: list[dict]):
        by_number: dict[int, dict] = {}
        by_sha: dict[str, dict] = {}
        by_branch: dict[str, dict] = {}
        for pr in pulls:
            number = pr.get("number")
            if isinstance(number, int):
                by_number[number] = pr
            head = pr.get("head")
            if not isinstance(head, dict):
                continue
            sha = head.get("sha")
            if isinstance(sha, str) and sha:
                by_sha[sha] = pr
            ref = head.get("ref")
            head_repo = head.get("repo")
            repo_name = head_repo.get("full_name") if isinstance(head_repo, dict) else ""
            if isinstance(ref, str) and ref and repo_name == self.repo:
                by_branch[ref] = pr
        return by_number, by_sha, by_branch

    def _match_open_pr(self, meta: dict, by_number: dict, by_sha: dict, by_branch: dict):
        for pr_num in meta.get("pr_numbers") or ():
            if pr_num in by_number:
                return by_number[pr_num]
        head_sha = meta.get("head_sha") or ""
        if head_sha and head_sha in by_sha:
            return by_sha[head_sha]
        head_branch = meta.get("head_branch") or ""
        head_repo = meta.get("head_repo") or ""
        if head_branch and head_repo == self.repo and head_branch in by_branch:
            return by_branch[head_branch]
        return None

    def _pr_files_match_prefixes(self, pr_num: int, head_sha: str) -> int:
        key = (pr_num, head_sha)
        if key in self.pr_files_priority:
            return self.pr_files_priority[key]
        try:
            files = self.client.get_json(self._url(f"pulls/{pr_num}/files?per_page={PAGE_SIZE}"))
        except rate.ApiError:
            return 0
        matched = (
            isinstance(files, list)
            and 0 < len(files) < PAGE_SIZE
            and all(
                isinstance(item, dict)
                and isinstance(item.get("filename"), str)
                and item["filename"].startswith(self.auto_priority_prefixes)
                for item in files
            )
        )
        priority = 1 if matched else 0
        self.pr_files_priority[key] = priority
        return priority

    def _pr_priority(self, pr: dict) -> int:
        if self.priority_label:
            labels = [
                lbl.get("name")
                for lbl in pr.get("labels") or []
                if isinstance(lbl, dict)
            ]
            if self.priority_label in labels:
                return 1
        if self.auto_priority_prefixes:
            pr_num = pr.get("number")
            head = pr.get("head")
            head_sha = head.get("sha") if isinstance(head, dict) else None
            if isinstance(pr_num, int) and isinstance(head_sha, str) and head_sha:
                return self._pr_files_match_prefixes(pr_num, head_sha)
        return 0

    def _priorities(self, active_run_ids: list[int]) -> dict[int, int]:
        if not self.priority_label and not self.auto_priority_prefixes:
            return {}
        pulls = self._list_open_pulls()
        if pulls is None:
            return {}
        by_number, by_sha, by_branch = self._index_open_pulls(pulls)
        result: dict[int, int] = {}
        for run_id in active_run_ids:
            meta = self.run_meta.get(run_id)
            if not meta:
                continue
            pr = self._match_open_pr(meta, by_number, by_sha, by_branch)
            if pr is None:
                continue
            priority = self._pr_priority(pr)
            if priority:
                result[run_id] = priority
        return result

    def _attach_priorities(self, entries: list[dict]) -> int:
        """Mark each entry with its priority when it has one; returns this run's priority."""
        priorities = self._priorities([self.me] + [entry["id"] for entry in entries])
        for entry in entries:
            priority = priorities.get(entry["id"], 0)
            if priority:
                entry["priority"] = priority
        return max(self.explicit_priority, priorities.get(self.me, 0))

    def request(self, runs: dict[int, int]) -> dict:
        """The admission request, fetching job lists only for runs that may hold a slot."""
        entries = []
        for run_id, attempt in sorted(runs.items()):
            if run_id == self.me or self.finished.get(run_id) == attempt:
                continue
            try:
                jobs = self.client.get_json(self._url(f"actions/runs/{run_id}/jobs?per_page=100"))
            except rate.ApiError:
                # Unreadable counts as executing: an API hiccup narrows the pool.
                jobs = None
            if not isinstance(jobs, dict):
                jobs = None
            # Only a final clear is remembered: a run released by the upstream grace is read
            # again on every poll, since its pool job may still be listed.
            if jobs is not None and admission.pool_state(
                    jobs, self.pool, self.upstream, self.now(), self.grace) == admission.CLEAR:
                self.finished[run_id] = attempt
                continue
            entries.append({"id": run_id, "jobs": jobs})
        request = {
            "capacity": self.capacity,
            "me": self.me,
            "my_priority": self._attach_priorities(entries),
            "pool": self.pool,
            "runs": entries,
            "upstream": self.upstream,
            "grace_seconds": self.grace,
            "now": self.now(),
        }
        if self.heavy_capacity is not None:
            request.update({"heavy_capacity": self.heavy_capacity, "class": self.run_class,
                            "turnstile_job": self.turnstile_job})
        return request

    def _attempt_page(self, url: str, offset: int, expected: int | None) -> tuple[int, list]:
        """Require one full page or the exact final remainder from the same job history."""
        body = self.client.get_json(url)
        count = body.get("total_count") if isinstance(body, dict) else None
        if type(count) is not int or count < 0 or (expected is not None and count != expected):
            raise rate.ApiError(url, 200, "invalid or changing rerun job count")
        rows = body.get("jobs")
        if not isinstance(rows, list) or len(rows) != min(PAGE_SIZE, count - offset):
            raise rate.ApiError(url, 200, "incomplete rerun job page")
        return count, rows

    def _all_own_jobs(self) -> dict:
        """Collect current and previous attempts before deriving the admitted class."""
        url = self._url(f"actions/runs/{self.me}/jobs?filter=all&per_page={PAGE_SIZE}")
        total, rows = self._attempt_page(url, 0, None)
        jobs = list(rows)
        for offset in range(PAGE_SIZE, total, PAGE_SIZE):
            page_url = f"{url}&page={offset // PAGE_SIZE + 1}"
            _, rows = self._attempt_page(page_url, offset, total)
            jobs.extend(rows)

        # A repeated job across page boundaries would hide an omitted row even if the
        # advertised count still matched. Require distinct job IDs before trusting the list.
        ids = {job["id"] for job in jobs if isinstance(job, dict)
               and type(job.get("id")) is int and job["id"] > 0}
        history = {"total_count": total, "jobs": jobs}
        if len(ids) != total or not admission.complete_attempt_jobs(history):
            raise rate.ApiError(url, 200, "incomplete or duplicate rerun job metadata")
        return history

    def _attempt_started(self) -> float:
        """When this workflow attempt began, by GitHub's clock, in epoch seconds."""
        url = self._url(f"actions/runs/{self.me}")
        run = self.client.get_json(url)
        started = None
        if isinstance(run, dict) and run.get("run_attempt") == self.attempt:
            started = admission.api_time(run.get("run_started_at"))
        if started is None:
            raise rate.ApiError(url, 200, "missing or stale run attempt start")
        return started

    def _current_pool_job_listed(self, jobs_payload: dict) -> bool:
        """Whether this running attempt is itself represented in the all-attempt listing."""
        return any(
            isinstance(job, dict)
            and admission.is_pool_job(job.get("name"), self.pool)
            and job.get("run_attempt") == self.attempt
            and job.get("status") in ({"in_progress"} | admission._PENDING_STATES)
            for job in jobs_payload.get("jobs") or []
        )

    def _rerun_decision(self, workflow_ids: list[int]) -> dict:
        return admission.decide(self.request(self.candidates(workflow_ids)))

    def verify_rerun(self) -> int:
        """Fail closed unless this attempt was admitted or two fresh snapshots have capacity."""
        if self.attempt < 1:
            return self._refuse("missing or invalid run attempt")
        if self.attempt == 1:
            self.log("turnstile: initial workflow attempt uses the hosted prerequisite")
            return 0
        try:
            if not self.rerun_trust():
                return self._refuse("targeted rerun is not a trusted operator pull request; "
                                    "refusing")
            own_jobs = self._all_own_jobs()
            if not self._current_pool_job_listed(own_jobs):
                raise rate.ApiError(self._url(f"actions/runs/{self.me}/jobs"), 200,
                                    "current pool job missing from rerun metadata")
            current_class = admission.attempt_admission_class(
                own_jobs, self.turnstile_job, self.attempt, self._attempt_started())
            if current_class is not None:
                self.log(f"turnstile: workflow attempt {self.attempt} has current admission")
                return 0
            inherited_class = admission.inherited_admission_class(
                own_jobs, self.turnstile_job, self.attempt)
            if inherited_class is None:
                raise rate.ApiError(self._url(f"actions/runs/{self.me}/jobs"), 200,
                                    "successful turnstile wait is missing")
            self.log(f"turnstile: workflow attempt {self.attempt} inherited its {inherited_class} "
                     "admission from an earlier attempt; checking pool capacity")
            self.run_class = inherited_class
            workflow_ids = self.workflow_ids()
            first = self._rerun_decision(workflow_ids)
            if not first["admit"]:
                return self._rerun_blocked(first)
            self.log(f"turnstile: rerun sees {first['occupancy']}/{self.capacity} pool slots held; "
                     f"confirming in {int(self.confirm)}s")
            self._poll_wait(self.confirm)
            second = self._rerun_decision(workflow_ids)
            if not second["admit"]:
                return self._rerun_blocked(second)
        except (rate.ApiError, rate.RateLimited, KeyError, OSError, TypeError, ValueError,
                subprocess.SubprocessError) as error:
            return self._refuse(f"rerun admission metadata unavailable ({error}); refusing")
        self.log(f"turnstile: rerun confirmed {second['occupancy']}/{self.capacity} pool slots "
                 "held, proceeding")
        return 0

    def _rerun_blocked(self, decision: dict) -> int:
        blockers = ", ".join(decision.get("blockers") or []) or "occupied capacity"
        return self._refuse(f"rerun not admitted; {decision['occupancy']}/{self.capacity} pool "
                            f"slots held by {blockers}; rerun the whole workflow to wait off-pool")

    def _refuse(self, reason: str) -> int:
        """Fail the rerun: an annotation and a summary line with the recourse, then the reason."""
        self.log(f"::error title=Rerun admission refused::{RERUN_REFUSED}")
        if self.summary:
            try:
                with open(self.summary, "a", encoding="utf-8") as summary:
                    summary.write(f"Rerun admission refused. {RERUN_REFUSED}\n")
            except OSError:
                pass
        self.log(f"turnstile: {reason}")
        return 1

    def now(self) -> float:
        """GitHub's time, from the last response's Date header, which the upstream grace compares
        with GitHub's job timestamps; the local clock when no response carried one."""
        server = getattr(self.client, "server_time", None)
        return server if isinstance(server, (int, float)) else self.clock()

    def run(self) -> int:
        workflow_ids = self._resolve()
        if workflow_ids is None:
            return 0
        classes = ("" if self.heavy_capacity is None else
                   f" heavy-capacity={self.heavy_capacity} class={self.run_class}")
        self.log(f"turnstile: lane='{self.lane}' pool={self.pool} capacity={self.capacity}"
                 f"{classes} run {self.me}")
        state = _WaitState()
        while True:
            outcome = self._step(workflow_ids, state)
            if outcome is not None:
                return outcome

    def _step(self, workflow_ids: list[int], state: "_WaitState") -> int | None:
        """One poll. Returns the exit status once the wait is over, otherwise None."""
        window = self.client.window
        if window.remaining is not None and window.remaining < reserve(window):
            return self._after_reset(window, "API budget is at its reserve", state,
                                     until_reset=True)
        try:
            decision = admission.decide(self.request(self.candidates(workflow_ids)))
        except rate.RateLimited as refusal:
            return self._after_reset(refusal.window, "API rate limit reached", state)
        except rate.ApiError as error:
            return self._after_api_error(error, state)
        state.failures = 0
        if decision["admit"]:
            return self._after_admit(decision["occupancy"], state)
        return self._after_blocked(decision, state)

    def _after_reset(self, window: rate.RateLimit, why: str, state: "_WaitState", *,
                     until_reset: bool = False) -> int | None:
        # A confirmation must span two consecutive successful polls.
        state.clear_observations = 0
        self._wait_for_reset(window, why, until_reset=until_reset)
        if self._expired():
            return self._fail_open(state.last_blockers or "an exhausted API budget")
        return None

    def _after_api_error(self, error: Exception, state: "_WaitState") -> int | None:
        state.failures += 1
        state.clear_observations = 0
        blockers = state.last_blockers or "Actions API unavailable"
        if self._expired():
            return self._fail_open(blockers)
        delay = poll_interval(self.base, self.maximum, 2 ** min(state.failures, 8))
        self.log(f"turnstile: Actions API list unavailable ({error}); "
                 f"retaining gate behind {blockers}; re-checking in {int(delay)}s")
        self._wait(delay + self.jitter())
        return None

    def _after_admit(self, occupancy: int, state: "_WaitState") -> int | None:
        # Status-filtered run lists converge asynchronously after dispatch. Confirm free
        # capacity across a poll interval before taking a slot.
        state.clear_observations += 1
        if state.clear_observations >= 2:
            self.log(f"turnstile: {occupancy}/{self.capacity} pool slots held, proceeding")
            return self._done()
        # The confirmation interval, not the base interval: the confirming poll is the one
        # extra poll every admission already pays, so waiting less for it adds no requests on
        # the clear, clear, admit path (see the module docstring for a flapping pool).
        self.log(f"turnstile: {occupancy}/{self.capacity} pool slots held; confirming in "
                 f"{int(self.confirm)}s")
        self._poll_wait(self.confirm)
        return None

    def _after_blocked(self, decision: dict, state: "_WaitState") -> int | None:
        state.clear_observations = 0
        state.last_blockers = ", ".join(decision["blockers"])
        if self._expired():
            return self._fail_open(state.last_blockers)
        occupancy = decision["occupancy"]
        deficit = decision.get("deficit", occupancy - self.capacity + 1)
        delay = poll_interval(self.base, self.maximum, deficit)
        self.log(f"turnstile: {occupancy}/{self.capacity} pool slots held by "
                 f"{state.last_blockers}; {deficit} must release first; re-checking in "
                 f"{int(delay)}s")
        self._poll_wait(delay)
        return None

    def _resolve(self) -> list[int] | None:
        """Pool workflow ids, retried off-pool until the deadline; None means fail open."""
        failures = 0
        while True:
            try:
                return self.workflow_ids()
            except rate.RateLimited as refusal:
                self._wait_for_reset(refusal.window, "API rate limit reached")
            except rate.ApiError as error:
                failures += 1
                delay = poll_interval(self.base, self.maximum, 2 ** min(failures, 8))
                self.log(f"turnstile: Actions API metadata unavailable ({error}); re-checking "
                         f"in {int(delay)}s")
                self._wait(delay + self.jitter())
            if self._expired():
                if self.fail_closed:
                    self.log("turnstile: safety timeout reached while Actions API metadata is "
                             "unavailable; not admitted (fail-closed)")
                    self._admitted(False)
                    self._report()
                    return None
                self.log("turnstile: safety timeout reached while Actions API metadata is "
                         "unavailable; proceeding (fail-open)")
                self._report()
                return None

    def _fail_open(self, blockers: str) -> int:
        if self.fail_closed:
            self.log(f"turnstile: safety timeout reached while waiting behind {blockers}; "
                     f"not admitted (fail-closed)")
            self._admitted(False)
            self._report()
            return 0
        self.log(f"turnstile: safety timeout reached while waiting behind {blockers}; "
                 f"proceeding (fail-open)")
        return self._done()

    def _done(self) -> int:
        self._admitted(True)
        self._report()
        return 0

    def _admitted(self, admitted: bool) -> None:
        """Writes the `admitted` output in fail-closed mode only."""
        if self.output:
            with open(self.output, "a", encoding="utf-8") as handle:
                handle.write("admitted=%s\n" % ("true" if admitted else "false"))

    def _report(self) -> None:
        self.log(f"turnstile: {self.client.requests} API requests "
                 f"({self.client.not_modified} not modified); last window: "
                 f"{self.client.window.describe()}")


def main(environ: Mapping[str, str] = os.environ) -> int:
    client = rate.ApiClient(environ["TURNSTILE_TOKEN"])
    turnstile = Turnstile(environ, client)
    if sys.argv[1:] == ["verify-rerun"]:
        return turnstile.verify_rerun()
    if len(sys.argv) != 1:
        return 2
    return turnstile.run()


if __name__ == "__main__":
    sys.exit(main())
