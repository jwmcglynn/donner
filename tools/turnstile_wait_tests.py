"""Pins the turnstile wait loop's API cost and its behavior at the rate limit.

admission.py decides who may take a slot (tools/turnstile_admission_tests.py). These tests drive
turnstile.py, which decides how often to ask and what each ask costs, through a fake Actions API.
Every workflow in the repository shares one hourly API budget with this loop, so the number of
requests per poll and the spacing between polls are part of its contract.
"""

from datetime import datetime, timedelta, timezone
import importlib.util
import json
import os
from pathlib import Path
import re
import tempfile
import time
import unittest

from python.runfiles import runfiles

_LANE = "linux-self-hosted"
_ME = 500
_MAIN, _BASE_CHANGE = 11, 22


def _load_turnstile():
    path = runfiles.Create().Rlocation("donner/.github/actions/re-turnstile/turnstile.py")
    assert path is not None
    spec = importlib.util.spec_from_file_location("turnstile_wait", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


turnstile = _load_turnstile()
rate = turnstile.rate


def _at(attempt, seconds=0):
    """An Actions API time `seconds` into workflow attempt `attempt`; attempts are an hour apart."""
    moment = datetime(2026, 1, 1, attempt, tzinfo=timezone.utc) + timedelta(seconds=seconds)
    return moment.strftime("%Y-%m-%dT%H:%M:%SZ")


class FakeClock:
    def __init__(self):
        self.now = 1_000_000.0
        self.slept = []

    def __call__(self):
        return self.now

    def sleep(self, seconds):
        self.slept.append(seconds)
        self.now += seconds


class FakeActions:
    """The Actions API of one repository. `runs` maps run id -> (attempt, pool job status)."""

    def __init__(self, clock, runs, limit=1000, remaining=900):
        self.clock = clock
        self.runs = dict(runs)
        self.window = rate.RateLimit()
        self.requests = 0
        self.not_modified = 0
        self.urls = []
        self.limit, self.remaining = limit, remaining
        self.refuse_until = None  # Clock time before which every request is refused.
        self.on_request = None
        self.own_jobs = None
        self.own_job_pages = {}
        self.own_run = {}  # Overrides for this run's own record.

    def _own_run_response(self, path):
        if path == f"actions/runs/{_ME}":
            attempt = self.runs.get(_ME, (1, None))[0]
            return {"workflow_id": _MAIN, "run_attempt": attempt,
                    "run_started_at": _at(attempt), **self.own_run}
        listing = f"actions/runs/{_ME}/jobs?filter=all&per_page=100"
        if path == listing or path.startswith(listing + "&page="):
            page = int(path.split("&page=")[1]) if "&page=" in path else 1
            response = self.own_job_pages.get(page, self.own_jobs)
            if isinstance(response, Exception):
                raise response
            return response
        if path == f"actions/runs/{_ME}/jobs?per_page=100":
            _, status = self.runs[_ME]
            return {"jobs": [{"name": "gatekeeper", "status": "completed"}] +
                    ([{"name": _LANE, "status": status}] if status else [])}
        raise AssertionError("unexpected own-run request " + path)

    def get_json(self, url):
        self.requests += 1
        self.urls.append(url)
        if self.on_request:
            self.on_request(self)
        reset = int(self.clock.now) + 600
        if self.refuse_until is not None and self.clock.now < self.refuse_until:
            raise rate.RateLimited(rate.RateLimit(limit=self.limit, remaining=0,
                                                  reset=int(self.refuse_until)))
        self.remaining -= 1
        self.window = rate.RateLimit(limit=self.limit, remaining=self.remaining, reset=reset)
        path = url.split("/repos/owner/repo/", 1)[1]
        if path.startswith(f"actions/runs/{_ME}"):
            return self._own_run_response(path)
        if path.startswith("actions/workflows?"):
            return {"workflows": [{"id": _MAIN, "path": ".github/workflows/main.yml"},
                                  {"id": _BASE_CHANGE, "path": ".github/workflows/pr_base_change.yml"},
                                  {"id": 33, "path": ".github/workflows/lint.yml"}]}
        listed = re.fullmatch(r"actions/workflows/(\d+)/runs\?status=(\w+)&per_page=100&page=1",
                              path)
        if listed:
            if int(listed.group(1)) != _MAIN or listed.group(2) != "in_progress":
                return {"workflow_runs": []}
            return {"workflow_runs": [{"id": run_id, "run_attempt": attempt}
                                      for run_id, (attempt, _) in sorted(self.runs.items())]}
        jobs = re.fullmatch(r"actions/runs/(\d+)/jobs\?per_page=100", path)
        if jobs:
            _, status = self.runs[int(jobs.group(1))]
            return {"jobs": [{"name": "gatekeeper", "status": "completed"}] +
                            ([{"name": _LANE, "status": status}] if status else [])}
        raise AssertionError("unexpected request " + url)

    def jobs_requests(self):
        return [url for url in self.urls if "/jobs?" in url]


def _environ(**extra):
    environ = {"GITHUB_REPOSITORY": "owner/repo", "GITHUB_RUN_ID": str(_ME),
               "GITHUB_API_URL": "https://api.github.com", "TURNSTILE_LANE": _LANE,
               "TURNSTILE_POOL": _LANE, "TURNSTILE_POOL_WORKFLOWS": "main.yml pr_base_change.yml",
               "TURNSTILE_CAPACITY": "4", "TURNSTILE_POLL_SECONDS": "60",
               "TURNSTILE_MAX_POLL_SECONDS": "300", "TURNSTILE_TIMEOUT_MINUTES": "150"}
    environ.update(extra)
    return environ


class WaitLoopTests(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock()
        self.logged = []

    def _turnstile(self, api, **environ):
        return turnstile.Turnstile(_environ(**environ), api, sleep=self.clock.sleep,
                                   clock=self.clock, jitter=lambda: 0, log=self.logged.append)

    def _poll_intervals(self):
        return [line for line in self.logged if "re-checking" in line or "confirming" in line]

    def test_free_pool_admits_after_two_confirming_polls(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        self.assertEqual(self._turnstile(api).run(), 0)
        # A clear poll is confirmed after the confirmation interval, not the 60s base interval.
        self.assertEqual(self.clock.slept, [10])
        self.assertIn("0/4 pool slots held; confirming in 10s", self.logged[-3])
        self.assertIn("0/4 pool slots held, proceeding", self.logged[-2])
        self.assertRegex(self.logged[-1], r"API requests .*remaining=")

    def test_poll_spacing_grows_with_the_releases_still_needed(self):
        # Four executing runs and three older waiters: four releases come before ours.
        runs = {100 + i: (1, "in_progress") for i in range(4)}
        runs.update({200 + i: (1, "queued") for i in range(3)})
        runs[_ME] = (1, "queued")
        api = FakeActions(self.clock, runs)
        polls = []

        def release(fake):
            # Each poll after the first releases the oldest run still holding a slot.
            if f"/{_MAIN}/runs?status=in_progress" in fake.urls[-1]:
                polls.append(1)
                if len(polls) > 1:
                    oldest = min(run for run, (_, status) in fake.runs.items()
                                 if status != "completed" and run != _ME)
                    fake.runs[oldest] = (1, "completed")

        api.on_request = release
        self.assertEqual(self._turnstile(api).run(), 0)
        # 7 hold slots ahead of us -> 4 releases needed -> 240s, then 180, 120, 60, then the
        # 10s confirmation.
        self.assertEqual(self.clock.slept, [240, 180, 120, 60, 10])

    def _scripted(self, holders_per_poll):
        """Capacity 1; on poll N, one other run executes when holders_per_poll[N - 1] is set."""
        api = FakeActions(self.clock, {100: (1, "completed"), _ME: (1, "queued")})
        polls = []

        def script(fake):
            if f"/{_MAIN}/runs?status=in_progress" in fake.urls[-1]:
                polls.append(1)
                index = min(len(polls), len(holders_per_poll)) - 1
                fake.runs[100] = (1, "in_progress" if holders_per_poll[index] else "completed")
                # The finished-run cache would otherwise hide the holder coming back.
                self.waiter.finished.clear()
        api.on_request = script
        self.waiter = self._turnstile(api, TURNSTILE_CAPACITY="1")
        return self.waiter

    def test_first_look_blocked_waits_the_existing_blocked_interval(self):
        # Guard (unchanged behavior): blocked, blocked, clear, clear. Both blocked waits keep
        # the base interval; only the confirmation after them is short.
        self.assertEqual(self._scripted([True, True, False]).run(), 0)
        self.assertEqual(self.clock.slept[:2], [60, 60])
        self.assertEqual(len(self.clock.slept), 3)

    def test_clear_after_a_queue_wait_confirms_after_the_short_interval(self):
        # Blocked once (base interval), then clear: confirmed after 10s.
        self.assertEqual(self._scripted([True, False]).run(), 0)
        self.assertEqual(self.clock.slept, [60, 10])
        self.assertIn("confirming in 10s", self.logged[2])

    def test_a_failed_confirmation_returns_to_the_blocked_interval(self):
        # Clear, blocked on the confirming look, clear, clear: every confirmation waits 10s,
        # the blocked poll waits the base interval, and the blocked look resets the count.
        self.assertEqual(self._scripted([False, True, False]).run(), 0)
        self.assertEqual(self.clock.slept, [10, 60, 10])
        confirming = [line for line in self.logged if "confirming" in line]
        self.assertEqual(["confirming in 10s", "confirming in 10s"],
                         [line[line.index("confirming"):] for line in confirming])

    def test_confirm_interval_falls_back_to_the_default(self):
        cases = {None: 10, "": 10, "abc": 10, "0": 10, "-3": 10, "nan": 10, "inf": 10,
                 "5": 5, "7.5": 7.5, "120": 60}
        for value, expected in cases.items():
            with self.subTest(value=value):
                self.assertEqual(turnstile.confirm_seconds(value, 60), expected)

    def test_confirm_input_sets_the_confirming_wait(self):
        for value, expected in ((None, [10]), ("abc", [10]), ("5", [5]), ("600", [60])):
            with self.subTest(value=value):
                self.clock.slept.clear()
                extra = {} if value is None else {"TURNSTILE_CONFIRM_SECONDS": value}
                api = FakeActions(self.clock, {_ME: (1, "queued")})
                self.assertEqual(self._turnstile(api, **extra).run(), 0)
                self.assertEqual(self.clock.slept, expected)

    def test_jitter_is_scaled_to_the_short_confirmation(self):
        # The 0-4s jitter is sized for the 60s base interval; at the 10s confirmation it is
        # scaled by 10/60 so it cannot rival the wait. Base-interval waits keep all of it.
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        turnstile.Turnstile(_environ(), api, sleep=self.clock.sleep, clock=self.clock,
                            jitter=lambda: 4, log=self.logged.append).run()
        self.assertAlmostEqual(self.clock.slept[0], 10 + 4 * 10 / 60)
        self.clock.slept.clear()
        api = FakeActions(self.clock, {100: (1, "in_progress"), _ME: (1, "queued")})
        turnstile.Turnstile(_environ(TURNSTILE_CAPACITY="1", TURNSTILE_TIMEOUT_MINUTES="3"),
                            api, sleep=self.clock.sleep, clock=self.clock,
                            jitter=lambda: 4, log=self.logged.append).run()
        self.assertEqual(self.clock.slept[:2], [64, 64])


    def test_zero_base_interval_retains_jitter_and_admits(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        waiter = turnstile.Turnstile(_environ(TURNSTILE_POLL_SECONDS="0"), api,
                                    sleep=self.clock.sleep, clock=self.clock, jitter=lambda: 4,
                                    log=self.logged.append)
        self.assertEqual(waiter.run(), 0)
        self.assertEqual(self.clock.slept, [4])

    def test_spacing_is_capped_at_the_maximum_interval(self):
        self.assertEqual(turnstile.poll_interval(60, 300, 1), 60)
        self.assertEqual(turnstile.poll_interval(60, 300, 0), 60)
        self.assertEqual(turnstile.poll_interval(60, 300, 30), 300)

    def test_finished_runs_are_not_fetched_again_until_rerun(self):
        # Thirty runs whose pool job finished long ago (they wait on other runners) and one
        # executing holder that never finishes: only the holder's job list is refetched.
        runs = {100 + i: (1, "completed") for i in range(30)}
        runs[400] = (1, "in_progress")
        runs[_ME] = (1, "queued")
        api = FakeActions(self.clock, runs)
        waiter = self._turnstile(api, TURNSTILE_CAPACITY="1", TURNSTILE_TIMEOUT_MINUTES="10")
        self.assertEqual(waiter.run(), 0)  # Fails open at the deadline.
        fetched = api.jobs_requests()
        polls = len([url for url in api.urls if "status=queued" in url and f"/{_MAIN}/" in url])
        self.assertEqual(len(fetched), 30 + polls)
        # A rerun is a new attempt, which may hold a slot again.
        api.runs[105] = (2, "queued")
        self.clock.now = 0
        waiter.deadline = self.clock.now + 61
        api.urls.clear()
        waiter.run()
        self.assertIn("https://api.github.com/repos/owner/repo/actions/runs/105/jobs?per_page=100",
                      api.jobs_requests())

    def test_each_poll_costs_lists_plus_unfinished_runs_only(self):
        runs = {100 + i: (1, "completed") for i in range(30)}
        runs.update({300: (1, "in_progress"), 301: (1, "in_progress"),
                     302: (1, "in_progress"), 303: (1, "in_progress")})
        runs[_ME] = (1, "queued")
        api = FakeActions(self.clock, runs)
        waiter = self._turnstile(api, TURNSTILE_TIMEOUT_MINUTES="30")
        waiter.run()
        polls = len([line for line in self.logged if "pool slots held by" in line])
        resolve = 2
        first_poll_extra = 30  # Finished runs are read once.
        lists = 2 * len(turnstile.STATUSES)
        self.assertEqual(api.requests, resolve + first_poll_extra + (polls + 1) * (lists + 4))

    def test_rate_limit_keeps_the_gate_closed_and_waits_for_the_reset(self):
        runs = {_ME: (1, "queued")}
        api = FakeActions(self.clock, runs)
        api.refuse_until = self.clock.now + 1200
        self.assertEqual(self._turnstile(api).run(), 0)
        # One refused request, one wait to the reset, then the ordinary confirmation.
        self.assertEqual(self.clock.slept, [1200 + rate.RESET_MARGIN_SECONDS, 10])
        self.assertTrue(any("API rate limit reached (remaining=0 limit=1000" in line
                            for line in self.logged))
        self.assertTrue(self.logged[-2].endswith("proceeding"))
        self.assertNotIn("fail-open", "".join(self.logged))

    def test_a_rate_limit_wait_restarts_the_two_poll_confirmation(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        lists = []

        def refuse_second_poll(fake):
            if f"/{_MAIN}/runs?status=queued" in fake.urls[-1]:
                lists.append(1)
                if len(lists) == 2:
                    fake.refuse_until = self.clock.now + 600
        api.on_request = refuse_second_poll
        self.assertEqual(self._turnstile(api).run(), 0)
        # Clear, refused (wait for the reset), clear, clear: the refusal does not count as
        # the confirming poll.
        confirming = [line for line in self.logged if "confirming" in line]
        self.assertEqual(len(confirming), 2)

    def test_a_reset_in_the_past_still_waits_a_poll_interval(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        api.refuse_until = self.clock.now + 1
        api.window = rate.RateLimit()
        waiter = self._turnstile(api)
        waiter._wait_for_reset(rate.RateLimit(remaining=0, reset=int(self.clock.now) - 100), "x")
        self.assertEqual(self.clock.slept, [60])

    def test_budget_reserve_is_left_for_other_steps(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")}, limit=1000, remaining=103)
        self.assertEqual(self._turnstile(api).run(), 0)
        # The first poll spends the budget below the reserve of 100. The short confirmation
        # does not let the confirming poll spend the reserve: it waits for the reset first.
        self.assertTrue(any("API budget is at its reserve" in line for line in self.logged))
        self.assertEqual(self.clock.slept[0], 10)
        # The reset is 600s after the first poll's requests; nothing is asked before it.
        self.assertGreaterEqual(sum(self.clock.slept[:2]), 600)

    def test_reserve_is_a_tenth_of_the_limit_and_at_least_fifty(self):
        self.assertEqual(turnstile.reserve(rate.RateLimit(limit=15000)), 1500)
        self.assertEqual(turnstile.reserve(rate.RateLimit(limit=100)), 50)
        self.assertEqual(turnstile.reserve(rate.RateLimit()), 50)

    def test_api_failures_back_off_and_retain_the_gate(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        failures = []

        def fail_lists(fake):
            if "status=" in fake.urls[-1] and len(failures) < 3:
                failures.append(1)
                raise rate.ApiError(fake.urls[-1], 502, "bad gateway")

        api.on_request = fail_lists
        self.assertEqual(self._turnstile(api).run(), 0)
        # The backoff is unchanged; the confirmation after it is the short interval.
        self.assertEqual(self.clock.slept, [120, 240, 300, 10])
        self.assertTrue(any("retaining gate behind" in line for line in self.logged))

    def test_fail_open_at_the_safety_deadline_is_kept(self):
        api = FakeActions(self.clock, {100: (1, "in_progress"), _ME: (1, "queued")})
        self.assertEqual(self._turnstile(api, TURNSTILE_CAPACITY="1",
                                         TURNSTILE_TIMEOUT_MINUTES="5").run(), 0)
        self.assertIn("proceeding (fail-open)", self.logged[-2])
        self.assertLessEqual(self.clock.now, 1_000_000 + 300)

    def test_unresolvable_workflows_fail_open_at_the_deadline(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        api.refuse_until = self.clock.now + 10_000
        self.assertEqual(self._turnstile(api, TURNSTILE_TIMEOUT_MINUTES="5").run(), 0)
        self.assertIn("Actions API metadata is unavailable; proceeding (fail-open)",
                      "".join(self.logged))
        self.assertLessEqual(self.clock.now, 1_000_000 + 300)


class FailClosedTests(unittest.TestCase):
    """timeout-result "skip": an advisory lane does not run after the safety timeout."""

    def setUp(self):
        self.clock = FakeClock()
        self.logged = []

    def _turnstile(self, api, **environ):
        return turnstile.Turnstile(_environ(**environ), api, sleep=self.clock.sleep,
                                   clock=self.clock, jitter=lambda: 0, log=self.logged.append)

    def _run_with_output(self, api, **environ):
        with tempfile.TemporaryDirectory() as directory:
            output = directory + "/output"
            status = self._turnstile(api, GITHUB_OUTPUT=output, **environ).run()
            try:
                written = open(output, encoding="utf-8").read()
            except FileNotFoundError:
                written = None
        return status, written

    def test_timeout_reports_not_admitted(self):
        api = FakeActions(self.clock, {100: (1, "in_progress"), _ME: (1, "queued")})
        status, written = self._run_with_output(
            api, TURNSTILE_CAPACITY="1", TURNSTILE_TIMEOUT_MINUTES="5",
            TURNSTILE_TIMEOUT_RESULT="skip")
        self.assertEqual((0, "admitted=false\n"), (status, written))
        self.assertIn("not admitted (fail-closed)", "".join(self.logged))
        self.assertNotIn("fail-open", "".join(self.logged))

    def test_unresolvable_workflows_report_not_admitted(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        api.refuse_until = self.clock.now + 10_000
        status, written = self._run_with_output(api, TURNSTILE_TIMEOUT_MINUTES="5",
                                                TURNSTILE_TIMEOUT_RESULT="skip")
        self.assertEqual((0, "admitted=false\n"), (status, written))

    def test_admission_reports_admitted(self):
        api = FakeActions(self.clock, {_ME: (1, "queued")})
        status, written = self._run_with_output(api, TURNSTILE_TIMEOUT_RESULT="skip")
        self.assertEqual((0, "admitted=true\n"), (status, written))

    def test_default_writes_no_output_and_still_fails_open(self):
        api = FakeActions(self.clock, {100: (1, "in_progress"), _ME: (1, "queued")})
        status, written = self._run_with_output(api, TURNSTILE_CAPACITY="1",
                                                TURNSTILE_TIMEOUT_MINUTES="5")
        self.assertEqual((0, None), (status, written))
        self.assertIn("proceeding (fail-open)", self.logged[-2])


def _stamp(seconds):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(seconds))


class ShadowUpstreamWaitTests(unittest.TestCase):
    """The shadow pool supplies its upstream jobs, so runs that never create one stop holding."""

    _SHADOW = "macos-remote-shadow"

    def setUp(self):
        self.clock = FakeClock()
        self.logged = []

    def _api(self, ago=600):
        api = FakeActions(self.clock, {100: (1, None), 200: (1, None), _ME: (1, None)})
        finished = _stamp(self.clock.now - ago)
        payloads = {
            # A push to main: its Linux lane is skipped.
            100: [{"name": _LANE, "status": "completed", "conclusion": "skipped",
                   "completed_at": finished}],
            # A pull request whose workflow has no shadow job, its Linux lane passed.
            200: [{"name": _LANE, "status": "completed", "conclusion": "success",
                   "completed_at": finished}],
            _ME: [{"name": self._SHADOW + "-turnstile", "status": "in_progress"}]}
        original = api.get_json

        def get_json(url):
            jobs = re.search(r"actions/runs/(\d+)/jobs\?per_page=100$", url)
            if jobs:
                original(url)
                return {"jobs": payloads[int(jobs.group(1))]}
            return original(url)
        api.get_json = get_json
        return api

    def _run(self, ago=600, **environ):
        with tempfile.TemporaryDirectory() as directory:
            output = directory + "/output"
            values = dict(TURNSTILE_LANE=self._SHADOW, TURNSTILE_POOL=self._SHADOW,
                          TURNSTILE_CAPACITY="1", TURNSTILE_TIMEOUT_MINUTES="30",
                          TURNSTILE_TIMEOUT_RESULT="skip", GITHUB_OUTPUT=output)
            values.update(environ)
            status = turnstile.Turnstile(_environ(**values), self._api(ago), sleep=self.clock.sleep,
                                         clock=self.clock, jitter=lambda: 0,
                                         log=self.logged.append).run()
            return status, open(output, encoding="utf-8").read()

    def test_runs_that_never_create_the_shadow_job_do_not_hold_its_slot(self):
        status, written = self._run(
            TURNSTILE_POOL_UPSTREAM=_LANE + " " + self._SHADOW + "-turnstile",
            TURNSTILE_UPSTREAM_GRACE_MINUTES="5")
        self.assertEqual((0, "admitted=true\n"), (status, written))
        self.assertLess(sum(self.clock.slept), 5 * 60)

    def test_a_run_whose_linux_lane_just_ended_holds_it_for_the_grace(self):
        status, written = self._run(
            ago=60, TURNSTILE_POOL_UPSTREAM=_LANE + " " + self._SHADOW + "-turnstile",
            TURNSTILE_UPSTREAM_GRACE_MINUTES="5")
        self.assertEqual((0, "admitted=true\n"), (status, written))
        self.assertGreaterEqual(sum(self.clock.slept), 4 * 60)
        self.assertIn("200 (absent)", "".join(self.logged))

    def _shadow_turnstile(self, api, **environ):
        values = dict(TURNSTILE_LANE=self._SHADOW, TURNSTILE_POOL=self._SHADOW,
                      TURNSTILE_CAPACITY="1", TURNSTILE_TIMEOUT_MINUTES="10",
                      TURNSTILE_TIMEOUT_RESULT="skip",
                      TURNSTILE_POOL_UPSTREAM=_LANE + " " + self._SHADOW + "-turnstile",
                      TURNSTILE_UPSTREAM_GRACE_MINUTES="5")
        values.update(environ)
        with tempfile.TemporaryDirectory() as directory:
            output = directory + "/output"
            status = turnstile.Turnstile(_environ(GITHUB_OUTPUT=output, **values), api,
                                         sleep=self.clock.sleep, clock=self.clock,
                                         jitter=lambda: 0, log=self.logged.append).run()
            return status, open(output, encoding="utf-8").read()

    def _jobs_api(self, payload_for):
        """A fake API whose jobs payload for a run comes from payload_for(run, poll)."""
        api = FakeActions(self.clock, {200: (1, None), _ME: (1, None)})
        original, polls = api.get_json, {}

        def get_json(url):
            jobs = re.search(r"actions/runs/(\d+)/jobs\?per_page=100$", url)
            if jobs:
                original(url)
                run = int(jobs.group(1))
                polls[run] = polls.get(run, 0) + 1
                if run == _ME:
                    return {"jobs": [{"name": self._SHADOW + "-turnstile",
                                      "status": "in_progress"}]}
                return {"jobs": payload_for(run, polls[run])}
            return original(url)
        api.get_json = get_json
        return api, polls

    def test_a_run_released_by_the_grace_is_read_again_and_can_take_the_slot_back(self):
        linux = {"name": _LANE, "status": "completed", "conclusion": "success",
                 "completed_at": _stamp(self.clock.now - 600)}

        def payload(run, poll):
            # Clear by the grace on the first poll; its shadow job is running from the second.
            return [linux] + ([] if poll == 1 else
                              [{"name": self._SHADOW, "status": "in_progress"}])
        api, polls = self._jobs_api(payload)
        self.assertEqual((0, "admitted=false\n"), self._shadow_turnstile(api))
        self.assertGreater(polls[200], 2)
        self.assertIn("200 (active)", "".join(self.logged))

    def test_the_grace_is_measured_on_githubs_clock(self):
        # The runner's clock is ten minutes fast: by GitHub's clock the Linux lane ended two
        # minutes ago, well inside the grace.
        github_now = self.clock.now - 600
        linux = {"name": _LANE, "status": "completed", "conclusion": "success",
                 "completed_at": _stamp(github_now - 120)}
        api, _ = self._jobs_api(lambda run, poll: [linux])
        api.server_time = github_now
        self.assertEqual((0, "admitted=false\n"),
                         self._shadow_turnstile(api, TURNSTILE_TIMEOUT_MINUTES="2"))
        self.assertIn("200 (absent)", "".join(self.logged))
        # By the runner's own clock the same run would have been released at once.
        self.logged.clear()
        api, _ = self._jobs_api(lambda run, poll: [linux])
        self.assertEqual((0, "admitted=true\n"),
                         self._shadow_turnstile(api, TURNSTILE_TIMEOUT_MINUTES="2"))

    def test_without_upstream_they_hold_it_until_the_safety_timeout(self):
        self.assertEqual((0, "admitted=false\n"), self._run())
        self.assertIn("100 (absent), 200 (absent)", "".join(self.logged))


_TURNSTILE_JOB = _LANE + "-turnstile"


def _turnstile_job(status, cls, step_status):
    """A turnstile job as the jobs API lists it, its wait step naming the run's class."""
    marker = turnstile.admission.CLASS_MARKER
    return {"name": _TURNSTILE_JOB, "status": status, "steps": [
        {"name": "Set up job", "status": "completed"},
        {"name": f"Wait for Linux self-hosted lane ({marker} {cls})", "status": step_status}]}


class ClassWaitTests(unittest.TestCase):
    """The loop hands the class inputs to admission and paces polls by the releases it needs."""

    def setUp(self):
        self.clock = FakeClock()
        self.logged = []

    def _api(self, payloads):
        """A fake API listing `payloads` (run id -> jobs) as the in-progress runs."""
        api = FakeActions(self.clock, {run: (1, None) for run in payloads})
        original = api.get_json

        def get_json(url):
            jobs = re.search(r"actions/runs/(\d+)/jobs\?per_page=100$", url)
            if jobs:
                original(url)
                return {"jobs": payloads[int(jobs.group(1))]}
            return original(url)
        api.get_json = get_json
        return api

    def _turnstile(self, api, **environ):
        return turnstile.Turnstile(_environ(**environ), api, sleep=self.clock.sleep,
                                   clock=self.clock, jitter=lambda: 0, log=self.logged.append)

    @staticmethod
    def _holding(cls):
        return [_turnstile_job("completed", cls, "completed"), {"name": _LANE,
                                                                 "status": "in_progress"}]

    def test_a_light_run_is_admitted_while_two_heavy_runs_hold(self):
        payloads = {100: self._holding("heavy"), 101: self._holding("heavy"),
                    _ME: [_turnstile_job("in_progress", "light", "in_progress")]}
        waiter = self._turnstile(self._api(payloads), TURNSTILE_HEAVY_CAPACITY="2",
                                 TURNSTILE_CLASS="light")
        self.assertEqual(waiter.run(), 0)
        self.assertEqual(self.clock.slept, [10])
        self.assertIn("capacity=4 heavy-capacity=2 class=light run 500", self.logged[0])
        self.assertIn("2/4 pool slots held, proceeding", self.logged[-2])

    def test_a_heavy_run_waits_for_heavy_releases(self):
        # Three heavy runs hold three of four slots under a heavy cap of one: three heavy
        # releases, not one slot release, come before ours.
        payloads = {100 + i: self._holding("heavy") for i in range(3)}
        payloads[_ME] = [_turnstile_job("in_progress", "heavy", "in_progress")]
        waiter = self._turnstile(self._api(payloads), TURNSTILE_HEAVY_CAPACITY="1",
                                 TURNSTILE_CLASS="heavy", TURNSTILE_TIMEOUT_MINUTES="4")
        self.assertEqual(waiter.run(), 0)
        self.assertEqual(self.clock.slept[0], 180)
        self.assertIn("3 must release first", self.logged[1])
        self.assertIn("100 (active, heavy), 101 (active, heavy), 102 (active, heavy)",
                      self.logged[1])
        self.assertIn("safety timeout reached", "".join(self.logged))

    def test_the_request_carries_the_class_only_with_a_heavy_cap(self):
        api = self._api({})
        for environ in ({}, {"TURNSTILE_HEAVY_CAPACITY": ""},
                        {"TURNSTILE_HEAVY_CAPACITY": " ", "TURNSTILE_CLASS": "light"}):
            with self.subTest(environ=environ):
                request = self._turnstile(api, **environ).request({})
                for key in ("heavy_capacity", "class", "turnstile_job"):
                    self.assertNotIn(key, request)
        request = self._turnstile(api, TURNSTILE_HEAVY_CAPACITY="2").request({})
        self.assertEqual((2, "heavy", _TURNSTILE_JOB),
                         (request["heavy_capacity"], request["class"], request["turnstile_job"]))
        request = self._turnstile(api, TURNSTILE_HEAVY_CAPACITY="2", TURNSTILE_CLASS="light",
                                  TURNSTILE_JOB="other-turnstile").request({})
        self.assertEqual(("light", "other-turnstile"), (request["class"], request["turnstile_job"]))
        for value in ("", "medium", "Light"):
            with self.subTest(value=value):
                request = self._turnstile(api, TURNSTILE_HEAVY_CAPACITY="2",
                                          TURNSTILE_CLASS=value).request({})
                self.assertEqual("heavy", request["class"])

    def test_without_a_heavy_cap_the_class_does_not_change_admission(self):
        # The same world as the light admission above, decided by capacity alone.
        payloads = {100: self._holding("heavy"), 101: self._holding("heavy"),
                    _ME: [_turnstile_job("in_progress", "light", "in_progress")]}
        waiter = self._turnstile(self._api(payloads), TURNSTILE_CAPACITY="2",
                                 TURNSTILE_CLASS="light", TURNSTILE_TIMEOUT_MINUTES="1")
        self.assertEqual(waiter.run(), 0)
        self.assertIn("2/2 pool slots held by 100 (active), 101 (active)", self.logged[1])
        self.assertIn("safety timeout reached", "".join(self.logged))


class WiringTests(unittest.TestCase):
    def test_action_runs_the_tested_loop(self):
        path = runfiles.Create().Rlocation("donner/.github/actions/re-turnstile/action.yml")
        action = open(path, encoding="utf-8").read()
        self.assertIn('run: python3 "${TURNSTILE_ACTION_PATH}/turnstile.py"', action)
        self.assertNotIn("curl", action)
        for name in ("TURNSTILE_POLL_SECONDS", "TURNSTILE_MAX_POLL_SECONDS",
                     "TURNSTILE_HEAVY_CAPACITY: ${{ inputs.heavy-capacity }}",
                     "TURNSTILE_CONFIRM_SECONDS: ${{ inputs.confirm-seconds }}"):
            self.assertIn(name, action)
        self.assertRegex(action, r'confirm-seconds:\n(?:.*\n)*?\s+default: "10"')
        self.assertRegex(action, r'(?m)^  poll-seconds:\n(?:.*\n)*?\s+default: "60"')


class _PriorityFakeActions(FakeActions):
    """Fake Actions + Pulls API for priority-queue wait loop tests."""

    def __init__(self, clock, runs, *, run_meta=None, open_pulls=None, pr_files=None):
        super().__init__(clock, runs)
        self.run_meta = dict(run_meta or {})
        self.open_pulls = list(open_pulls or [])
        self.pr_files = dict(pr_files or {})
        self.pulls_error = False

    def get_json(self, url):
        path = url.split("/repos/owner/repo/", 1)[1]
        if path.startswith("pulls?"):
            self.requests += 1
            self.urls.append(url)
            if self.on_request:
                self.on_request(self)
            if self.pulls_error:
                raise rate.ApiError(url, 502, "bad gateway")
            return list(self.open_pulls)
        files_match = re.fullmatch(r"pulls/(\d+)/files\?per_page=100", path)
        if files_match:
            self.requests += 1
            self.urls.append(url)
            if self.on_request:
                self.on_request(self)
            return list(self.pr_files.get(int(files_match.group(1)), []))
        result = super().get_json(url)
        if path == f"actions/runs/{_ME}" and _ME in self.run_meta:
            result = {**result, **self.run_meta[_ME]}
        elif path.startswith(f"actions/workflows/{_MAIN}/runs?status=in_progress"):
            result = {
                "workflow_runs": [
                    {**entry, **self.run_meta.get(entry["id"], {})}
                    for entry in result["workflow_runs"]
                ]
            }
        return result


class PriorityWaitTests(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock()
        self.logged = []

    def _turnstile(self, api, **environ):
        return turnstile.Turnstile(
            _environ(**environ),
            api,
            sleep=self.clock.sleep,
            clock=self.clock,
            jitter=lambda: 0,
            log=self.logged.append,
        )

    def test_priority_label_promotes_and_dynamically_reduces_deficit_on_later_poll(self):
        # 1 active run + 3 older waiting runs (capacity 2). Initially unlabeled -> 4 blockers
        # -> deficit 3 -> 180s poll. On poll 2 we gain the `ci:priority` label -> skip the 3
        # waiting runs, leaving only 1 active run -> clear -> confirm in 10s -> admit.
        runs = {
            100: (1, "in_progress"),
            200: (1, None),
            201: (1, None),
            202: (1, None),
            _ME: (1, None),
        }
        run_meta = {
            _ME: {
                "pull_requests": [{"number": 77}],
                "head_sha": "sha-me",
                "head_branch": "feat/fast",
                "head_repository": {"full_name": "owner/repo"},
            },
        }
        open_pulls = [
            {
                "number": 77,
                "labels": [],
                "head": {"sha": "sha-me", "ref": "feat/fast", "repo": {"full_name": "owner/repo"}},
            }
        ]
        api = _PriorityFakeActions(self.clock, runs, run_meta=run_meta, open_pulls=open_pulls)
        polls = []

        def add_label_on_second_poll(fake):
            if "pulls?state=open" in fake.urls[-1]:
                polls.append(1)
                if len(polls) >= 2:
                    fake.open_pulls[0]["labels"] = [{"name": "ci:priority"}]

        api.on_request = add_label_on_second_poll
        self.assertEqual(
            self._turnstile(api, TURNSTILE_CAPACITY="2", TURNSTILE_PRIORITY_LABEL="ci:priority").run(),
            0,
        )
        self.assertEqual(self.clock.slept, [180, 10])

    def test_auto_priority_prefixes_promotes_pure_ci_pr_caches_files_and_skips_mixed_pr(self):
        # Pure CI PR (77) is auto-promoted ahead of older waiting mixed PR (66), and
        # /pulls/{n}/files is fetched only once per (pr_number, head_sha) across polls.
        runs = {
            100: (1, "in_progress"),
            200: (1, None),
            _ME: (1, None),
        }
        run_meta = {
            200: {"pull_requests": [{"number": 66}], "head_sha": "sha-66"},
            _ME: {"pull_requests": [{"number": 77}], "head_sha": "sha-77"},
        }
        open_pulls = [
            {"number": 66, "labels": [], "head": {"sha": "sha-66", "ref": "mix"}},
            {"number": 77, "labels": [], "head": {"sha": "sha-77", "ref": "ci-only"}},
        ]
        pr_files = {
            66: [{"filename": ".github/workflows/main.yml"}, {"filename": "donner/svg/SVG.cc"}],
            77: [{"filename": ".github/workflows/main.yml"}],
        }
        api = _PriorityFakeActions(
            self.clock, runs, run_meta=run_meta, open_pulls=open_pulls, pr_files=pr_files
        )
        self.assertEqual(
            self._turnstile(
                api,
                TURNSTILE_CAPACITY="2",
                TURNSTILE_AUTO_PRIORITY_PREFIXES=".github/ tools/ci/",
            ).run(),
            0,
        )
        # Clear immediately (only 100 active; mixed PR 200 yields) -> 10s confirm -> admit.
        self.assertEqual(self.clock.slept, [10])
        files_urls = [u for u in api.urls if "/files?" in u]
        self.assertEqual(files_urls.count("https://api.github.com/repos/owner/repo/pulls/77/files?per_page=100"), 1)
        self.assertEqual(files_urls.count("https://api.github.com/repos/owner/repo/pulls/66/files?per_page=100"), 1)

    def test_pulls_api_error_degrades_gracefully_to_normal_fifo(self):
        runs = {100: (1, "in_progress"), _ME: (1, None)}
        api = _PriorityFakeActions(self.clock, runs)
        api.pulls_error = True
        self.assertEqual(
            self._turnstile(api, TURNSTILE_CAPACITY="2", TURNSTILE_PRIORITY_LABEL="ci:priority").run(),
            0,
        )
        self.assertEqual(self.clock.slept, [10])

    def test_empty_priority_config_makes_zero_pulls_api_calls(self):
        runs = {100: (1, "in_progress"), _ME: (1, None)}
        api = _PriorityFakeActions(self.clock, runs)
        self.assertEqual(self._turnstile(api, TURNSTILE_CAPACITY="2").run(), 0)
        self.assertFalse(any("/pulls" in u for u in api.urls))


class RerunVerificationTests(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock()
        self.logged = []

    @staticmethod
    def _turnstile_job(attempt, cls="light", *, ran=None):
        """The turnstile job listed under `attempt`.

        `ran` is the attempt whose wait it records. A targeted rerun lists the wait of an earlier
        attempt again under the new one, as a new record created when the rerun began.
        """
        ran = attempt if ran is None else ran
        return {"id": 900 + attempt, "name": _LANE + "-turnstile", "status": "completed",
                "conclusion": "success", "run_attempt": attempt,
                "created_at": _at(attempt, 205 if ran == attempt else 11),
                "started_at": _at(ran, 207), "completed_at": _at(ran, 235),
                "steps": [{"name": "Wait for Linux self-hosted lane (RE admission class: %s)" % cls,
                           "status": "completed", "conclusion": "success"}]}

    @staticmethod
    def _pool_job(attempt):
        return {"id": 950 + attempt, "name": _LANE, "status": "in_progress",
                "run_attempt": attempt, "created_at": _at(attempt, 4),
                "started_at": _at(attempt, 6), "completed_at": None}

    def _waiter(self, api, *, attempt=2, cls="light"):
        return turnstile.Turnstile(
            _environ(GITHUB_RUN_ATTEMPT=str(attempt), TURNSTILE_HEAVY_CAPACITY="2",
                     TURNSTILE_CLASS=cls, TURNSTILE_JOB=_LANE + "-turnstile"),
            api, sleep=self.clock.sleep, clock=self.clock, jitter=lambda: 0,
            log=self.logged.append, rerun_trust=lambda: True)

    def _verify(self, api, *, attempt=2, cls="light"):
        api.own_jobs = {"total_count": 2,
                        "jobs": [self._turnstile_job(1), self._pool_job(attempt)]}
        return self._waiter(api, attempt=attempt, cls=cls).verify_rerun()

    def _verify_history(self, api, jobs, *, attempt):
        api.own_jobs = {"total_count": len(jobs), "jobs": jobs}
        return self._waiter(api, attempt=attempt).verify_rerun()

    def _full_pool(self, attempt):
        runs = {100 + index: (1, "in_progress") for index in range(4)}
        runs[_ME] = (attempt, "in_progress")
        return FakeActions(self.clock, runs)

    def test_missing_or_nonpositive_attempt_does_not_count_as_initial_admission(self):
        for value in (None, "0", "-1"):
            with self.subTest(value=value):
                env = _environ()
                if value is None:
                    env.pop("GITHUB_RUN_ATTEMPT", None)
                else:
                    env["GITHUB_RUN_ATTEMPT"] = value
                waiter = turnstile.Turnstile(env, None, log=self.logged.append)
                self.assertEqual(waiter.verify_rerun(), 1)

    def test_inherited_admission_is_blocked_at_capacity_without_waiting_on_pool(self):
        runs = {100 + index: (1, "in_progress") for index in range(4)}
        runs[_ME] = (2, "in_progress")
        api = FakeActions(self.clock, runs)
        self.assertEqual(self._verify(api), 1)
        self.assertEqual(self.clock.slept, [])

    def test_whole_workflow_rerun_accepts_same_attempt_admission(self):
        # The hosted turnstile of this attempt already admitted the run against the same pool.
        api = self._full_pool(2)
        jobs = [self._turnstile_job(1), self._turnstile_job(2), self._pool_job(2)]
        self.assertEqual(self._verify_history(api, jobs, attempt=2), 0)
        self.assertEqual(self.clock.slept, [])
        self.assertIn("has current admission", self.logged[-1])

    def test_recorded_rerun_of_failed_jobs_is_not_current_admission(self):
        # The all-attempt job listing of a real "Re-run failed jobs" attempt of this workflow,
        # reduced to the fields the verifier reads, while the rerun pool job is executing. The
        # jobs that were not run again are listed a second time under attempt 2: new ids, the
        # times of their first execution, and a creation time after the rerun began.
        def job(job_id, attempt, name, created, started, completed, conclusion="success"):
            return {"id": job_id, "run_attempt": attempt, "name": name, "status": "completed",
                    "conclusion": conclusion, "created_at": created, "started_at": started,
                    "completed_at": completed}

        wait = {"steps": [{"name": "Wait for Linux self-hosted lane (RE admission class: heavy)",
                           "status": "completed", "conclusion": "success"}]}
        day = "2026-12-14T19:"
        jobs = [
            job(151937922000, 1, "gatekeeper", day + "11:27Z", day + "11:29Z", day + "11:59Z"),
            job(151938328010, 1, "determine-targets", day + "12:00Z", day + "12:02Z",
                day + "14:50Z"),
            job(151940423702, 1, _LANE + "-turnstile", day + "14:51Z", day + "14:53Z",
                day + "15:21Z") | wait,
            job(151940427567, 1, "linux", day + "14:51Z", day + "14:51Z", day + "14:51Z",
                "skipped"),
            job(151940801762, 1, _LANE, day + "15:21Z", day + "15:23Z", day + "24:21Z",
                "failure"),
            {"id": 151948482004, "run_attempt": 2, "name": _LANE, "status": "in_progress",
             "conclusion": None, "created_at": day + "25:46Z", "started_at": day + "25:48Z",
             "completed_at": None},
            job(151948482096, 2, "gatekeeper", day + "25:46Z", day + "11:29Z", day + "11:59Z"),
            job(151948483085, 2, "determine-targets", day + "25:46Z", day + "12:02Z",
                day + "14:50Z"),
            job(151948484970, 2, "linux", day + "25:46Z", day + "25:46Z", day + "14:51Z",
                "skipped"),
            job(151948576324, 2, _LANE + "-turnstile", day + "25:53Z", day + "14:53Z",
                day + "15:21Z") | wait,
        ]
        api = self._full_pool(2)
        api.own_run = {"run_started_at": day + "25:42Z"}
        self.assertEqual(self._verify_history(api, jobs, attempt=2), 1)
        self.assertEqual(self.clock.slept, [])
        self.assertIn("rerun not admitted; 4/4 pool slots held", self.logged[-1])
        self.assertFalse([line for line in self.logged if "current admission" in line])

        # Two heavy holders leave room for a light run only: the inherited class is heavy.
        api = FakeActions(self.clock, {100: (1, "in_progress"), 101: (1, "in_progress"),
                                       _ME: (2, "in_progress")})
        api.own_run = {"run_started_at": day + "25:42Z"}
        self.assertEqual(self._verify_history(api, jobs, attempt=2), 1)
        self.assertIn("rerun not admitted; 2/4 pool slots held", self.logged[-1])

        api = FakeActions(self.clock, {100: (1, "in_progress"), _ME: (2, "in_progress")})
        api.own_run = {"run_started_at": day + "25:42Z"}
        self.assertEqual(self._verify_history(api, jobs, attempt=2), 0)
        self.assertEqual(self.clock.slept, [10])

    def test_carried_turnstile_record_rechecks_capacity_on_every_targeted_rerun(self):
        # Attempt 1 waited; attempts 2 and 3 each reran only the pool job.
        jobs = [self._turnstile_job(1), self._turnstile_job(2, ran=1),
                self._turnstile_job(3, ran=1), self._pool_job(3)]
        self.assertEqual(self._verify_history(self._full_pool(3), jobs, attempt=3), 1)
        self.assertIn("rerun not admitted", self.logged[-1])
        self.assertEqual(self.clock.slept, [])
        api = FakeActions(self.clock, {_ME: (3, "in_progress")})
        self.assertEqual(self._verify_history(api, jobs, attempt=3), 0)
        self.assertEqual(self.clock.slept, [10])

    def test_targeted_rerun_after_a_whole_workflow_rerun_rechecks_capacity(self):
        # Attempt 2 reran everything and waited again; attempt 3 reran only the pool job.
        jobs = [self._turnstile_job(1), self._turnstile_job(2), self._turnstile_job(3, ran=2),
                self._pool_job(3)]
        self.assertEqual(self._verify_history(self._full_pool(3), jobs, attempt=3), 1)
        self.assertIn("rerun not admitted", self.logged[-1])

    def test_turnstile_record_without_proof_of_this_attempt_rechecks_capacity(self):
        for problem in ("started before the attempt", "created after it started", "no start",
                        "malformed creation"):
            with self.subTest(problem=problem):
                current = self._turnstile_job(2)
                if problem == "started before the attempt":
                    current.update(created_at=_at(1, 205), started_at=_at(1, 207),
                                   completed_at=_at(1, 235))
                elif problem == "created after it started":
                    current["created_at"] = _at(2, 208)
                elif problem == "no start":
                    del current["started_at"]
                else:
                    current["created_at"] = "2026-01-01 02:03:25"
                self.logged.clear()
                jobs = [self._turnstile_job(1), current, self._pool_job(2)]
                self.assertEqual(self._verify_history(self._full_pool(2), jobs, attempt=2), 1)
                self.assertIn("rerun not admitted", self.logged[-1])

    def test_unreadable_or_stale_attempt_start_fails_closed(self):
        jobs = [self._turnstile_job(1), self._turnstile_job(2), self._pool_job(2)]
        for own_run in ({"run_started_at": None}, {"run_started_at": "yesterday"},
                        {"run_attempt": 1}, {"run_attempt": 3}, {"run_attempt": "2"}):
            with self.subTest(own_run=own_run):
                api = FakeActions(self.clock, {_ME: (2, "in_progress")})
                api.own_run = own_run
                self.logged.clear()
                self.assertEqual(self._verify_history(api, jobs, attempt=2), 1)
                self.assertIn("missing or stale run attempt start", self.logged[-1])
                self.assertEqual(self.clock.slept, [])

    def _paged_jobs(self, admitted_attempt, count=102):
        api = FakeActions(self.clock, {_ME: (3, "in_progress")})
        jobs = [{"id": i, "name": "lint", "status": "completed", "run_attempt": 1}
                for i in range(1, count - 1)]
        jobs.extend([self._turnstile_job(admitted_attempt), self._pool_job(3)])
        api.own_job_pages = {
            offset // 100 + 1: {"total_count": count, "jobs": jobs[offset:offset + 100]}
            for offset in range(0, count, 100)
        }
        return api

    def test_admission_and_current_pool_job_can_appear_on_later_pages(self):
        for count in (100, 101, 200, 302):
            with self.subTest(count=count):
                api = self._paged_jobs(3, count)
                self.assertEqual(self._verify(api, attempt=3), 0)
                self.assertEqual(len(api.jobs_requests()), (count + 99) // 100)
                self.assertEqual(self.clock.slept, [])

    def test_paged_inherited_admission_still_rechecks_capacity(self):
        api = self._paged_jobs(2)
        self.assertEqual(self._verify(api, attempt=3), 0)
        self.assertEqual(self.clock.slept, [10])

    def test_incomplete_or_overlapping_history_refuses_without_waiting(self):
        for problem in ("short", "duplicate", "changed_total", "missing_id", "unavailable"):
            with self.subTest(problem=problem):
                api = self._paged_jobs(3)
                page = api.own_job_pages[2]
                if problem == "short":
                    page["jobs"].pop()
                elif problem == "duplicate":
                    page["jobs"][0]["id"] = 1
                elif problem == "changed_total":
                    page["total_count"] += 1
                elif problem == "missing_id":
                    del page["jobs"][0]["id"]
                else:
                    api.own_job_pages[2] = rate.ApiError("jobs", 502, "unavailable")
                self.assertEqual(self._verify(api, attempt=3), 1)
                self.assertEqual(self.clock.slept, [])

    def test_targeted_rerun_requires_two_clear_snapshots(self):
        api = FakeActions(self.clock, {_ME: (2, "in_progress")})
        self.assertEqual(self._verify(api), 0)
        self.assertEqual(self.clock.slept, [10])

    def test_holder_appearing_during_confirmation_blocks_the_rerun(self):
        api = FakeActions(self.clock, {_ME: (2, "in_progress")})
        polls = []

        def add_holders(fake):
            if f"/{_MAIN}/runs?status=in_progress" in fake.urls[-1]:
                polls.append(1)
                if len(polls) > 1:
                    for index in range(4):
                        fake.runs[100 + index] = (1, "in_progress")

        api.on_request = add_holders
        self.assertEqual(self._verify(api), 1)
        self.assertEqual(self.clock.slept, [10])

    def test_unreadable_own_attempt_metadata_fails_closed(self):
        api = FakeActions(self.clock, {_ME: (2, "in_progress")})
        api.own_jobs = rate.ApiError("jobs", 502, "unavailable")
        self.assertEqual(self._waiter(api).verify_rerun(), 1)
        self.assertEqual(self.clock.slept, [])

    def test_missing_current_pool_job_metadata_fails_closed(self):
        api = FakeActions(self.clock, {_ME: (2, "in_progress")})
        api.own_jobs = {"total_count": 1, "jobs": [self._turnstile_job(1)]}
        self.assertEqual(self._waiter(api).verify_rerun(), 1)
        self.assertEqual(self.clock.slept, [])

    def test_untrusted_targeted_rerun_refuses_before_api_access(self):
        api = FakeActions(self.clock, {_ME: (2, "in_progress")})
        waiter = turnstile.Turnstile(
            _environ(GITHUB_RUN_ATTEMPT="2", TURNSTILE_HEAVY_CAPACITY="2",
                     TURNSTILE_JOB=_LANE + "-turnstile"),
            api, sleep=self.clock.sleep, clock=self.clock, jitter=lambda: 0,
            log=self.logged.append, rerun_trust=lambda: False)
        self.assertEqual(waiter.verify_rerun(), 1)
        self.assertEqual(api.requests, 0)

    def test_every_refusal_is_annotated_with_the_recourse(self):
        annotation = "::error title=Rerun admission refused::" + turnstile.RERUN_REFUSED
        self.assertIn("Rerun the whole workflow", turnstile.RERUN_REFUSED)
        with tempfile.TemporaryDirectory() as directory:
            summary = Path(directory) / "summary"

            def waiter(api, *, trusted=True, **extra):
                return turnstile.Turnstile(
                    _environ(**{"TURNSTILE_HEAVY_CAPACITY": "2",
                                "TURNSTILE_JOB": _LANE + "-turnstile",
                                "GITHUB_STEP_SUMMARY": str(summary), **extra}),
                    api, sleep=self.clock.sleep, clock=self.clock, jitter=lambda: 0,
                    log=self.logged.append, rerun_trust=lambda: trusted)

            history = {"total_count": 2, "jobs": [self._turnstile_job(1), self._pool_job(2)]}
            full = self._full_pool(2)
            full.own_jobs = history
            unlisted = FakeActions(self.clock, {_ME: (2, "in_progress")})
            unlisted.own_jobs = {"total_count": 1, "jobs": [self._turnstile_job(1)]}
            refusals = {
                "invalid attempt": waiter(None, GITHUB_RUN_ATTEMPT="0"),
                "untrusted": waiter(full, trusted=False, GITHUB_RUN_ATTEMPT="2"),
                "full pool": waiter(full, GITHUB_RUN_ATTEMPT="2"),
                "metadata": waiter(unlisted, GITHUB_RUN_ATTEMPT="2"),
            }
            for count, (name, refused) in enumerate(refusals.items(), start=1):
                with self.subTest(name=name):
                    self.logged.clear()
                    self.assertEqual(refused.verify_rerun(), 1)
                    self.assertEqual([annotation],
                                     [line for line in self.logged if line.startswith("::")])
                    self.assertTrue(self.logged[-1].startswith("turnstile: "), self.logged)
                    self.assertEqual(
                        ["Rerun admission refused. " + turnstile.RERUN_REFUSED] * count,
                        summary.read_text(encoding="utf-8").splitlines())

            # An admitted rerun, and a summary file that cannot be written, annotate nothing more.
            self.logged.clear()
            free = FakeActions(self.clock, {_ME: (2, "in_progress")})
            free.own_jobs = history
            self.assertEqual(waiter(free, GITHUB_RUN_ATTEMPT="2").verify_rerun(), 0)
            self.assertFalse([line for line in self.logged if line.startswith("::")])
            self.assertEqual(len(refusals), len(summary.read_text(encoding="utf-8").splitlines()))
            self.logged.clear()
            blocked = waiter(full, GITHUB_RUN_ATTEMPT="2", GITHUB_STEP_SUMMARY=directory)
            self.assertEqual(blocked.verify_rerun(), 1)
            self.assertEqual([annotation], [line for line in self.logged if line.startswith("::")])

    def test_classifier_interpreters_get_no_module_path_from_the_environment(self):
        with tempfile.TemporaryDirectory() as directory:
            seen = Path(directory) / "seen"
            classifier = Path(directory) / "pr-trust" / "classify.sh"
            classifier.parent.mkdir()
            classifier.write_text(
                'env | grep "^PYTHON" | sort > "$SEEN"\n'
                'printf "trusted_pr=true\\nrenovate_pr=false\\n" > "$GITHUB_OUTPUT"\n',
                encoding="utf-8")
            original = turnstile._HERE
            turnstile._HERE = Path(directory) / "re-turnstile"
            self.addCleanup(setattr, turnstile, "_HERE", original)
            environ = {"PATH": os.environ["PATH"], "SEEN": str(seen), "PYTHONPATH": directory,
                       "PYTHONSTARTUP": "/startup.py", "PYTHONHOME": directory,
                       "PYTHONUSERBASE": directory}
            self.assertTrue(turnstile.rerun_trusted(environ))
            self.assertEqual(["PYTHONNOUSERSITE=1"],
                             seen.read_text(encoding="utf-8").splitlines())

    def test_rerun_trust_uses_the_canonical_operator_pr_classifier(self):
        with tempfile.TemporaryDirectory() as directory:
            event_path = Path(directory) / "event.json"
            event = {"sender": {"login": "jwmcglynn"}, "pull_request": {
                "user": {"login": "jwmcglynn"},
                "head": {"repo": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"}},
                "base": {"repo": {"id": 161747980, "full_name": "jwmcglynn/donner-svg"}, "ref": "main"},
            }}
            event_path.write_text(json.dumps(event), encoding="utf-8")
            trusted = dict(os.environ, GITHUB_ACTOR="jwmcglynn",
                           GITHUB_TRIGGERING_ACTOR="jwmcglynn",
                           GITHUB_EVENT_NAME="pull_request",
                           GITHUB_REPOSITORY_ID="161747980",
                           GITHUB_EVENT_PATH=str(event_path))
            self.assertTrue(turnstile.rerun_trusted(trusted))
            for change in ({"GITHUB_TRIGGERING_ACTOR": "other"},
                           {"GITHUB_EVENT_NAME": "push"},
                           {"GITHUB_REPOSITORY_ID": "1"}, {"GITHUB_REPOSITORY_ID": ""}):
                with self.subTest(change=change):
                    self.assertFalse(turnstile.rerun_trusted({**trusted, **change}))


if __name__ == "__main__":
    unittest.main()
