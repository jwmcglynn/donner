"""Admission decision for the shared self-hosted remote-execution pool.

Reads one JSON document on stdin and writes one JSON document on stdout, so
the wait loop in action.yml only has to fetch pages from the Actions API and
this file owns every rule about who may take a slot. That split is deliberate:
the rules are the part that can be wrong in a way no workflow run would make
obvious, so they live in a unit that tools/turnstile_admission_tests.py drives
directly with fabricated API payloads.

Input:

    {
      "capacity": 4,
      "me": 42,
      "my_priority": 0,        # optional: higher is admitted first
      "pool": ["linux-self-hosted"],
      "upstream": [],          # optional, see upstream_state
      "grace_seconds": 300,    # optional, with upstream
      "now": 1700000000.0,     # optional, with upstream: epoch seconds
      "runs": [
        {"id": 41, "priority": 1, "jobs": {"jobs": [{"name": "...", "status": "..."}]}},
        {"id": 40, "jobs": null}
      ]
    }

`jobs` is the body of `/actions/runs/{id}/jobs`, or null when that call
failed. Output:

    {"admit": false, "occupancy": 4, "blockers": ["41 (active)", ...]}

A request that also carries "heavy_capacity" admits by demand class instead;
see decide_by_class. It adds:

    {
      "heavy_capacity": 2,
      "class": "light",                         # this run's own class
      "turnstile_job": "linux-self-hosted-turnstile"
    }

and its output adds "heavy" (heavy slots held) and "deficit" (slot releases
needed before this run fits).

`admission.py classify` prints this run's class from the planner's selection,
read from the environment, and the reason for it on stderr, for the job log (see
classify).
"""

from collections import namedtuple
from datetime import datetime, timezone
import json
import os
import re
import sys

# A pool job in any of these states has not finished, so the run still holds
# its slot. Anything else (completed, skipped, cancelled) has released it.
_PENDING_STATES = frozenset({"queued", "requested", "waiting", "pending"})

# How a run occupies the pool.
#
# ACTIVE   a pool job is executing, so it holds a machine right now.
# PENDING  a pool job exists but has not started: it is queued behind its
#          `needs`, which covers both a run still waiting at its own turnstile
#          and a run whose turnstile passed but whose self-hosted job has not
#          been picked up yet. Both must count, otherwise a burst of runs all
#          observe free capacity inside one poll interval and over-admit.
# ABSENT   the run has created no pool job yet, so it may still create one.
#          Callers treat an older run in this state as holding a slot; this is
#          the only state that covers the window between a run being created
#          and its job list materializing.
# CLEAR    every pool job reached a terminal state, or the pool job can never be
#          created, so the run holds nothing and never will again in this attempt.
# RELEASED the run holds nothing now only because the grace after its upstream jobs
#          completed has passed without a pool job appearing. That is provisional: the
#          pool job may still be listed later, so callers read the run again every poll.
ACTIVE = "active"
PENDING = "pending"
ABSENT = "absent"
CLEAR = "clear"
RELEASED = "released"
# States in which a run holds no slot.
_FREE = frozenset({CLEAR, RELEASED})

# Conclusions of a job the pool job needs after which the pool job can never be created: the
# pool job requires each upstream job to have run (succeeded or failed).
_NEVER_AFTER = frozenset({"skipped", "cancelled"})


def workflow_ids(workflows_payload, wanted_names):
    """Return IDs whose workflow paths end in one of the requested filenames."""
    wanted = tuple(
        name for name in wanted_names if isinstance(name, str) and name
    )
    matches = []
    for workflow in workflows_payload.get("workflows") or []:
        path = workflow.get("path")
        workflow_id = workflow.get("id")
        if not isinstance(path, str) or not isinstance(workflow_id, int):
            continue
        if any(path.endswith("/" + name) for name in wanted):
            matches.append(workflow_id)
    return matches


def is_pool_job(name, pool):
    """Whether a job name is one of the pool's jobs.

    A job of a called (reusable) workflow is named `<calling job> / <job>`, so
    the pool job `linux-self-hosted` run through a workflow call appears as,
    for example, `base-change-ci / linux-self-hosted`.
    """
    if not isinstance(name, str):
        return False
    return any(name == job or name.endswith(" / " + job) for job in pool)


