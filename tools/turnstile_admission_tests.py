"""Pins the shared self-hosted pool's admission rules.

The turnstile is the only thing standing between a burst of CI runs and an
oversubscribed remote-execution backend, and it is invisible when it is wrong:
over-admitting looks like a slow backend, and under-admitting looks like a
queue. So the rules live in a pure unit that these tests drive with fabricated
Actions API payloads, and the workflow wiring that feeds it is pinned here too.
"""

from datetime import datetime, timezone
import importlib.util
from pathlib import Path
import re
import unittest
from unittest import mock

from python.runfiles import runfiles

_LINUX_LANE = "linux-self-hosted"
# The admission rules support several lanes sharing one pool. The workflows
# currently gate one lane; a fabricated second lane exercises the shared-pool
# rules.
_OTHER_LANE = "other-self-hosted"
_POOL = [_LINUX_LANE, _OTHER_LANE]

# A total bound on concurrent unified jobs, and a lower bound on heavy ones to match
# cross-platform remote-execution capacity.
_EXPECTED_CAPACITY = "4"
_EXPECTED_HEAVY_CAPACITY = "3"


def _runfile(path):
    resolver = runfiles.Create()
    located = resolver.Rlocation(path)
    assert located is not None, path
    return located


def _read(path):
    with open(_runfile(path), encoding="utf-8") as handle:
        return handle.read()