def _incomplete(jobs_payload):
    """Whether a jobs payload lists fewer jobs than its total_count, so a page is missing."""
    total = jobs_payload.get("total_count")
    return isinstance(total, int) and total > len(jobs_payload.get("jobs") or [])


def pool_state(jobs_payload, pool, upstream=(), now=None, grace_seconds=0.0):
    """Reduce one run's jobs payload to how it occupies the pool.

    A payload of None means the Actions API could not be read for that run,
    and a payload that lists fewer jobs than its total_count is read as if it
    could not be. That is reported as ACTIVE on purpose: an API hiccup should
    narrow the pool rather than open it. A run with no pool job is ABSENT
    unless the pool names the jobs its pool job needs (`upstream`); see
    upstream_state.
    """
    if jobs_payload is None or _incomplete(jobs_payload):
        return ACTIVE

    states = [
        job.get("status")
        for job in jobs_payload.get("jobs") or []
        if is_pool_job(job.get("name"), pool)
    ]
    if not states:
        if upstream:
            return upstream_state(jobs_payload, upstream, now, grace_seconds)
        return ABSENT
    if "in_progress" in states:
        return ACTIVE
    if any(state in _PENDING_STATES for state in states):
        return PENDING
    return CLEAR


def api_time(value):
    """An Actions API time in epoch seconds, or None when it is missing or malformed."""
    try:
        moment = datetime.strptime(value or "", "%Y-%m-%dT%H:%M:%SZ")
    except (TypeError, ValueError):
        return None
    return moment.replace(tzinfo=timezone.utc).timestamp()


def _completed_at(job):
    """A job's completion time in epoch seconds, or None when it is missing or malformed."""
    return api_time(job.get("completed_at"))


def upstream_state(jobs_payload, upstream, now, grace_seconds):
    """How a run with no pool job occupies the pool, from the jobs its pool job needs.

    `upstream` names those jobs, the first being the one that every run of the
    pool's workflows creates. The Actions API lists a job only once the jobs it
    needs have finished, so a pool job can still appear while any of them is
    unfinished, and briefly after they all completed. The run is:

      * ABSENT (it may still create its pool job) while the first upstream job
        is not listed, while any listed upstream job has not completed, or
        within `grace_seconds` of the last upstream completion, or when a
        completion time cannot be read;
      * CLEAR when any upstream job concluded skipped or cancelled, since the
        pool job can then never run;
      * RELEASED once the grace has passed after every listed upstream job
        completed without a pool job appearing, which is how a run that does not
        opt in, or whose workflow has no pool job, shows. It is provisional.
    """
    listed = [job for job in jobs_payload.get("jobs") or []
              if is_pool_job(job.get("name"), upstream)]
    if not any(is_pool_job(job.get("name"), upstream[:1]) for job in listed):
        return ABSENT
    if any(job.get("status") != "completed" for job in listed):
        return ABSENT
    if any(job.get("conclusion") in _NEVER_AFTER for job in listed):
        return CLEAR
    finished = [_completed_at(job) for job in listed]
    if now is None or None in finished or now - max(finished) < grace_seconds:
        return ABSENT
    return RELEASED


def _turnstile_passed(jobs_payload, pool):
    """Whether a run's turnstile prerequisite job has already succeeded."""
    if not isinstance(jobs_payload, dict):
        return False
    turnstile_jobs = [f"{name}-turnstile" for name in pool]
    return any(
        is_pool_job(job.get("name"), turnstile_jobs)
        and job.get("status") == "completed"
        and job.get("conclusion") == "success"
        for job in jobs_payload.get("jobs") or []
    )


def _holds_slot(state, priority, my_priority, run_id, me, jobs_payload, pool):
    """Whether another run currently holds a slot against us."""
    if (-priority, run_id) < (-my_priority, me):
        return state not in _FREE
    if state == ACTIVE:
        return True
    return state in (PENDING, ABSENT) and _turnstile_passed(jobs_payload, pool)


def decide(request):
    """Decide whether the requesting run may take a pool slot.

    Runs are ordered by `(-priority, run_id)` (higher priority first, FIFO by
    workflow run id within the same priority). A run occupies a slot when:

      * it outranks us (`(-priority, run_id) < (-my_priority, me)`) and holds
        the pool in any non-free state;
      * it has the same priority and a newer run id, and is already executing;
      * it has a lower priority than us and is either already executing or has
        already passed its turnstile and committed a queued pool job.

    Waiting lower-priority runs whose turnstile has not passed yield immediately
    to higher-priority runs while already-committed slots remain counted so the
    pool cannot over-admit.

    Without a class marker these rules cannot see that a lower-priority run was
    admitted until its turnstile job concludes, so a higher-priority run that
    arrives in between may take the same slot. A request with a heavy_capacity
    is decided by decide_by_class instead, which reads the wait step and narrows
    that window to the Actions API's own reporting delay.
    """
    if request.get("heavy_capacity") not in (None, ""):
        return decide_by_class(request)
    capacity = int(request["capacity"])
    me = int(request["me"])
    my_priority = int(request.get("my_priority") or 0)
    pool = list(request["pool"])
    upstream = list(request.get("upstream") or [])
    now = request.get("now")
    grace_seconds = float(request.get("grace_seconds") or 0)

    blockers = []
    for run in request.get("runs") or []:
        run_id = int(run["id"])
        if run_id == me:
            continue
        priority = int(run.get("priority") or 0)
        jobs_payload = run.get("jobs")
        state = pool_state(jobs_payload, pool, upstream, now, grace_seconds)
        if _holds_slot(state, priority, my_priority, run_id, me, jobs_payload, pool):
            blockers.append((-priority, run_id, state, priority))

    blockers.sort()
    return {
        "occupancy": len(blockers),
        "admit": len(blockers) < capacity,
        "blockers": [
            f"{run_id} ({state})" if priority == 0 else f"{run_id} ({state}, priority={priority})"
            for _, run_id, state, priority in blockers
        ],
    }


# Demand classes. A light run's selection is small enough that it finishes in minutes and adds
# little load to the shared remote-execution backend; every other run is heavy. Anything that
# cannot be read as light counts as heavy, so a missing or malformed class narrows the pool.
LIGHT = "light"
HEAVY = "heavy"

# The planner's selection when it proved that no target changed.
NO_AFFECTED_TARGETS = "//tools/ci:no_affected_targets"

# The largest affected-target selection that is still light. Small selections (a few dozen
# targets at most) finish in minutes; selections that approach the full graph run for tens of
# minutes. This sits well above the former and far below the latter, and a caller can lower it.
LIGHT_MAX_TARGETS = 64

# How a run declares its class to the other runs at the turnstile: the name of a step of its
# turnstile job contains this marker followed by the class, for example
# "Wait for Linux self-hosted lane (RE admission class: light)". The Actions API lists every
# job's step names, so other runs read it from the same jobs listing that admission already
# fetches. The name is an expression the runner evaluates when the step starts; before that it
# shows the unevaluated text, which reads as heavy.
CLASS_MARKER = "RE admission class:"
_CLASS_PATTERN = re.compile(re.escape(CLASS_MARKER) + r" (\S+?)\)?$")


def _target_count(affected):
    """How many concrete targets a selection names, or None for a pattern or an empty list."""
    labels = (affected or "").split()
    if not labels or any("..." in label or "*" in label or label.endswith(":all")
                         for label in labels):
        return None
    return len(labels)