def _load_admission():
    path = _runfile("donner/.github/actions/re-turnstile/admission.py")
    spec = importlib.util.spec_from_file_location("turnstile_admission", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


admission = _load_admission()


def _jobs(*named_states):
    """Build an Actions API jobs payload from (name, status) pairs."""
    return {"jobs": [{"name": name, "status": status} for name, status in named_states]}


def _run(run_id, jobs):
    return {"id": run_id, "jobs": jobs}


def _decide(me, runs, capacity=4, pool=None):
    return admission.decide(
        {
            "capacity": capacity,
            "me": me,
            "pool": list(pool if pool is not None else _POOL),
            "runs": runs,
        }
    )


class PoolStateTests(unittest.TestCase):
    def test_executing_pool_job_is_active(self):
        payload = _jobs(("determine-targets", "completed"), (_LINUX_LANE, "in_progress"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.ACTIVE)

    def test_queued_pool_job_is_pending(self):
        payload = _jobs((_OTHER_LANE, "queued"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.PENDING)

    def test_run_without_a_pool_job_yet_is_absent(self):
        payload = _jobs(("determine-targets", "in_progress"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.ABSENT)

    def test_finished_and_skipped_pool_jobs_are_clear(self):
        payload = _jobs((_LINUX_LANE, "completed"), (_OTHER_LANE, "completed"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.CLEAR)

    def test_executing_outranks_queued_within_one_run(self):
        payload = _jobs((_LINUX_LANE, "queued"), (_OTHER_LANE, "in_progress"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.ACTIVE)

    def test_unreadable_jobs_payload_counts_as_active(self):
        # An API hiccup must narrow the pool, never open it.
        self.assertEqual(admission.pool_state(None, _POOL), admission.ACTIVE)

    def test_only_pool_names_count(self):
        payload = _jobs(("some-hosted-job", "in_progress"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.ABSENT)

    def test_called_workflow_pool_jobs_count(self):
        # A reusable workflow call names its jobs `<calling job> / <job>`.
        payload = _jobs(("base-change-ci / " + _LINUX_LANE, "in_progress"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.ACTIVE)
        payload = _jobs(("base-change-ci / " + _LINUX_LANE, "queued"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.PENDING)

    def test_called_workflow_names_match_only_whole_pool_jobs(self):
        payload = _jobs(("base-change-ci / linux", "in_progress"),
                        ("x" + _LINUX_LANE, "in_progress"),
                        (_LINUX_LANE + " / gatekeeper", "in_progress"))
        self.assertEqual(admission.pool_state(payload, _POOL), admission.ABSENT)


class AdmissionTests(unittest.TestCase):
    def test_executing_called_workflow_run_holds_a_slot(self):
        # A newer run counts only while its pool job executes, so this fails if a called
        # run's `<calling job> / linux-self-hosted` job is not recognised as a pool job.
        runs = [
            _run(10 + index, _jobs((_LINUX_LANE, "in_progress"))) for index in range(3)
        ] + [_run(101, _jobs(("base-change-ci / " + _LINUX_LANE, "in_progress")))]
        decision = _decide(100, runs)
        self.assertEqual(decision["blockers"],
                         ["10 (active)", "11 (active)", "12 (active)", "101 (active)"])
        self.assertFalse(decision["admit"])

    def test_empty_pool_admits(self):
        self.assertTrue(_decide(100, [])["admit"])

    def test_lanes_mix_and_match_up_to_capacity(self):
        # Three older runs executing, one from each lane plus a repeat: the
        # pool is shared, so a fourth job of either lane still fits.
        runs = [
            _run(10, _jobs((_LINUX_LANE, "in_progress"))),
            _run(11, _jobs((_OTHER_LANE, "in_progress"))),
            _run(12, _jobs((_LINUX_LANE, "in_progress"))),
        ]
        decision = _decide(100, runs)
        self.assertEqual(decision["occupancy"], 3)
        self.assertTrue(decision["admit"])

    def test_capacity_is_the_hard_stop(self):
        runs = [
            _run(10 + index, _jobs((_LINUX_LANE, "in_progress"))) for index in range(4)
        ]
        decision = _decide(100, runs)
        self.assertEqual(decision["occupancy"], 4)
        self.assertFalse(decision["admit"])

    def test_admitted_but_unscheduled_older_run_still_holds_its_slot(self):
        # The counting edge: run 13's turnstile has passed but its self-hosted
        # job has not been picked up. Counting only executing jobs would let a
        # burst admit a fifth run inside one poll interval.
        runs = [
            _run(10, _jobs((_LINUX_LANE, "in_progress"))),
            _run(11, _jobs((_OTHER_LANE, "in_progress"))),
            _run(12, _jobs((_LINUX_LANE, "in_progress"))),
            _run(13, _jobs((_OTHER_LANE, "queued"))),
        ]
        decision = _decide(100, runs)
        self.assertEqual(decision["occupancy"], 4)
        self.assertFalse(decision["admit"])

    def test_older_run_still_initializing_holds_a_slot(self):
        # Covers the window between a run being created and its job list
        # materializing, which is the only way a genuinely committed run can
        # be invisible.
        runs = [
            _run(10 + index, _jobs((_LINUX_LANE, "in_progress"))) for index in range(3)
        ]
        runs.append(_run(13, _jobs(("determine-targets", "in_progress"))))
        self.assertFalse(_decide(100, runs)["admit"])

    def test_finished_older_runs_release_their_slots(self):
        runs = [
            _run(10, _jobs((_LINUX_LANE, "completed"))),
            _run(11, _jobs((_OTHER_LANE, "completed"))),
            _run(12, _jobs((_LINUX_LANE, "in_progress"))),
        ]
        decision = _decide(100, runs)
        self.assertEqual(decision["occupancy"], 1)
        self.assertTrue(decision["admit"])

    def test_newer_waiting_runs_do_not_block_us(self):
        # Strict first in, first out: a newer run that is only queued must
        # yield. Counting it would let two waiters block each other forever.
        runs = [_run(200 + index, _jobs((_LINUX_LANE, "queued"))) for index in range(6)]
        decision = _decide(100, runs)
        self.assertEqual(decision["occupancy"], 0)
        self.assertTrue(decision["admit"])

    def test_newer_executing_run_is_still_counted(self):
        runs = [
            _run(10 + index, _jobs((_LINUX_LANE, "in_progress"))) for index in range(3)
        ]
        runs.append(_run(200, _jobs((_OTHER_LANE, "in_progress"))))
        self.assertFalse(_decide(100, runs)["admit"])

    def test_own_run_is_never_its_own_blocker(self):
        runs = [_run(100, _jobs((_OTHER_LANE, "queued")))]
        self.assertEqual(_decide(100, runs)["occupancy"], 0)

    def test_queue_admits_exactly_capacity_and_drains_in_order(self):
        # Six runs arrive at once. Each evaluates itself against the same
        # world, and exactly the four oldest are admitted.
        waiting = [10, 11, 12, 13, 14, 15]
        world = [_run(run_id, _jobs((_OTHER_LANE, "queued"))) for run_id in waiting]
        admitted = [run_id for run_id in waiting if _decide(run_id, world)["admit"]]
        self.assertEqual(admitted, [10, 11, 12, 13])

        # The oldest finishes; the next waiter, and only it, moves up.
        world[0] = _run(10, _jobs((_OTHER_LANE, "completed")))
        admitted = [
            run_id for run_id in waiting[1:] if _decide(run_id, world)["admit"]
        ]
        self.assertEqual(admitted, [11, 12, 13, 14])

    def test_capacity_one_reproduces_the_single_lane_fifo(self):
        runs = [_run(10, _jobs((_LINUX_LANE, "queued")))]
        self.assertFalse(_decide(100, runs, capacity=1, pool=[_LINUX_LANE])["admit"])
        self.assertTrue(_decide(5, runs, capacity=1, pool=[_LINUX_LANE])["admit"])

    def test_blockers_are_reported_oldest_first(self):
        runs = [
            _run(12, _jobs((_LINUX_LANE, "in_progress"))),
            _run(10, _jobs((_OTHER_LANE, "queued"))),
        ]
        decision = _decide(100, runs, capacity=1)
        self.assertEqual(decision["blockers"], ["10 (pending)", "12 (active)"])


class ClassifyTests(unittest.TestCase):
    """A run is light only when the planner's selection says so."""

    def _class(self, *args, **kwargs):
        """The class alone; every verdict must also say why."""
        verdict = admission.classify(*args, **kwargs)
        self.assertTrue(verdict.reason)
        return verdict.cls

    def test_the_no_affected_targets_sentinel_is_light(self):
        self.assertEqual(admission.LIGHT, self._class("false", admission.NO_AFFECTED_TARGETS))

    def test_a_small_selection_is_light_up_to_the_threshold(self):
        small = " ".join("//donner/base:t%d" % index for index in range(64))
        self.assertEqual(admission.LIGHT, self._class("false", small))
        self.assertEqual(admission.HEAVY, self._class("false", small + " //donner/base:x"))
        self.assertEqual(admission.LIGHT, self._class("false", "//a:b\n//c:d\n", {}, 2))
        self.assertEqual(admission.HEAVY, self._class("false", "//a:b //c:d //e:f", {}, 2))

    def test_fallback_or_anything_unreadable_is_heavy(self):
        for fallback, affected in (("true", ""), ("true", admission.NO_AFFECTED_TARGETS),
                                   ("", "//a:b"), (None, "//a:b"), ("False", "//a:b"),
                                   ("false", ""), ("false", None), ("false", "//..."),
                                   ("false", "//donner/..."), ("false", "//a:all"),
                                   ("false", "//a:*")):
            with self.subTest(fallback=fallback, affected=affected):
                self.assertEqual(admission.HEAVY, self._class(fallback, affected))

    def test_an_added_suite_counts_by_its_own_class(self):
        self.assertEqual({"WGPU_REFERENCE": admission.LIGHT, "METAL_AFFECTED": admission.LIGHT,
                          "WORKER_QUALIFICATION": admission.HEAVY,
                          "BROWSER_DIAGNOSTIC": admission.HEAVY}, admission.SUITE_CLASSES)
        for flag, expected in admission.SUITE_CLASSES.items():
            for affected in ("//a:b", admission.NO_AFFECTED_TARGETS):
                with self.subTest(flag=flag, affected=affected):
                    self.assertEqual(expected, self._class("false", affected, {flag: "true"}))
                    self.assertEqual(admission.LIGHT,
                                     self._class("false", affected, {flag: "false"}))

    def test_one_heavy_suite_among_light_ones_makes_a_run_heavy(self):
        suites = dict.fromkeys(admission.SUITE_CLASSES, "true")
        self.assertEqual(admission.HEAVY, self._class("false", "//a:b", suites))
        light = {flag: "true" for flag, cls in admission.SUITE_CLASSES.items()
                 if cls == admission.LIGHT}
        self.assertEqual(admission.LIGHT, self._class("false", "//a:b", light))

    def test_a_light_suite_does_not_make_a_large_selection_light(self):
        large = " ".join("//donner/base:t%d" % index for index in range(65))
        self.assertEqual(admission.HEAVY, self._class("false", large, {"WGPU_REFERENCE": "true"}))
        self.assertEqual(admission.HEAVY, self._class("true", "//a:b", {"WGPU_REFERENCE": "true"}))

    def test_a_new_suite_is_heavy_until_it_is_classified(self):
        verdict = admission.classify("false", "//a:b", {"NEW_SUITE": "true"})
        self.assertEqual((admission.HEAVY, "the added suite NEW_SUITE has no class yet", False),
                         verdict)
        self.assertEqual(admission.HEAVY, self._classify_flags("//a:b", "SUITE_NEW_SUITE"))
        self.assertEqual(admission.LIGHT, self._classify_flags("//a:b", SUITE_NEW_SUITE="false"))
        with mock.patch.dict(admission.SUITE_CLASSES, NEW_SUITE=admission.LIGHT):
            self.assertEqual(admission.LIGHT, self._classify_flags("//a:b", "SUITE_NEW_SUITE"))

    def test_a_suite_flag_that_is_missing_or_unreadable_is_heavy(self):
        for flag in admission.SUITE_CLASSES:
            for value in ("", "True", "yes", None):
                with self.subTest(flag=flag, value=value):
                    self.assertEqual(admission.HEAVY, self._class("false", "//a:b", {flag: value}))
            with self.subTest(missing=flag):
                environ = {"PLANNER_FALLBACK": "false", "PLANNER_AFFECTED": "//a:b"}
                environ.update(("SUITE_" + other, "false") for other in admission.SUITE_CLASSES
                               if other != flag)
                verdict = admission.classify_environment(environ)
                self.assertEqual(admission.HEAVY, verdict.cls)
                self.assertIn(flag, verdict.reason)

    def test_the_classify_flags_reads_every_suite_flag(self):
        for flag, expected in admission.SUITE_CLASSES.items():
            with self.subTest(flag=flag):
                self.assertEqual(expected, self._classify_flags("//a:b", "SUITE_" + flag))

    def test_a_browser_change_is_classed_by_the_size_of_its_selection(self):
        # The planner sets browser_affected when the selection holds a browser test, so the
        # target count already covers that work.
        browser = ["//donner/editor/wasm/tests:t%d" % index for index in range(65)]
        for count, expected in ((14, admission.LIGHT), (64, admission.LIGHT),
                                (65, admission.HEAVY)):
            with self.subTest(count=count):
                self.assertEqual(expected, self._classify_flags(" ".join(browser[:count]),
                                                                  "BROWSER_AFFECTED"))
        self.assertEqual(admission.HEAVY, self._classify_flags(
            browser[0], "BROWSER_AFFECTED", PLANNER_FALLBACK="true"))

    def _classify_flags(self, affected, *true_flags, **environ):
        """The class for a selection when the classify step passes these flags as true."""
        return admission.classify_environment({
            "PLANNER_FALLBACK": "false", "PLANNER_AFFECTED": affected,
            **{"SUITE_" + flag: "false" for flag in admission.SUITE_CLASSES},
            **{flag: "true" for flag in true_flags}, **environ}).cls

    def test_only_the_size_of_a_selection_is_marked_as_only_large(self):
        # retest.py may make such a run light; every other reason for heavy stays.
        large = " ".join("//donner/base:t%d" % index for index in range(65))
        self.assertTrue(admission.classify("false", large, {"WGPU_REFERENCE": "true"}).only_large)
        for fallback, affected, suites in (
                ("true", large, {}), ("false", large, {"BROWSER_DIAGNOSTIC": "true"}),
                ("false", large, {"NEW_SUITE": "true"}), ("false", "//...", {}),
                ("false", "", {}), ("false", "//a:b", {})):
            with self.subTest(fallback=fallback, affected=affected[:20], suites=suites):
                self.assertFalse(admission.classify(fallback, affected, suites).only_large)

    def test_an_invalid_threshold_takes_the_default(self):
        for value in (None, "", "many", "-1"):
            with self.subTest(value=value):
                self.assertEqual(admission.LIGHT_MAX_TARGETS, admission._light_max_targets(value))
        self.assertEqual(0, admission._light_max_targets("0"))


_TURNSTILE_JOB = _LINUX_LANE + "-turnstile"


def _wait_step(cls, status="in_progress"):
    """The wait step as the jobs API lists it once the runner evaluated its name."""
    return {"name": "Wait for Linux self-hosted lane (%s %s)" % (admission.CLASS_MARKER, cls),
            "status": status, "number": 3}


def _turnstile(status, cls=None, step_status="in_progress", steps=None, name=_TURNSTILE_JOB):
    """A turnstile job; with `cls`, its listed steps include the class marker."""
    if steps is None:
        steps = [{"name": "Set up job", "status": "completed", "number": 1}]
        if cls is not None:
            steps.append(_wait_step(cls, step_status))
    return {"name": name, "status": status, "steps": steps}


def _pool_job(status):
    return {"name": _LINUX_LANE, "status": status}


def _waiting(cls):
    """A run waiting at its turnstile: the pool job is not listed while its needs run."""
    return {"jobs": [_turnstile("in_progress", cls)]}


def _holding(cls, pool_status="in_progress"):
    """A run admitted with class `cls` whose pool job is listed."""
    return {"jobs": [_turnstile("completed", cls, "completed"), _pool_job(pool_status)]}


def _decide_by_class(me, runs, mine, capacity=4, heavy_capacity=2):
    return admission.decide({"capacity": capacity, "heavy_capacity": heavy_capacity,
                             "class": mine, "turnstile_job": _TURNSTILE_JOB, "me": me,
                             "pool": [_LINUX_LANE], "runs": runs})


class RunClassTests(unittest.TestCase):
    def test_the_marker_step_names_the_class_and_the_job_the_phase(self):
        self.assertEqual((admission.LIGHT, admission.WAITING),
                         admission.run_class(_waiting("light"), _TURNSTILE_JOB))
        self.assertEqual((admission.HEAVY, admission.DECIDED),
                         admission.run_class(_holding("heavy"), _TURNSTILE_JOB))

    def test_a_finished_wait_step_is_decided_while_its_job_winds_down(self):
        payload = {"jobs": [_turnstile("in_progress", "light", "completed")]}
        self.assertEqual((admission.LIGHT, admission.DECIDED),
                         admission.run_class(payload, _TURNSTILE_JOB))

    def test_a_queued_turnstile_job_is_waiting_with_an_unknown_class(self):
        payload = {"jobs": [_turnstile("queued", steps=[])]}
        self.assertEqual((admission.HEAVY, admission.WAITING),
                         admission.run_class(payload, _TURNSTILE_JOB))

    def test_a_malformed_or_unevaluated_marker_reads_heavy(self):
        for name in ("Wait (RE admission class: ${{ steps.classify.outputs.class }})",
                     "Wait (RE admission class: )", "Wait (RE admission class: medium)",
                     "Wait (RE admission class: lightweight)", "Wait (RE admission class:light)",
                     "Wait (RE admission class: light) extra"):
            with self.subTest(name=name):
                payload = {"jobs": [_turnstile("in_progress", steps=[
                    {"name": name, "status": "in_progress"}])]}
                self.assertEqual((admission.HEAVY, admission.WAITING),
                                 admission.run_class(payload, _TURNSTILE_JOB))
        for steps in (None, "steps", [None, 3, {"name": None}]):
            with self.subTest(steps=steps):
                payload = {"jobs": [_turnstile("in_progress", steps=steps)]}
                self.assertEqual(admission.HEAVY,
                                 admission.run_class(payload, _TURNSTILE_JOB)[0])

    def test_conflicting_markers_read_heavy(self):
        payload = {"jobs": [_turnstile("in_progress", steps=[_wait_step("light"),
                                                             _wait_step("heavy")])]}
        self.assertEqual(admission.HEAVY, admission.run_class(payload, _TURNSTILE_JOB)[0])
        payload = {"jobs": [_turnstile("in_progress", steps=[_wait_step("light"),
                                                             _wait_step("light")])]}
        self.assertEqual(admission.HEAVY, admission.run_class(payload, _TURNSTILE_JOB)[0])

    def test_a_marker_outside_the_turnstile_job_is_ignored(self):
        payload = {"jobs": [_turnstile("completed", steps=[]),
                            {"name": "macos", "status": "in_progress",
                             "steps": [_wait_step("light")]}]}
        self.assertEqual((admission.HEAVY, admission.DECIDED),
                         admission.run_class(payload, _TURNSTILE_JOB))

    def test_a_called_workflow_turnstile_job_is_read(self):
        payload = {"jobs": [_turnstile("in_progress", "light",
                                       name="base-change-ci / " + _TURNSTILE_JOB)]}
        self.assertEqual((admission.LIGHT, admission.WAITING),
                         admission.run_class(payload, _TURNSTILE_JOB))

    def test_no_turnstile_job_or_an_unreadable_listing_has_no_phase(self):
        for payload in (None, {"jobs": []}, {"jobs": [_pool_job("queued")]},
                        {"total_count": 3, "jobs": [_turnstile("in_progress", "light")]}):
            with self.subTest(payload=payload):
                self.assertEqual((admission.HEAVY, None),
                                 admission.run_class(payload, _TURNSTILE_JOB))


def _attempt_time(attempt, seconds=0):
    """An Actions API time `seconds` into workflow attempt `attempt`; attempts are an hour apart."""
    return "2026-01-01T%02d:%02d:%02dZ" % (attempt, seconds // 60, seconds % 60)


def _attempt_started(attempt):
    return datetime(2026, 1, 1, attempt, tzinfo=timezone.utc).timestamp()


class AttemptAdmissionTests(unittest.TestCase):
    """A rerun inherits only admission proved by its own workflow attempt."""

    @staticmethod
    def _job(attempt, cls="light", *, ran=None):
        """The turnstile job listed under `attempt`, recording the wait attempt `ran` performed.

        A rerun that does not wait again lists the earlier wait under the new attempt: a record
        created when the rerun began, with the earlier execution's times.
        """
        ran = attempt if ran is None else ran
        turnstile = _turnstile("completed", cls, "completed")
        turnstile.update({"conclusion": "success", "run_attempt": attempt,
                          "created_at": _attempt_time(attempt, 205 if ran == attempt else 11),
                          "started_at": _attempt_time(ran, 207),
                          "completed_at": _attempt_time(ran, 235)})
        turnstile["steps"][-1]["conclusion"] = "success"
        return turnstile

    @classmethod
    def _payload(cls, attempt, demand="light", *, total_count=1, ran=None):
        return {"total_count": total_count, "jobs": [cls._job(attempt, demand, ran=ran)]}

    @staticmethod
    def _class(payload, attempt):
        return admission.attempt_admission_class(payload, _TURNSTILE_JOB, attempt,
                                                 _attempt_started(attempt))

    def test_same_attempt_success_with_matching_class_is_admitted(self):
        self.assertTrue(admission.attempt_admitted(
            self._payload(2), _TURNSTILE_JOB, 2, admission.LIGHT, _attempt_started(2)))

    def test_inherited_or_mismatched_admission_is_not_current(self):
        cases = (
            (self._payload(1), 2, admission.LIGHT),
            (self._payload(2, "heavy"), 2, admission.LIGHT),
            (self._payload(2), 3, admission.LIGHT),
        )
        for payload, attempt, cls in cases:
            with self.subTest(payload=payload, attempt=attempt, cls=cls):
                self.assertFalse(admission.attempt_admitted(
                    payload, _TURNSTILE_JOB, attempt, cls, _attempt_started(attempt)))

    def test_wait_carried_into_a_rerun_attempt_is_not_current(self):
        for ran in (1, 2):
            with self.subTest(ran=ran):
                payload = self._payload(3, "heavy", ran=ran)
                self.assertIsNone(self._class(payload, 3))
                self.assertEqual(admission.HEAVY, admission.inherited_admission_class(
                    payload, _TURNSTILE_JOB, 3))
        self.assertEqual(admission.HEAVY, self._class(self._payload(3, "heavy"), 3))

    def test_current_admission_needs_every_time_to_place_the_wait_in_the_attempt(self):
        started = _attempt_started(2)
        changes = (
            # Each signal alone: the wait predates the attempt, or the record postdates the wait.
            {"created_at": _attempt_time(1, 205), "started_at": _attempt_time(1, 207),
             "completed_at": _attempt_time(1, 235)},
            {"created_at": _attempt_time(2, 208)},
            {"completed_at": _attempt_time(2, 206)},
            {"created_at": None}, {"started_at": None}, {"completed_at": None},
            {"started_at": "2026-01-01 02:03:27"}, {"created_at": 1767232800},
        )
        for change in changes:
            with self.subTest(change=change):
                payload = self._payload(2)
                payload["jobs"][0].update(change)
                self.assertIsNone(admission.attempt_admission_class(
                    payload, _TURNSTILE_JOB, 2, started))
        for unknown in (None, "", "2026-01-01T02:00:00Z", True):
            with self.subTest(attempt_started=unknown):
                self.assertIsNone(admission.attempt_admission_class(
                    self._payload(2), _TURNSTILE_JOB, 2, unknown))
        # A wait that starts in the second the attempt does still belongs to it.
        payload = self._payload(2)
        payload["jobs"][0].update(created_at=_attempt_time(2), started_at=_attempt_time(2))
        self.assertEqual(admission.LIGHT, admission.attempt_admission_class(
            payload, _TURNSTILE_JOB, 2, started))

    def test_missing_duplicate_or_incomplete_metadata_fails_closed(self):
        duplicate = self._payload(2)
        duplicate["jobs"].append(dict(duplicate["jobs"][0]))
        cases = (
            None,
            {"jobs": []},
            {"jobs": self._payload(2)["jobs"]},
            self._payload(2, total_count=2),
            {"jobs": [{"name": _TURNSTILE_JOB, "status": "completed",
                        "conclusion": "success"}]},
            duplicate,
        )
        for payload in cases:
            with self.subTest(payload=payload):
                self.assertFalse(admission.attempt_admitted(
                    payload, _TURNSTILE_JOB, 2, admission.LIGHT, _attempt_started(2)))
                self.assertIsNone(admission.inherited_admission_class(
                    payload, _TURNSTILE_JOB, 3))

    def test_skipped_or_failed_wait_step_cannot_authorize_the_attempt(self):
        for conclusion in ("skipped", "failure", "cancelled", None):
            with self.subTest(conclusion=conclusion):
                payload = self._payload(2)
                payload["jobs"][0]["steps"][-1]["conclusion"] = conclusion
                self.assertIsNone(self._class(payload, 2))

        for name in ("Wait (RE admission class: medium)",
                     "Wait (RE admission class: ${{ steps.classify.outputs.class }})"):
            with self.subTest(name=name):
                payload = self._payload(2)
                payload["jobs"][0]["steps"][-1]["name"] = name
                self.assertIsNone(self._class(payload, 2))

    def test_targeted_rerun_inherits_only_the_latest_exact_successful_wait(self):
        first = self._job(1, "heavy")
        skipped = self._job(2, "light")
        skipped["steps"][-1]["conclusion"] = "skipped"
        payload = {"total_count": 2, "jobs": [first, skipped]}
        self.assertIsNone(admission.inherited_admission_class(payload, _TURNSTILE_JOB, 3))
        payload["jobs"].pop()
        payload["total_count"] = 1
        self.assertEqual(admission.inherited_admission_class(payload, _TURNSTILE_JOB, 3),
                         admission.HEAVY)
        payload["jobs"][0]["steps"][-1]["conclusion"] = "failure"
        self.assertIsNone(admission.inherited_admission_class(payload, _TURNSTILE_JOB, 3))

    def test_targeted_rerun_reads_its_own_carried_wait_before_an_earlier_attempt(self):
        # Attempt 2 reran everything as a light run; attempt 3 reran only the pool job.
        jobs = [self._job(1, "heavy"), self._job(2, "light"), self._job(3, "light", ran=2)]
        payload = {"total_count": 3, "jobs": jobs}
        self.assertEqual(admission.LIGHT, admission.inherited_admission_class(
            payload, _TURNSTILE_JOB, 3))
        # Until the listing shows the carried record, the latest earlier attempt answers.
        earlier = {"total_count": 2, "jobs": jobs[:2]}
        self.assertEqual(admission.LIGHT, admission.inherited_admission_class(
            earlier, _TURNSTILE_JOB, 3))
        # A record of a later attempt is never read.
        self.assertEqual(admission.HEAVY, admission.inherited_admission_class(
            payload, _TURNSTILE_JOB, 1))
        jobs[2]["steps"][-1]["conclusion"] = "failure"
        self.assertIsNone(admission.inherited_admission_class(payload, _TURNSTILE_JOB, 3))


class ClassAdmissionTests(unittest.TestCase):
    """Admission by class: four slots, at most two of them heavy."""

    def test_light_is_admitted_while_two_heavy_runs_hold(self):
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy"))]
        decision = _decide_by_class(100, runs, "light")
        self.assertEqual((2, 2), (decision["occupancy"], decision["heavy"]))
        self.assertTrue(decision["admit"])
        self.assertEqual(["10 (active, heavy)", "11 (active, heavy)"], decision["blockers"])

    def test_heavy_is_blocked_at_the_heavy_cap(self):
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy", "queued"))]
        decision = _decide_by_class(100, runs, "heavy")
        self.assertFalse(decision["admit"])
        self.assertEqual(1, decision["deficit"])
        self.assertTrue(_decide_by_class(100, runs[:1], "heavy")["admit"])

    def test_capacity_is_the_hard_stop_for_light_runs(self):
        runs = [_run(10, _holding("heavy")), _run(11, _holding("light")),
                _run(12, _holding("light")), _run(13, _holding("light"))]
        decision = _decide_by_class(100, runs, "light")
        self.assertEqual(4, decision["occupancy"])
        self.assertFalse(decision["admit"])
        self.assertTrue(_decide_by_class(100, runs[:3], "light")["admit"])

    def test_an_unknown_class_counts_heavy(self):
        unknown = [
            {"jobs": [_pool_job("in_progress")]},  # no turnstile job listed
            {"jobs": [_turnstile("completed", steps=[]), _pool_job("in_progress")]},
            {"jobs": [_turnstile("completed", "medium", "completed"), _pool_job("queued")]},
            None,  # unreadable
        ]
        for payload in unknown:
            with self.subTest(payload=payload):
                runs = [_run(10, _holding("heavy")), _run(11, payload)]
                decision = _decide_by_class(100, runs, "heavy")
                self.assertEqual(2, decision["heavy"])
                self.assertFalse(decision["admit"])
                self.assertTrue(_decide_by_class(100, runs, "light")["admit"])

    def test_an_unknown_own_class_is_heavy(self):
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy"))]
        for mine in ("", None, "medium", "Light"):
            with self.subTest(mine=mine):
                self.assertFalse(_decide_by_class(100, runs, mine)["admit"])

    def test_an_older_eligible_heavy_waiter_is_not_passed_by_a_younger_light_run(self):
        # Three slots held, one heavy: the older heavy waiter fits and takes the last slot.
        runs = [_run(10, _holding("heavy")), _run(11, _holding("light")),
                _run(12, _holding("light")), _run(20, _waiting("heavy"))]
        decision = _decide_by_class(100, runs, "light")
        self.assertFalse(decision["admit"])
        self.assertIn("20 (queued ahead, heavy)", decision["blockers"])
        self.assertTrue(_decide_by_class(20, runs, "heavy")["admit"])

    def test_an_older_heavy_waiter_blocked_by_the_heavy_cap_does_not_block_light(self):
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy")),
                _run(20, _waiting("heavy")), _run(21, _waiting("heavy"))]
        decision = _decide_by_class(100, runs, "light")
        self.assertTrue(decision["admit"])
        self.assertEqual(2, decision["occupancy"])
        self.assertFalse(_decide_by_class(20, runs, "heavy")["admit"])

    def test_a_younger_heavy_never_passes_an_older_heavy(self):
        runs = [_run(10, _holding("heavy")), _run(20, _waiting("heavy"))]
        self.assertFalse(_decide_by_class(100, runs, "heavy")["admit"])
        self.assertTrue(_decide_by_class(20, runs, "heavy")["admit"])

    def test_an_older_light_waiter_that_fits_goes_first(self):
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy")),
                _run(12, _holding("light")), _run(20, _waiting("light"))]
        self.assertFalse(_decide_by_class(100, runs, "light")["admit"])
        self.assertTrue(_decide_by_class(20, runs, "light")["admit"])

    def test_light_runs_cannot_starve_a_heavy_waiter(self):
        # A heavy waiter blocked by the heavy cap, then light runs keep arriving and taking the
        # free slots. When a heavy holder finishes, the waiter is admitted and the next light
        # run is not.
        world = {10: _holding("heavy"), 11: _holding("heavy"), 20: _waiting("heavy")}

        def runs():
            return [_run(run_id, payload) for run_id, payload in sorted(world.items())]

        for light in (30, 31):
            world[light] = _waiting("light")
            self.assertTrue(_decide_by_class(light, runs(), "light")["admit"])
            world[light] = _holding("light")
            self.assertFalse(_decide_by_class(20, runs(), "heavy")["admit"])
        world[32] = _waiting("light")
        self.assertFalse(_decide_by_class(32, runs(), "light")["admit"])  # four held
        world[10] = {"jobs": [_turnstile("completed", "heavy", "completed"),
                              _pool_job("completed")]}
        self.assertTrue(_decide_by_class(20, runs(), "heavy")["admit"])
        self.assertFalse(_decide_by_class(32, runs(), "light")["admit"])

    def test_a_newer_admitted_run_holds_its_slot(self):
        # A newer light run admitted past a capped heavy waiter counts as soon as its wait
        # finished, before its pool job is listed or picked up.
        heavy = [_run(10, _holding("heavy")), _run(11, _holding("heavy")),
                 _run(12, _holding("light"))]
        for payload in ({"jobs": [_turnstile("completed", "light", "completed")]},
                        {"jobs": [_turnstile("in_progress", "light", "completed")]},
                        _holding("light", "queued"), _holding("light")):
            with self.subTest(payload=payload):
                decision = _decide_by_class(20, heavy + [_run(30, payload)], "heavy")
                self.assertEqual(4, decision["occupancy"])
                self.assertFalse(decision["admit"])

    def test_newer_waiting_runs_do_not_block_us(self):
        runs = [_run(200 + index, _waiting(cls)) for index, cls in
                enumerate(("heavy", "light", "heavy", "light", "light"))]
        runs.append(_run(210, {"jobs": [_turnstile("queued", steps=[])]}))
        runs.append(_run(211, {"jobs": [{"name": "gatekeeper", "status": "in_progress"}]}))
        for mine in ("heavy", "light"):
            with self.subTest(mine=mine):
                decision = _decide_by_class(100, runs, mine)
                self.assertEqual(0, decision["occupancy"])
                self.assertTrue(decision["admit"])

    def test_an_older_run_without_a_readable_turnstile_holds_a_heavy_slot(self):
        # Still initializing, or a run of a workflow revision without the class marker: held as
        # before, and heavy.
        for payload in ({"jobs": [{"name": "gatekeeper", "status": "in_progress"}]}, {"jobs": []},
                        {"jobs": [_main_job(_TURNSTILE_JOB, "completed", "success"),
                                  _pool_job("queued")]}):
            with self.subTest(payload=payload):
                runs = [_run(10, _holding("heavy")), _run(11, payload)]
                self.assertFalse(_decide_by_class(100, runs, "heavy")["admit"])

    def test_an_older_run_without_a_readable_turnstile_is_held_not_queued(self):
        # Held, it takes a slot even when it would not fit as a waiter: with two heavy runs
        # holding, a light run still sees all four slots taken.
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy")),
                _run(12, {"jobs": [{"name": "gatekeeper", "status": "in_progress"}]}),
                _run(13, _holding("light"))]
        decision = _decide_by_class(100, runs, "light")
        self.assertEqual(4, decision["occupancy"])
        self.assertFalse(decision["admit"])

    def test_waiters_that_do_not_fit_are_counted_in_the_deficit_and_reported(self):
        # Two heavy runs hold; three older heavy runs wait at the heavy cap. A heavy run needs
        # four heavy releases; a light run needs none and is admitted.
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy")),
                _run(12, _waiting("heavy")), _run(13, _waiting("heavy")),
                _run(14, _waiting("heavy"))]
        heavy = _decide_by_class(100, runs, "heavy")
        self.assertFalse(heavy["admit"])
        self.assertEqual(4, heavy["deficit"])
        self.assertIn("12 (waiting ahead, heavy)", heavy["blockers"])
        self.assertTrue(_decide_by_class(100, runs, "light")["admit"])
        # With every slot taken, a light run waits behind older light and heavy waiters alike.
        full = runs[:2] + [_run(15, _holding("light")), _run(16, _holding("light")),
                           _run(17, _waiting("light"))]
        light = _decide_by_class(100, full, "light")
        self.assertFalse(light["admit"])
        self.assertEqual(2, light["deficit"])

    def test_the_queue_admits_exactly_what_fits_in_order(self):
        # Eight runs arrive at once; each decides against the same world.
        classes = {10: "heavy", 11: "light", 12: "heavy", 13: "heavy", 14: "light", 15: "light",
                   16: "light", 17: "heavy"}
        world = [_run(run_id, _waiting(cls)) for run_id, cls in classes.items()]
        admitted = [run_id for run_id, cls in classes.items()
                    if _decide_by_class(run_id, world, cls)["admit"]]
        self.assertEqual([10, 11, 12, 14], admitted)

    def test_the_heavy_cap_is_bounded_by_capacity(self):
        runs = [_run(10, _holding("light"))]
        self.assertFalse(_decide_by_class(100, runs, "heavy", capacity=1, heavy_capacity=3)["admit"])
        self.assertTrue(_decide_by_class(100, [], "heavy", capacity=2, heavy_capacity=0)["admit"])
        self.assertFalse(_decide_by_class(100, [_run(10, _holding("heavy"))], "heavy", capacity=2,
                                          heavy_capacity=0)["admit"])

    def test_without_a_heavy_cap_the_class_is_ignored(self):
        # The same world as test_light_is_admitted_while_two_heavy_runs_hold, decided by the
        # original rules: two slots, both taken.
        runs = [_run(10, _holding("heavy")), _run(11, _holding("heavy"))]
        for extra in ({}, {"heavy_capacity": None}, {"heavy_capacity": ""}):
            with self.subTest(extra=extra):
                request = dict({"capacity": 2, "class": "light", "me": 100,
                                "pool": [_LINUX_LANE], "runs": runs}, **extra)
                self.assertEqual({"occupancy": 2, "admit": False,
                                  "blockers": ["10 (active)", "11 (active)"]},
                                 admission.decide(request))


def _prioritized(run_id, payload, priority):
    return dict(_run(run_id, payload), priority=priority)


def _decide_ranked(me, runs, mine, my_priority, capacity=4, heavy_capacity=2):
    return admission.decide({"capacity": capacity, "heavy_capacity": heavy_capacity,
                             "class": mine, "turnstile_job": _TURNSTILE_JOB, "me": me,
                             "my_priority": my_priority, "pool": [_LINUX_LANE], "runs": runs})


class RankedClassAdmissionTests(unittest.TestCase):
    """Class admission ranks runs by priority first, then by age."""

    def test_an_older_run_admitted_moments_ago_counts_against_a_priority_newcomer(self):
        # Run 10 (priority 0) was admitted: its wait step completed, but its turnstile job is
        # still winding down and its pool job is not listed yet. A priority-1 newcomer ranks
        # ahead of it and must still count the slot it is about to use.
        just_admitted = {"jobs": [_turnstile("in_progress", "heavy", "completed")]}
        runs = [_run(9, _holding("heavy")), _run(10, just_admitted)]
        decision = _decide_ranked(100, runs, "heavy", my_priority=1)
        self.assertEqual((2, 2), (decision["occupancy"], decision["heavy"]))
        self.assertFalse(decision["admit"])
        self.assertIn("10 (absent, heavy)", decision["blockers"])

    def test_a_lower_ranked_run_still_waiting_yields_to_a_priority_newcomer(self):
        runs = [_run(9, _holding("heavy")), _run(10, _waiting("heavy"))]
        decision = _decide_ranked(100, runs, "heavy", my_priority=1)
        self.assertTrue(decision["admit"])
        self.assertEqual(["9 (active, heavy)"], decision["blockers"])

    def test_a_newer_priority_waiter_is_placed_ahead_of_an_older_run(self):
        runs = [_run(9, _holding("heavy")), _prioritized(200, _waiting("heavy"), 1)]
        decision = _decide_ranked(100, runs, "heavy", my_priority=0)
        self.assertFalse(decision["admit"])
        self.assertEqual(["200 (queued ahead, heavy, priority=1)", "9 (active, heavy)"],
                         decision["blockers"])
        self.assertTrue(_decide_ranked(100, runs, "light", my_priority=0)["admit"])

    def test_a_priority_heavy_waiter_at_the_heavy_cap_does_not_block_a_light_run(self):
        runs = [_run(9, _holding("heavy")), _run(10, _holding("heavy")),
                _prioritized(200, _waiting("heavy"), 1)]
        decision = _decide_ranked(100, runs, "light", my_priority=0)
        self.assertTrue(decision["admit"])
        self.assertIn("200 (waiting ahead, heavy, priority=1)", decision["blockers"])
        self.assertFalse(_decide_ranked(100, runs, "heavy", my_priority=0)["admit"])

    def test_within_a_priority_the_older_waiter_goes_first(self):
        runs = [_run(9, _holding("heavy")), _prioritized(150, _waiting("heavy"), 1),
                _prioritized(250, _waiting("heavy"), 1)]
        decision = _decide_ranked(200, runs, "heavy", my_priority=1)
        self.assertFalse(decision["admit"])
        self.assertEqual(["150 (queued ahead, heavy, priority=1)", "9 (active, heavy)"],
                         decision["blockers"])


class WorkflowResolutionTests(unittest.TestCase):
    def test_matching_pool_workflows_are_resolved_by_filename(self):
        payload = {
            "workflows": [
                {"id": 1413161, "path": ".github/workflows/main.yml"},
                {"id": 6956149, "path": ".github/workflows/coverage.yml"},
                {"id": 261869672, "path": ".github/workflows/editor_wasm.yml"},
            ]
        }
        self.assertEqual(
            admission.workflow_ids(payload, ["main.yml", "coverage.yml"]),
            [1413161, 6956149],
        )


# The advisory shadow lane's own pool of one (macos-remote-shadow), as the jobs API reports it. A
# job still waiting on `needs` is not listed at all, so a run whose Linux lane is still going has no
# shadow job yet.
_SHADOW_LANE = "macos-remote-shadow"
_SHADOW_POOL = [_SHADOW_LANE]


class ShadowPoolTests(unittest.TestCase):
    def _decide(self, runs, me=20):
        return _decide(me, runs, capacity=1, pool=_SHADOW_POOL)

    def test_an_older_run_still_in_its_linux_lane_holds_the_slot(self):
        # Its shadow job is not listed yet, which reads as absent and may still be created.
        older = _run(10, _jobs((_LINUX_LANE, "in_progress")))
        self.assertEqual(admission.ABSENT, admission.pool_state(older["jobs"], _SHADOW_POOL))
        self.assertFalse(self._decide([older])["admit"])

    def test_a_running_or_queued_shadow_job_holds_the_slot(self):
        for status in ("in_progress", "queued", "waiting"):
            with self.subTest(status=status):
                older = _run(10, _jobs((_LINUX_LANE, "completed"), (_SHADOW_LANE, status)))
                self.assertFalse(self._decide([older])["admit"])

    def test_a_skipped_or_finished_shadow_job_releases_the_slot(self):
        older = _run(10, _jobs((_LINUX_LANE, "completed"), (_SHADOW_LANE, "completed")))
        self.assertEqual(admission.CLEAR, admission.pool_state(older["jobs"], _SHADOW_POOL))
        self.assertTrue(self._decide([older])["admit"])

    def test_a_newer_run_blocks_only_while_its_shadow_job_runs(self):
        self.assertTrue(self._decide([_run(30, _jobs((_LINUX_LANE, "in_progress")))])["admit"])
        self.assertFalse(self._decide([_run(30, _jobs((_LINUX_LANE, "completed"),
                                                      (_SHADOW_LANE, "in_progress")))])["admit"])

    def test_the_linux_pool_never_counts_the_shadow_job(self):
        # The shadow job runs outside the Linux lane's accounting (see docs/building.md).
        payload = _jobs((_LINUX_LANE, "completed"), (_SHADOW_LANE, "in_progress"))
        self.assertEqual(admission.CLEAR, admission.pool_state(payload, [_LINUX_LANE]))


# The jobs the shadow job needs, first the Linux lane that every run of the pool workflows lists.
_SHADOW_UPSTREAM = [_LINUX_LANE, _SHADOW_LANE + "-turnstile"]
_GRACE = 300.0


def _epoch(stamp):
    return datetime.strptime(stamp, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=timezone.utc).timestamp()


def _job(name, status, conclusion=None, started_at=None, completed_at=None):
    """One job as /actions/runs/{id}/jobs lists it (the fields admission reads)."""
    return {"name": name, "status": status, "conclusion": conclusion,
            "started_at": started_at, "completed_at": completed_at}


# Sanitized shapes of real runs of this repository (2026-11-16).
# A push to main: the Linux lane is skipped, so neither shadow job is ever listed.
_MAIN_PUSH = {"jobs": [
    _job("gatekeeper", "completed", "success", "2026-11-16T01:10:40Z", "2026-11-16T01:12:04Z"),
    _job("linux-self-hosted-turnstile", "completed", "skipped", "2026-11-16T01:12:06Z",
         "2026-11-16T01:12:06Z"),
    _job(_LINUX_LANE, "completed", "skipped", "2026-11-16T01:12:06Z", "2026-11-16T01:12:06Z"),
    _job("macos", "in_progress", None, "2026-11-16T01:12:10Z", None)]}
# A pull request whose workflow revision has no shadow jobs, after its Linux lane passed.
_OTHER_PULL_REQUEST = {"jobs": [
    _job("linux-self-hosted-turnstile", "completed", "success", "2026-11-16T01:54:26Z",
         "2026-11-16T01:55:48Z"),
    _job(_LINUX_LANE, "completed", "success", "2026-11-16T01:55:50Z", "2026-11-16T02:01:56Z"),
    _job("macos-browser", "in_progress", None, "2026-11-16T01:56:02Z", None)]}
# A pull request with the shadow jobs that did not opt in: both are listed as skipped at once.
_OPTED_OUT = {"jobs": [
    _job(_LINUX_LANE, "completed", "success", "2026-11-15T23:32:43Z", "2026-11-15T23:38:14Z"),
    _job(_SHADOW_LANE + "-turnstile", "completed", "skipped", "2026-11-15T23:38:14Z",
         "2026-11-15T23:38:14Z"),
    _job(_SHADOW_LANE, "completed", "skipped", "2026-11-15T23:38:14Z", "2026-11-15T23:38:14Z")]}
# A pull request still in its Linux lane.
_IN_LINUX_LANE = {"jobs": [
    _job("linux-self-hosted-turnstile", "completed", "success", "2026-11-16T01:58:24Z",
         "2026-11-16T01:59:44Z"),
    _job(_LINUX_LANE, "in_progress", None, "2026-11-16T02:03:05Z", None)]}
# An opted-in pull request waiting at its own shadow turnstile: the shadow job is not listed yet.
_AT_SHADOW_TURNSTILE = {"jobs": [
    _job(_LINUX_LANE, "completed", "success", "2026-11-16T01:22:46Z", "2026-11-16T01:51:02Z"),
    _job(_SHADOW_LANE + "-turnstile", "in_progress", None, "2026-11-16T01:51:04Z", None)]}


class ShadowUpstreamTests(unittest.TestCase):
    """A run whose shadow job is absent holds the shadow slot only while it may still create it."""

    def _state(self, payload, now):
        return admission.pool_state(payload, _SHADOW_POOL, _SHADOW_UPSTREAM, _epoch(now), _GRACE)

    def test_a_main_push_with_a_skipped_linux_lane_never_holds_the_slot(self):
        # At once, inside the grace: a skipped Linux lane can never create the shadow job.
        self.assertEqual(admission.CLEAR, self._state(_MAIN_PUSH, "2026-11-16T01:12:10Z"))

    def test_a_run_without_shadow_jobs_releases_the_slot_after_the_grace(self):
        self.assertEqual(admission.ABSENT, self._state(_OTHER_PULL_REQUEST, "2026-11-16T02:02:56Z"))
        # Released, not clear: provisional, so the wait loop reads the run again every poll.
        self.assertEqual(admission.RELEASED,
                         self._state(_OTHER_PULL_REQUEST, "2026-11-16T02:07:00Z"))

    def test_the_grace_runs_from_the_last_upstream_completion(self):
        # The Linux lane ended ten minutes ago, the shadow turnstile admitted it one minute ago:
        # its shadow job may appear any moment.
        payload = {"jobs": [
            _job(_LINUX_LANE, "completed", "success", "2026-11-16T01:00:00Z",
                 "2026-11-16T01:20:00Z"),
            _job(_SHADOW_LANE + "-turnstile", "completed", "success", "2026-11-16T01:20:02Z",
                 "2026-11-16T01:29:00Z")]}
        self.assertEqual(admission.ABSENT, self._state(payload, "2026-11-16T01:30:00Z"))

    def test_a_cancelled_linux_lane_never_holds_the_slot(self):
        payload = {"jobs": [_job(_LINUX_LANE, "completed", "cancelled", "2026-11-16T01:00:00Z",
                                 "2026-11-16T01:10:00Z")]}
        self.assertEqual(admission.CLEAR, self._state(payload, "2026-11-16T01:10:01Z"))

    def test_a_jobs_listing_missing_a_page_holds_the_slot(self):
        payload = dict(_MAIN_PUSH, total_count=150)
        self.assertEqual(admission.ACTIVE, self._state(payload, "2026-11-16T01:12:10Z"))
        self.assertEqual(admission.ACTIVE, admission.pool_state(payload, [_LINUX_LANE]))
        # A complete listing, as the pool workflows' 10 to 13 jobs are today, reads as before.
        complete = dict(_MAIN_PUSH, total_count=len(_MAIN_PUSH["jobs"]))
        self.assertEqual(admission.CLEAR, self._state(complete, "2026-11-16T01:12:10Z"))
        self.assertEqual(admission.CLEAR, admission.pool_state(complete, [_LINUX_LANE]))

    def test_an_opted_out_run_lists_skipped_shadow_jobs(self):
        self.assertEqual(admission.CLEAR, self._state(_OPTED_OUT, "2026-11-15T23:38:15Z"))

    def test_a_run_still_in_its_linux_lane_holds_the_slot(self):
        self.assertEqual(admission.ABSENT, self._state(_IN_LINUX_LANE, "2026-11-16T05:00:00Z"))

    def test_an_opted_in_run_waiting_at_its_turnstile_holds_the_slot(self):
        self.assertEqual(admission.ABSENT,
                         self._state(_AT_SHADOW_TURNSTILE, "2026-11-16T03:00:00Z"))

    def test_an_unfinished_upstream_job_holds_even_with_a_completion_time(self):
        # The status decides, not a timestamp: a queued rerun of a job can carry an old one.
        payload = {"jobs": [_job(_LINUX_LANE, "queued", None, None, "2026-11-16T01:00:00Z")]}
        self.assertEqual(admission.ABSENT, self._state(payload, "2026-11-16T03:00:00Z"))

    def test_a_run_not_yet_listing_its_linux_lane_holds_the_slot(self):
        payload = {"jobs": [_job("gatekeeper", "in_progress")]}
        self.assertEqual(admission.ABSENT, self._state(payload, "2026-11-16T03:00:00Z"))

    def test_an_unreadable_completion_time_or_clock_holds_the_slot(self):
        payload = {"jobs": [_job(_LINUX_LANE, "completed", "success", None, "yesterday")]}
        self.assertEqual(admission.ABSENT, self._state(payload, "2026-11-16T03:00:00Z"))
        self.assertEqual(admission.ABSENT, admission.pool_state(
            _OTHER_PULL_REQUEST, _SHADOW_POOL, _SHADOW_UPSTREAM, None, _GRACE))

    def test_a_listed_shadow_job_or_an_api_failure_still_decides_first(self):
        for status, expected in (("queued", admission.PENDING),
                                 ("in_progress", admission.ACTIVE)):
            with self.subTest(status=status):
                payload = {"jobs": _MAIN_PUSH["jobs"] + [_job(_SHADOW_LANE, status)]}
                self.assertEqual(expected, self._state(payload, "2026-11-16T03:00:00Z"))
        self.assertEqual(admission.ACTIVE, self._state(None, "2026-11-16T03:00:00Z"))

    def test_without_upstream_every_run_without_a_pool_job_holds(self):
        # The Linux pool, and any pool that names no upstream, keeps the original rule.
        self.assertEqual(admission.ABSENT, admission.pool_state(_OTHER_PULL_REQUEST, _SHADOW_POOL))
        self.assertEqual(admission.ABSENT, admission.pool_state(
            {"jobs": [_job("gatekeeper", "completed", "success")]}, [_LINUX_LANE]))

    def test_the_queue_admits_past_runs_that_can_no_longer_take_the_slot(self):
        runs = [_run(10, _MAIN_PUSH), _run(11, _OTHER_PULL_REQUEST), _run(12, _OPTED_OUT)]
        request = {"capacity": 1, "me": 20, "pool": _SHADOW_POOL, "runs": runs,
                   "upstream": _SHADOW_UPSTREAM, "grace_seconds": _GRACE,
                   "now": _epoch("2026-11-16T02:30:00Z")}
        self.assertEqual({"occupancy": 0, "admit": True, "blockers": []},
                         admission.decide(request))
        request["runs"] = runs + [_run(13, _IN_LINUX_LANE)]
        self.assertEqual(["13 (absent)"], admission.decide(request)["blockers"])
        # Without the upstream data, the old rule counts the runs that never create the job.
        self.assertEqual(["10 (absent)", "11 (absent)"], admission.decide(
            dict(request, upstream=[], runs=runs))["blockers"])


def _main_job(name, status, conclusion=None, attempt=None):
    job = {"name": name, "status": status, "conclusion": conclusion}
    if attempt is not None:
        job["run_attempt"] = attempt
    return job


# The Linux pool's jobs listings as the Actions API returns them today, with the state the
# admission rules on main give each. The expected states and decisions below were produced by
# running main's admission.py (the revision this branch is based on) on these same fixtures;
# this branch's rules must give the same, since the gating Linux turnstile passes no upstream.
_LINUX_FIXTURES = (
    ("main push, Linux lane skipped", {"jobs": [
        _main_job("gatekeeper", "completed", "success"),
        _main_job(_LINUX_LANE + "-turnstile", "completed", "skipped"),
        _main_job(_LINUX_LANE, "completed", "skipped"), _main_job("macos", "in_progress")]},
     "clear"),
    ("pull request after its Linux lane", {"jobs": [
        _main_job(_LINUX_LANE + "-turnstile", "completed", "success"),
        _main_job(_LINUX_LANE, "completed", "success"),
        _main_job("macos-browser", "in_progress")]}, "clear"),
    ("opted out", {"jobs": [
        _main_job(_LINUX_LANE, "completed", "success"),
        _main_job(_SHADOW_LANE + "-turnstile", "completed", "skipped"),
        _main_job(_SHADOW_LANE, "completed", "skipped")]}, "clear"),
    ("in its Linux lane", {"jobs": [
        _main_job(_LINUX_LANE + "-turnstile", "completed", "success"),
        _main_job(_LINUX_LANE, "in_progress")]}, "active"),
    ("Linux lane queued", {"jobs": [
        _main_job(_LINUX_LANE + "-turnstile", "completed", "success"),
        _main_job(_LINUX_LANE, "queued")]}, "pending"),
    ("at its shadow turnstile", {"jobs": [
        _main_job(_LINUX_LANE, "completed", "success"),
        _main_job(_SHADOW_LANE + "-turnstile", "in_progress")]}, "clear"),
    ("before its Linux lane is listed", {"jobs": [_main_job("gatekeeper", "in_progress")]},
     "absent"),
    ("no jobs yet", {"jobs": []}, "absent"),
    ("called workflow in its Linux lane", {"jobs": [
        _main_job("base-change-ci / " + _LINUX_LANE, "in_progress")]}, "active"),
    # A partial rerun of a failed job other than the pool job keeps the completed Linux lane
    # job of the first attempt in the listing; it holds nothing.
    ("partial rerun, retained completed Linux lane", {"total_count": 3, "jobs": [
        _main_job(_LINUX_LANE, "completed", "success", 1),
        _main_job("macos", "in_progress", None, 2),
        _main_job("gatekeeper", "completed", "success", 1)]}, "clear"),
    ("partial rerun, Linux lane rerun", {"total_count": 3, "jobs": [
        _main_job(_LINUX_LANE, "queued", None, 2),
        _main_job("gatekeeper", "completed", "success", 1),
        _main_job("macos", "completed", "success", 1)]}, "pending"),
    ("complete listing with its count", {"total_count": 2, "jobs": [
        _main_job(_LINUX_LANE, "in_progress"), _main_job("macos", "queued")]}, "active"),
)


class LinuxTurnstileUnchangedTests(unittest.TestCase):
    """The gating Linux turnstile decides exactly as on main for today's listings."""

    def test_each_listing_reads_as_on_main(self):
        for name, payload, expected in _LINUX_FIXTURES:
            with self.subTest(listing=name):
                self.assertEqual(expected, admission.pool_state(payload, [_LINUX_LANE]))

    def test_the_admission_decision_is_main_s(self):
        runs = [_run(40 + index, payload)
                for index, (_, payload, _) in enumerate(_LINUX_FIXTURES)] + [_run(60, None)]
        blockers = ["43 (active)", "44 (pending)", "46 (absent)", "47 (absent)", "48 (active)",
                    "50 (pending)", "51 (active)", "60 (active)"]
        for capacity, admit in ((4, False), (8, False), (9, True)):
            with self.subTest(capacity=capacity):
                self.assertEqual({"occupancy": 8, "admit": admit, "blockers": blockers},
                                 admission.decide({"capacity": capacity, "me": 55,
                                                   "pool": [_LINUX_LANE], "runs": runs}))


class TurnstileWiringTests(unittest.TestCase):
    """The rules only help if the self-hosted lane is actually gated by them."""

    def setUp(self):
        self.action = _read("donner/.github/actions/re-turnstile/action.yml")
        self.loop = _read("donner/.github/actions/re-turnstile/turnstile.py")
        self.workflows = {"main.yml": _read("donner/.github/workflows/main.yml")}

    def _turnstile_usages(self, text):
        """Every `uses: ./.github/actions/re-turnstile` step's `with:` body, by lane."""
        pattern = re.compile(
            r"uses:\s*\./\.github/actions/re-turnstile\s*\n {8}with:\n"
            r"(?P<with>(?: {10}.*\n)+)"
        )
        usages = [match.group("with") for match in pattern.finditer(text)]
        return {re.search(r"(?m)^ +lane: (\S+)$", usage).group(1): usage for usage in usages}

    def test_the_linux_lane_is_gated_by_a_class_bounded_pool(self):
        usages = self._turnstile_usages(self.workflows["main.yml"])
        self.assertEqual({_LINUX_LANE}, set(usages))
        usage = usages[_LINUX_LANE]
        self.assertRegex(usage, r"(?m)^\s+pool: " + _LINUX_LANE + r"$")
        self.assertRegex(usage, r"(?m)^\s+pool-workflows: main\.yml pr_base_change\.yml$")
        self.assertRegex(usage, r"(?m)^\s+capacity: \"" + _EXPECTED_CAPACITY + r"\"$")
        self.assertRegex(usage, r"(?m)^\s+heavy-capacity: \"" + _EXPECTED_HEAVY_CAPACITY + r"\"$")
        self.assertRegex(usage, r"(?m)^\s+class: \$\{\{ steps\.classify\.outputs\.class \}\}$")
        self.assertRegex(usage, r"(?m)^\s+turnstile-job: " + _TURNSTILE_JOB + r"$")
        # The gating lane keeps the default fail-open timeout and the original absence rule.
        self.assertNotIn("timeout-result", usage)
        self.assertNotIn("pool-upstream", usage)
        self.assertNotIn("upstream-grace", usage)

    def test_the_wait_step_name_declares_the_class(self):
        # Other runs read this run's class from the wait step's name, so the name must carry the
        # marker admission.run_class looks for, evaluated from the classify step.
        body = self._job_body(self.workflows["main.yml"], _TURNSTILE_JOB)
        names = re.findall(r"(?m)^      - name: (.*)$", body)
        marked = [name for name in names if admission.CLASS_MARKER in name]
        self.assertEqual(['"Wait for Linux self-hosted lane (' + admission.CLASS_MARKER +
                          ' ${{ steps.classify.outputs.class }})"'], marked)
        classify = body.split("      - name: \"Classify remote-execution demand (", 1)[1]
        classify = classify.split("\n\n", 1)[0]
        self.assertIn("id: classify", classify)
        for line in ("PLANNER_FALLBACK: ${{ needs.determine-targets.outputs.fallback }}",
                     "PLANNER_AFFECTED: ${{ needs.determine-targets.outputs.affected }}",
                     "SUITE_WGPU_REFERENCE: ${{ needs.determine-targets.outputs.wgpu_reference }}",
                     "SUITE_METAL_AFFECTED: ${{ needs.determine-targets.outputs.metal_affected }}",
                     "SUITE_WORKER_QUALIFICATION: ${{ contains("
                     "github.event.pull_request.labels.*.name, 'ci:vm-qualification') }}",
                     "SUITE_BROWSER_DIAGNOSTIC: ${{ contains("
                     "github.event.pull_request.labels.*.name, 'ci:browser-context-probe') }}"):
            self.assertIn(line, classify)
        self.assertNotIn("BROWSER_AFFECTED", classify)
        self.assertEqual(set(admission.SUITE_CLASSES),
                         set(re.findall(r"(?m)^ +SUITE_(\w+): ", classify)))
        # The planner's outputs reach the script through the environment, never the script text.
        run = re.search(r"(?m)^        run: (.*)$", classify).group(1)
        self.assertNotIn("${{", run)
        self.assertIn("$(python3 .github/actions/re-turnstile/retest.py)", run)
        # A rendered, light marker reads as light.
        rendered = marked[0].strip('"').replace("${{ steps.classify.outputs.class }}", "light")
        payload = {"jobs": [_turnstile("in_progress", steps=[{"name": rendered,
                                                              "status": "in_progress"}])]}
        self.assertEqual((admission.LIGHT, admission.WAITING),
                         admission.run_class(payload, _TURNSTILE_JOB))

    def test_every_suite_the_job_adds_on_a_condition_has_a_class(self):
        # Adding a suite to the job without a class here would leave its cost out of the
        # admission. RUN_BROWSER adds one archive test; the target count covers the rest.
        body = self._job_body(self.workflows["main.yml"], _LINUX_LANE)
        conditions = re.findall(r'if \[\[ "\$(\w+)" == true \]\]; then\s+suites\+=', body)
        flags = {"RUN_METAL": "METAL_AFFECTED", "RUN_BROWSER": None}
        self.assertEqual(
            set(admission.SUITE_CLASSES),
            {flags.get(name, name) for name in conditions} - {None},
            "classify a new suite in SUITE_CLASSES and pass its flag to the classify step")

    def test_the_action_passes_the_class_inputs(self):
        for line in ("TURNSTILE_HEAVY_CAPACITY: ${{ inputs.heavy-capacity }}",
                     "TURNSTILE_CLASS: ${{ inputs.class }}",
                     "TURNSTILE_JOB: ${{ inputs.turnstile-job }}"):
            self.assertIn(line, self.action)
        self.assertRegex(self.action, r'heavy-capacity:\n(?:.*\n)*?\s+default: ""')
        self.assertRegex(self.action, r'  class:\n(?:.*\n)*?\s+default: "heavy"')

    def test_one_turnstile_admits_the_shared_native_graph(self):
        main = self.workflows["main.yml"]
        native = self._job_body(main, _LINUX_LANE)
        self.assertIn("linux-self-hosted-turnstile", native)
        self.assertIn("Test Linux and macOS with native platform transitions", native)
        self.assertNotIn("  macos-remote-shadow:", main)
        self.assertIn("TURNSTILE_POOL_UPSTREAM: ${{ inputs.pool-upstream }}", self.action)
        self.assertRegex(self.action, r'pool-upstream:\n(?:.*\n)*?\s+default: ""')

    def test_action_fails_closed_only_when_asked(self):
        self.assertRegex(self.action, r'timeout-result:\n(?:.*\n)*?\s+default: "proceed"')
        self.assertIn("value: ${{ steps.wait.outputs.admitted }}", self.action)
        self.assertIn('self.fail_closed = environ.get("TURNSTILE_TIMEOUT_RESULT") == "skip"',
                      self.loop)

    def test_every_workflow_that_calls_ci_shares_the_pool(self):
        directory = Path(_runfile("donner/.github/workflows/main.yml")).parent
        callers = sorted(
            path.name for path in directory.glob("*.y*ml")
            if re.search(r"(?m)^    uses: \./\.github/workflows/main\.yml\s*$",
                         path.read_text(encoding="utf-8")))
        self.assertEqual(callers, ["pr_base_change.yml"])
        for lane, usage in self._turnstile_usages(self.workflows["main.yml"]).items():
            listed = re.search(r"(?m)^\s+pool-workflows: (.+)$", usage).group(1).split()
            self.assertEqual(sorted(set(listed) - {"main.yml"}), callers,
                             "a workflow that calls main.yml can run %s, so its runs must be "
                             "counted by the turnstile" % lane)

    def _job_body(self, text, job):
        match = re.search(
            r"^  " + re.escape(job) + r":\n(.*?)(?=^  \S)", text, re.S | re.M
        )
        self.assertIsNotNone(match, job)
        return match.group(1)

    def test_wait_runs_on_a_hosted_prerequisite_job(self):
        # Waiting on the constrained pool itself deadlocks the queue. The
        # turnstile job must stay on a hosted runner.
        for name, text in self.workflows.items():
            for match in re.finditer(
                r"^  ([a-z0-9-]+turnstile):\n(.*?)(?=^  \S)", text, re.S | re.M
            ):
                self.assertIn("runs-on: ubuntu-", match.group(2), name)

    def test_no_concurrency_group_gates_the_self_hosted_lanes(self):
        # A job-level concurrency group cancels older pending runs, which is
        # the self-clogging behavior the turnstile exists to avoid. The
        # workflow-level group that dedupes superseded PR pushes is a different
        # mechanism and stays.
        body = self._job_body(self.workflows["main.yml"], _LINUX_LANE)
        self.assertNotIn("concurrency:", body)

    def test_fail_open_and_api_retry_properties_are_kept(self):
        self.assertIn("proceeding (fail-open)", self.loop)
        self.assertIn("retaining gate behind", self.loop)

    def test_action_defaults_preserve_single_lane_behavior(self):
        self.assertRegex(self.action, r"capacity:\n(?:.*\n)*?\s+default: \"1\"")

    def test_action_uses_tested_workflow_resolution(self):
        self.assertIn("admission.workflow_ids(", self.loop)
        self.assertIn("admission.decide(", self.loop)
        self.assertNotIn('$wanted[] | select($w.path | endswith("/" + .))', self.action)

    def test_priority_queue_wiring_and_action_defaults(self):
        usage = self._turnstile_usages(self.workflows["main.yml"])[_LINUX_LANE]
        self.assertRegex(usage, r"(?m)^\s+priority-label:\s*ci:priority$")
        self.assertIn("auto-priority-prefixes:", usage)
        self.assertRegex(self.action, r'priority:\n(?:.*\n)*?\s+default: "0"')
        self.assertRegex(self.action, r'priority-label:\n(?:.*\n)*?\s+default: ""')
        self.assertRegex(self.action, r'auto-priority-prefixes:\n(?:.*\n)*?\s+default: ""')
        self.assertIn("TURNSTILE_PRIORITY: ${{ inputs.priority }}", self.action)
        self.assertIn("TURNSTILE_PRIORITY_LABEL: ${{ inputs.priority-label }}", self.action)
        self.assertIn(
            "TURNSTILE_AUTO_PRIORITY_PREFIXES: ${{ inputs.auto-priority-prefixes }}", self.action
        )


class PriorityQueueAdmissionTests(unittest.TestCase):
    """Priority-ordered admission skips waiting normal runs without over-admitting."""

    def test_high_priority_newcomer_skips_waiting_normal_runs_but_counts_active(self):
        runs = [
            _run(10, _jobs((_LINUX_LANE, "in_progress"))),
            _run(20, _jobs(("gatekeeper", "completed"))),  # ABSENT (waiting)
            _run(30, _jobs(("gatekeeper", "completed"))),  # ABSENT (waiting)
        ]
        decision = admission.decide({
            "capacity": 2,
            "me": 200,
            "my_priority": 1,
            "pool": [_LINUX_LANE],
            "runs": runs,
        })
        self.assertEqual(
            decision,
            {"occupancy": 1, "admit": True, "blockers": ["10 (active)"]},
        )

        # At capacity 1, the active run still blocks the high-priority newcomer.
        blocked = admission.decide({
            "capacity": 1,
            "me": 200,
            "my_priority": 1,
            "pool": [_LINUX_LANE],
            "runs": runs,
        })
        self.assertEqual(
            blocked,
            {"occupancy": 1, "admit": False, "blockers": ["10 (active)"]},
        )

    def test_older_waiting_normal_run_yields_to_newer_high_priority_run(self):
        runs = [
            _run(10, _jobs((_LINUX_LANE, "in_progress"))),
            {"id": 200, "priority": 1, "jobs": _jobs(("gatekeeper", "completed"))},
        ]
        decision = admission.decide({
            "capacity": 2,
            "me": 45,
            "my_priority": 0,
            "pool": [_LINUX_LANE],
            "runs": runs,
        })
        self.assertEqual(
            decision,
            {
                "occupancy": 2,
                "admit": False,
                "blockers": ["200 (absent, priority=1)", "10 (active)"],
            },
        )

    def test_concurrent_high_priority_runs_preserve_strict_fifo_by_run_id(self):
        runs = [
            {"id": 150, "priority": 1, "jobs": _jobs(("gatekeeper", "completed"))},
            {"id": 250, "priority": 1, "jobs": _jobs(("gatekeeper", "completed"))},
        ]
        # Older high-priority run (150) blocks us (200), newer (250) yields to us.
        decision = admission.decide({
            "capacity": 1,
            "me": 200,
            "my_priority": 1,
            "pool": [_LINUX_LANE],
            "runs": runs,
        })
        self.assertEqual(
            decision,
            {
                "occupancy": 1,
                "admit": False,
                "blockers": ["150 (absent, priority=1)"],
            },
        )

    def test_committed_normal_run_after_turnstile_success_still_holds_slot(self):
        committed_jobs = {
            "jobs": [
                {
                    "name": f"{_LINUX_LANE}-turnstile",
                    "status": "completed",
                    "conclusion": "success",
                },
                {"name": _LINUX_LANE, "status": "queued"},
            ]
        }
        waiting_jobs = {
            "jobs": [
                {
                    "name": f"{_LINUX_LANE}-turnstile",
                    "status": "in_progress",
                    "conclusion": None,
                },
                {"name": _LINUX_LANE, "status": "queued"},
            ]
        }
        decision = admission.decide({
            "capacity": 1,
            "me": 200,
            "my_priority": 1,
            "pool": [_LINUX_LANE],
            "runs": [_run(40, committed_jobs), _run(41, waiting_jobs)],
        })
        self.assertEqual(
            decision,
            {"occupancy": 1, "admit": False, "blockers": ["40 (pending)"]},
        )

    def test_committed_normal_run_in_absent_handoff_window_still_holds_slot(self):
        # Between `<pool>-turnstile` completing with success and GitHub listing `<pool>`,
        # the run's pool state is ABSENT, yet its slot is already committed.
        handoff_jobs = {
            "jobs": [
                {
                    "name": f"{_LINUX_LANE}-turnstile",
                    "status": "completed",
                    "conclusion": "success",
                },
            ]
        }
        decision = admission.decide({
            "capacity": 1,
            "me": 200,
            "my_priority": 1,
            "pool": [_LINUX_LANE],
            "runs": [_run(40, handoff_jobs)],
        })
        self.assertEqual(
            decision,
            {"occupancy": 1, "admit": False, "blockers": ["40 (absent)"]},
        )


if __name__ == "__main__":
    unittest.main()