# A suite that the self-hosted job adds to the selection, by the flag that adds it. The target
# count does not cover it, so its own usual cost decides whether a small selection stays light.
# The cost is the time its test actions take, added up; the job runs them side by side. What they
# depend on is either selected and counted, or built for the suites that every run adds.
#
# | Flag                 | Class | Usual cost of the suite                                         |
# | -------------------- | ----- | --------------------------------------------------------------- |
# | WGPU_REFERENCE       | light | 2 tests in 17 actions: 10 minutes, 17 at most; less when cached |
# | METAL_AFFECTED       | light | 19 tests that run every time: under 1 minute of process time    |
# | WORKER_QUALIFICATION | heavy | 4 tests, 4 times each, to load the workers; not measured        |
# | BROWSER_DIAGNOSTIC   | heavy | 1 browser probe that is waiting for a fault; not measured       |
#
# Most of the duration of the Metal tests is waiting for a worker, which is not part of their cost.
# A suite is light only with a measured cost. One that is not listed here is heavy.
SUITE_CLASSES = {
    "WGPU_REFERENCE": LIGHT,
    "METAL_AFFECTED": LIGHT,
    "WORKER_QUALIFICATION": HEAVY,
    "BROWSER_DIAGNOSTIC": HEAVY,
}

# How the classify step passes the flags: SUITE_<flag>, "true" when the suite is added. The prefix
# is what lets the command notice a flag that SUITE_CLASSES does not list.
SUITE_PREFIX = "SUITE_"

Verdict = namedtuple("Verdict", "cls reason")


def _suite_problem(suites):
    """Why the added suites make a run heavy, or None when each one is light or not added."""
    for flag, value in sorted(suites.items()):
        if value == "false":
            continue
        if value != "true":
            return "whether the suite {0} is added cannot be read".format(flag)
        if flag not in SUITE_CLASSES:
            return "the added suite {0} has no class yet".format(flag)
        if SUITE_CLASSES[flag] != LIGHT:
            return "the added suite {0} is heavy".format(flag)
    return None


def classify(fallback, affected, suites=None, light_max_targets=LIGHT_MAX_TARGETS):
    """This run's class, with its reason, from the planner's determine-targets outputs.

    Light only when the planner says so: its fallback is exactly "false" (not the full graph),
    its selection is the no-affected-targets sentinel or names at most light_max_targets
    concrete targets, and every suite that the job adds to the selection is light. `suites` maps
    the flags of those suites to "true" or "false" (see SUITE_CLASSES). The planner's
    browser_affected is not one of them: it is set when the selection holds a browser test, which
    the target count covers, and it adds only one archive test. Everything else, including
    missing or malformed outputs, is heavy.
    """
    if fallback != "false":
        return Verdict(HEAVY, "the planner did not narrow the full graph")
    problem = _suite_problem(suites or {})
    if problem:
        return Verdict(HEAVY, problem)
    if (affected or "").split() == [NO_AFFECTED_TARGETS]:
        return Verdict(LIGHT, "no target is affected")
    count = _target_count(affected)
    if count is None:
        return Verdict(HEAVY, "the selection is empty or holds a pattern")
    if count > light_max_targets:
        return Verdict(HEAVY, "{0} targets are selected, more than {1}".format(
            count, light_max_targets))
    return Verdict(LIGHT, "{0} targets are selected, at most {1}".format(count, light_max_targets))


def classify_environment(environ):
    """classify for the environment that the workflow's classify step sets.

    A suite of SUITE_CLASSES whose flag is missing or empty makes the run heavy.
    """
    suites = dict.fromkeys(SUITE_CLASSES, "")
    suites.update((name[len(SUITE_PREFIX):], value) for name, value in environ.items()
                  if name.startswith(SUITE_PREFIX))
    return classify(environ.get("PLANNER_FALLBACK"), environ.get("PLANNER_AFFECTED"), suites,
                    _light_max_targets(environ.get("LIGHT_MAX_TARGETS")))


def _light_max_targets(value):
    """A non-negative threshold, or the default for a missing or invalid one."""
    try:
        threshold = int(value)
    except (TypeError, ValueError):
        return LIGHT_MAX_TARGETS
    return threshold if threshold >= 0 else LIGHT_MAX_TARGETS


# A run's progress through its own turnstile, read from its turnstile job.
#
# WAITING  the turnstile job is queued or its wait has not finished: the run has not been
#          admitted and holds no slot yet.
# DECIDED  the wait finished (or the whole job did): the run was admitted, or its pool job
#          will be skipped and listed as such.
# None     no turnstile job is listed, so how far the run got cannot be told.
WAITING = "waiting"
DECIDED = "decided"


def _marker_steps(jobs):
    """Every step of `jobs` whose name carries the class marker."""
    markers = []
    for job in jobs:
        steps = job.get("steps")
        markers += [step for step in (steps if isinstance(steps, list) else [])
                    if isinstance(step, dict) and isinstance(step.get("name"), str)
                    and CLASS_MARKER in step["name"]]
    return markers


def _marker_class(markers):
    """LIGHT only for exactly one marker that names "light"; HEAVY otherwise."""
    if len(markers) != 1:
        return HEAVY
    found = _CLASS_PATTERN.search(markers[0]["name"])
    return LIGHT if found and found.group(1) == LIGHT else HEAVY


def _exact_marker_class(markers):
    """A valid explicit light/heavy class, or None for ambiguous and malformed markers."""
    if len(markers) != 1:
        return None
    found = _CLASS_PATTERN.search(markers[0]["name"])
    if not found or found.group(1) not in {LIGHT, HEAVY}:
        return None
    return found.group(1)


def _phase(jobs, markers):
    """WAITING until the turnstile job, or every marker (wait) step in it, has completed."""
    if all(job.get("status") == "completed" for job in jobs):
        return DECIDED
    if markers and all(step.get("status") == "completed" for step in markers):
        return DECIDED
    return WAITING


def run_class(jobs_payload, turnstile_job):
    """(class, phase) of another run, from its jobs listing.

    The class is LIGHT only when the turnstile job carries exactly one marker step and it names
    "light"; a missing, unevaluated, malformed or conflicting marker, an unreadable listing, or
    no turnstile job reads as HEAVY. The phase is WAITING, DECIDED or None (see above).
    """
    if not isinstance(jobs_payload, dict) or _incomplete(jobs_payload):
        return HEAVY, None
    jobs = [job for job in jobs_payload.get("jobs") or []
            if isinstance(job, dict) and is_pool_job(job.get("name"), [turnstile_job])]
    if not jobs:
        return HEAVY, None
    markers = _marker_steps(jobs)
    return _marker_class(markers), _phase(jobs, markers)


def complete_attempt_jobs(jobs_payload):
    """Whether an all-attempt jobs response proves it contains every advertised job."""
    if not isinstance(jobs_payload, dict):
        return False
    jobs = jobs_payload.get("jobs")
    total = jobs_payload.get("total_count")
    return isinstance(jobs, list) and isinstance(total, int) and total == len(jobs)


def ran_in_attempt(job, attempt_started):
    """Whether a job record is an execution of its own attempt, not one carried into it.

    A rerun lists every job it does not run again as a new record of the new attempt: a new id
    and the new run_attempt, with the steps, conclusion, start and completion times of the
    earlier execution. Only the record's creation time is new. So `run_attempt` alone cannot tell
    a wait that admitted this attempt from one that an earlier attempt performed. A record proves
    an execution of its attempt only when it started no earlier than the attempt did
    (`attempt_started`, epoch seconds) and was created before it started. Missing or malformed
    times prove nothing.
    """
    created, started, completed = (api_time(job.get(key))
                                   for key in ("created_at", "started_at", "completed_at"))
    if type(attempt_started) not in (int, float) or None in (created, started, completed):
        return False
    return attempt_started <= started and created <= started <= completed


def _attempt_wait(jobs_payload, turnstile_job, attempt):
    """(job, class) of the one successful wait listed under an attempt, or None.

    The record may be an execution of that attempt or one carried into it (see ran_in_attempt).
    Missing, duplicate, incomplete, skipped, or failed metadata returns None.
    """
    if not complete_attempt_jobs(jobs_payload):
        return None
    jobs = [job for job in jobs_payload.get("jobs") or []
            if isinstance(job, dict)
            and is_pool_job(job.get("name"), [turnstile_job])
            and job.get("run_attempt") == attempt]
    if len(jobs) != 1:
        return None
    job = jobs[0]
    if job.get("status") != "completed" or job.get("conclusion") != "success":
        return None
    markers = _marker_steps(jobs)
    if len(markers) != 1:
        return None
    marker = markers[0]
    if marker.get("status") != "completed" or marker.get("conclusion") != "success":
        return None
    cls = _exact_marker_class(markers)
    return None if cls is None else (job, cls)


def attempt_admission_class(jobs_payload, turnstile_job, attempt, attempt_started):
    """Demand class admitted by a successful wait that one workflow attempt itself performed.

    A targeted job rerun inherits successful prerequisites from an older attempt. Those jobs stay
    in the `filter=all` Actions listing under the older attempt and are listed again under the
    new one, so a success is current authorization only when its record ran in this attempt
    (see ran_in_attempt). Anything else returns no class.
    """
    found = _attempt_wait(jobs_payload, turnstile_job, attempt)
    if found is None or not ran_in_attempt(found[0], attempt_started):
        return None
    return found[1]


def attempt_admitted(jobs_payload, turnstile_job, attempt, expected_class, attempt_started):
    """Whether this exact attempt admitted `expected_class`."""
    return attempt_admission_class(jobs_payload, turnstile_job, attempt,
                                   attempt_started) == expected_class


def inherited_admission_class(jobs_payload, turnstile_job, attempt):
    """Demand class of the successful wait that a targeted rerun attempt inherited.

    Read from the most recent attempt, up to and including this one, that lists the turnstile
    job: this attempt's carried record once the listing shows it, otherwise the latest earlier
    attempt. Only that one attempt is read, so a later skipped or failed wait is never passed
    over in favor of an older success.
    """
    if not complete_attempt_jobs(jobs_payload):
        return None
    attempts = sorted({job.get("run_attempt") for job in jobs_payload.get("jobs") or []
                       if isinstance(job, dict)
                       and is_pool_job(job.get("name"), [turnstile_job])
                       and type(job.get("run_attempt")) is int
                       and 0 < job["run_attempt"] <= attempt}, reverse=True)
    found = _attempt_wait(jobs_payload, turnstile_job, attempts[0]) if attempts else None
    return None if found is None else found[1]


def _rank(run_id, priority):
    """A run's place in the queue: higher priority first, then oldest (lowest run id) first."""
    return (-priority, run_id)


def _holds_or_waits(rank, my_rank, state, phase):
    """"holds", "waits" or None for another run in a non-clear state (see decide_by_class)."""
    if rank < my_rank:
        return "waits" if state != ACTIVE and phase == WAITING else "holds"
    if state == ACTIVE or (state in (PENDING, ABSENT) and phase == DECIDED):
        return "holds"
    return None


def _sort_runs(request):
    """(holders, waiters ranked ahead of us) of a class request.

    Both are lists of (rank, id, state, class); a waiter's state is "queued ahead" or
    "waiting ahead" once decide_by_class has placed it.
    """
    me = int(request["me"])
    my_rank = _rank(me, int(request.get("my_priority") or 0))
    pool = list(request["pool"])
    turnstile_job = request.get("turnstile_job") or ""
    upstream = list(request.get("upstream") or [])
    now = request.get("now")
    grace_seconds = float(request.get("grace_seconds") or 0)
    holders, waiters = [], []
    for run in request.get("runs") or []:
        run_id = int(run["id"])
        jobs = run.get("jobs")
        state = pool_state(jobs, pool, upstream, now, grace_seconds)
        if run_id == me or state in _FREE:
            continue
        rank = _rank(run_id, int(run.get("priority") or 0))
        cls, phase = run_class(jobs, turnstile_job)
        role = _holds_or_waits(rank, my_rank, state, phase)
        if role == "holds":
            holders.append((rank, run_id, state, cls))
        elif role == "waits":
            waiters.append((rank, run_id, cls))
    return holders, waiters


def _describe(entry):
    """A blocker's log line: "<id> (<state>, <class>)", plus its priority when it has one."""
    (negative_priority, _), run_id, state, cls = entry
    priority = "" if negative_priority == 0 else ", priority={0}".format(-negative_priority)
    return "{0} ({1}, {2}{3})".format(run_id, state, cls, priority)


class _Slots:
    """Slots taken so far, against a total and a heavy cap."""

    def __init__(self, capacity, heavy_capacity, holders):
        self.capacity = capacity
        self.heavy_capacity = heavy_capacity
        self.total = len(holders)
        self.heavy = sum(1 for *_, cls in holders if cls == HEAVY)

    def fits(self, cls):
        return self.total < self.capacity and (cls == LIGHT or self.heavy < self.heavy_capacity)

    def take(self, cls):
        self.total += 1
        self.heavy += cls == HEAVY

    def deficit(self, cls, queued=()):
        """Slot releases needed before a run of class `cls` fits; at least 1.

        `queued` holds the classes of older waiters that did not fit. Each one that competes
        with `cls` will take a released slot first: every one of them competes with a heavy
        run, and with a light run so do the light ones, and the heavy ones while every slot is
        taken.
        """
        needed = self.total - self.capacity + 1
        if cls == HEAVY:
            needed = max(needed, self.heavy - self.heavy_capacity + 1)
        full = self.total >= self.capacity
        needed += sum(1 for other in queued if cls == HEAVY or other == LIGHT or full)
        return max(1, needed)


def decide_by_class(request):
    """Decide by demand class: at most `capacity` holders, at most `heavy_capacity` heavy ones.

    Runs are ranked as in decide: higher priority first, oldest first within a priority. A
    run's turnstile job tells whether it is still waiting:

      * a run ranked AHEAD of us holds a slot in any non-clear state unless its turnstile job
        shows it is still waiting, in which case it is a waiter ahead of us (below);
      * a run ranked BEHIND us holds a slot while its pool job executes, or once its own wait
        has finished (it was admitted, possibly past us while its class or rank let it, or
        before we arrived). A run behind us that is still waiting holds nothing: it yields to
        us whenever we fit.

    The second rule reads the wait step itself, not the turnstile job's conclusion, so a run
    admitted moments ago counts as soon as its wait step completes rather than only after its
    whole turnstile job concludes. A higher-priority newcomer therefore cannot take the slot
    an already-admitted lower-priority run is about to use, beyond the Actions API's own
    delay in reporting the completed step.

    A holder or waiter whose class cannot be read counts as heavy. The waiters ahead of us are
    then admitted, in rank order, into the slots left: a waiter fits when a slot is free and, if
    heavy, a heavy slot is free; a waiter that fits takes its slots before any lower-ranked run
    is considered, and one that does not fit takes nothing. We are admitted when we fit after
    them. That is:

      * a higher-ranked waiter that fits is never passed by a lower-ranked one;
      * a higher-ranked heavy waiter blocked only by the heavy cap does not block a light run;
      * no stream of light runs can hold back an eligible heavy waiter: a heavy holder's
        release frees a slot and a heavy slot together, and the highest-ranked heavy waiter
        then fits and takes both before any lower-ranked light run.
    """
    capacity = int(request["capacity"])
    heavy_capacity = max(1, min(capacity, int(request["heavy_capacity"])))
    mine = LIGHT if request.get("class") == LIGHT else HEAVY
    holders, waiters = _sort_runs(request)
    slots = _Slots(capacity, heavy_capacity, holders)
    placed, queued = [], []
    for rank, run_id, cls in sorted(waiters):
        if slots.fits(cls):
            slots.take(cls)
            placed.append((rank, run_id, "queued ahead", cls))
        else:
            queued.append((rank, run_id, "waiting ahead", cls))
    return {
        "occupancy": slots.total,
        "heavy": slots.heavy,
        "admit": slots.fits(mine),
        "deficit": slots.deficit(mine, [cls for *_, cls in queued]),
        "blockers": [_describe(entry) for entry in sorted(holders + placed + queued)],
    }


def main():
    if sys.argv[1:] == ["classify"]:
        verdict = classify_environment(os.environ)
        print(verdict.cls)
        print("turnstile: this run is {0}: {1}".format(*verdict), file=sys.stderr)
        return 0
    if sys.argv[1:] == ["workflow-ids"]:
        request = json.load(sys.stdin)
        for workflow_id in workflow_ids(request, request.get("wanted") or []):
            print(workflow_id)
        return 0
    if len(sys.argv) != 1:
        return 2

    json.dump(decide(json.load(sys.stdin)), sys.stdout)
    sys.stdout.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
