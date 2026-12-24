"""Pins when a push counts as a retest, which the turnstile admits as a light run.

A wrong "light" puts a full build into a slot meant for short runs, so every reason that keeps a
run heavy has a case here. The Actions API is a table of fabricated answers.
"""

import contextlib
import copy
import http.client
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import sys
import unittest
from unittest import mock
import urllib.error

from python.runfiles import runfiles

_WORKFLOW = "donner/.github/workflows/main.yml"


def _load_retest():
    path = runfiles.Create().Rlocation("donner/.github/actions/re-turnstile/retest.py")
    # The script finds turnstile.py beside itself, as it does when the workflow runs it.
    sys.path.insert(0, str(Path(path).parent))
    spec = importlib.util.spec_from_file_location("turnstile_retest", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


retest = _load_retest()
admission = retest.admission

_BASE = "a1" * 20
_OTHER_BASE = "b2" * 20
_BEFORE = "c3" * 20
_HEAD = "d4" * 20
_REPO = "example/project"
_ME = 200
_PREVIOUS = 100

_API = "https://api.github.com/repos/" + _REPO
_RUNS = (_API + "/actions/workflows/main.yml/runs?head_sha=" + _BEFORE
         + "&event=pull_request&per_page=100")
_JOBS = _API + "/actions/runs/%d/jobs?per_page=100"
_PUSH = _API + "/compare/" + _BEFORE + "..." + _HEAD
_PULL = _API + "/compare/" + _BASE + "..." + _HEAD


def _run(run_id=_PREVIOUS, **changes):
    return {"id": run_id, "event": "pull_request", "path": ".github/workflows/main.yml",
            "head_sha": _BEFORE, "head_repository": {"full_name": _REPO}, **changes}


def _record(base=_BASE, conclusion="success"):
    return {"name": "Classify remote-execution demand (tested base commit: %s)" % base,
            "conclusion": conclusion}


def _file(name="donner/svg/tests/A_tests.cc", status="modified", **changes):
    return {"filename": name, "status": status, **changes}


def _answers():
    """The answers for a push that corrects one test after a run that passed."""
    return {
        _RUNS: {"total_count": 1, "workflow_runs": [_run()]},
        _JOBS % _PREVIOUS: {"total_count": 3, "jobs": [
            {"name": "gatekeeper", "conclusion": "success", "steps": []},
            {"name": "linux-self-hosted-turnstile", "conclusion": "success",
             "steps": [{"name": "Set up job", "conclusion": "success"}, _record()]},
            {"name": "linux-self-hosted", "conclusion": "success", "steps": [
                {"name": retest.BUILD_STEP, "conclusion": "success"}]}]},
        _PUSH: {"status": "ahead", "files": [_file()]},
        _PULL: {"status": "diverged", "files": [_file("donner/svg/SVGElement.cc"), _file()]},
    }


class _Client:
    """Answers from the table; an exception in it is raised, a missing URL is a 404."""

    def __init__(self, answers):
        self.answers = answers
        self.urls = []

    def get_json(self, url):
        self.urls.append(url)
        answer = self.answers.get(url, retest.rate.ApiError(url, 404, "Not Found"))
        if isinstance(answer, Exception):
            raise answer
        return answer


def _environ(**changes):
    selected = " ".join("//donner/base:t%d" % index for index in range(900))
    environ = {"PLANNER_FALLBACK": "false", "PLANNER_AFFECTED": selected,
               **{"SUITE_" + flag: "false" for flag in admission.SUITE_CLASSES},
               "SUITE_WGPU_REFERENCE": "true", "GITHUB_REPOSITORY": _REPO,
               "GITHUB_RUN_ID": str(_ME), "TESTED_BASE": _BASE, "PREVIOUS_HEAD": _BEFORE,
               "HEAD": _HEAD, **changes}
    return {name: value for name, value in environ.items() if value is not None}


def _find(records, name):
    return next(record for record in records if record["name"].startswith(name))


class RetestTests(unittest.TestCase):
    def setUp(self):
        self.answers = _answers()
        self.jobs = self.answers[_JOBS % _PREVIOUS]["jobs"]
        self.gate = _find(self.jobs, "linux-self-hosted-turnstile")
        self.pool = next(job for job in self.jobs if job["name"] == "linux-self-hosted")

    def _classify(self, **environ):
        self.client = _Client(self.answers)
        return retest.classify(_environ(**environ), self.client)

    def _assert_heavy(self, reason, **environ):
        verdict = self._classify(**environ)
        self.assertEqual(admission.HEAVY, verdict.cls, verdict.reason)
        self.assertIn(reason, verdict.reason)

    def test_a_corrected_test_after_a_finished_run_is_light(self):
        verdict = self._classify()
        self.assertEqual(admission.LIGHT, verdict.cls, verdict.reason)
        self.assertIn("run 100 finished its build on the same base commit", verdict.reason)
        self.assertEqual([_RUNS, _JOBS % _PREVIOUS, _PUSH, _PULL], self.client.urls)

    def test_the_same_commit_again_is_light(self):
        self.answers[_PUSH] = {"status": "identical", "files": []}
        self.assertEqual(admission.LIGHT, self._classify().cls)

    def test_only_a_run_that_is_heavy_for_its_size_asks_the_api(self):
        for environ in ({"PLANNER_AFFECTED": "//a:b"}, {"PLANNER_FALLBACK": "true"},
                        {"SUITE_BROWSER_DIAGNOSTIC": "true"}, {"SUITE_METAL_AFFECTED": ""},
                        {"SUITE_NEW": "true"}, {"PLANNER_AFFECTED": "//..."}):
            with self.subTest(environ=environ):
                verdict = self._classify(**environ)
                self.assertEqual([], self.client.urls)
                self.assertEqual("PLANNER_AFFECTED" in environ and "..." not in str(environ),
                                 verdict.cls == admission.LIGHT)

    # What this run knows about itself.

    def test_an_unknown_commit_is_heavy(self):
        # The first push of a pull request, a reopened one and a base change have no push before.
        for name, reason in (("TESTED_BASE", "the tested base commit is not known"),
                             ("PREVIOUS_HEAD", "the previous head commit is not known"),
                             ("HEAD", "the head commit is not known")):
            for value in (None, "", "main", "a1b2c3d", "0" * 40, _BASE.upper(), _BASE + "\n"):
                with self.subTest(name=name, value=value):
                    self._assert_heavy(reason, **{name: value})
                    self.assertEqual([], self.client.urls)

    def test_a_broken_environment_is_heavy(self):
        self._assert_heavy("environment cannot be read", GITHUB_REPOSITORY=None)
        self._assert_heavy("environment cannot be read", GITHUB_RUN_ID="this one")

    # The previous run.

    def test_without_a_previous_run_it_is_heavy(self):
        for runs in ([], [_run(_ME)], [_run(event="push")], [_run(head_sha=_HEAD)],
                     [_run(path=".github/workflows/pr_base_change.yml")], [_run("100")],
                     [_run(head_repository={"full_name": "someone/fork"})],
                     [_run(head_repository=None)]):
            with self.subTest(runs=runs):
                self.answers[_RUNS] = {"total_count": len(runs), "workflow_runs": runs}
                self._assert_heavy("the previous push has no run of this workflow")

    def test_the_newest_run_of_the_previous_push_decides(self):
        self.answers[_RUNS] = {"total_count": 2, "workflow_runs": [_run(), _run(150)]}
        self.answers[_JOBS % 150] = copy.deepcopy(self.answers[_JOBS % _PREVIOUS])
        self.assertEqual(admission.LIGHT, self._classify().cls)
        self.answers[_JOBS % 150]["jobs"][2]["conclusion"] = "cancelled"
        self._assert_heavy("did not finish its build")

    def test_another_base_commit_is_heavy(self):
        self.gate["steps"][1] = _record(_OTHER_BASE)
        self._assert_heavy("the previous run tested another base commit")

    def test_a_missing_or_unreadable_base_record_is_heavy(self):
        name = _record()["name"]
        unevaluated = "${{ needs.determine-targets.outputs.base_sha }}"
        for step in (_record(""), _record("a1b2c3d"), _record(unevaluated),
                     _record(conclusion="failure"), _record(conclusion=None),
                     {"name": name + " x", "conclusion": "success"}):
            with self.subTest(step=step):
                self.gate["steps"][1] = step
                self._assert_heavy("the base commit of the previous run cannot be read")
        self.gate["steps"] = [_record(), _record()]
        self._assert_heavy("has 2 of the step that records the base commit")
        # A run from before the workflow recorded its base commit.
        self.gate["steps"] = [{"name": "Classify remote-execution demand",
                               "conclusion": "success"}]
        self._assert_heavy("has 0 of the step that records the base commit")

    def test_a_base_record_outside_the_turnstile_job_does_not_count(self):
        self.pool["steps"].append(self.gate["steps"].pop())
        self._assert_heavy("has 0 of the step that records the base commit")

    def test_a_previous_run_that_did_not_finish_its_build_is_heavy(self):
        build = self.pool["steps"][0]
        for conclusion in ("failure", "cancelled", "skipped", "timed_out", None):
            for record in (self.pool, build):
                with self.subTest(conclusion=conclusion, record=record["name"]):
                    with mock.patch.dict(record, conclusion=conclusion):
                        self._assert_heavy("the previous run did not finish its build")

    def test_a_previous_run_without_the_expected_jobs_is_heavy(self):
        steps, self.pool["steps"] = self.pool["steps"], []
        self._assert_heavy("has 0 of the native platform build")
        self.pool["steps"] = steps
        for job, reason in ((self.gate, "of the turnstile job"), (self.pool, "of the pool job")):
            for jobs in ([other for other in self.jobs if other is not job], self.jobs + [job]):
                with self.subTest(reason=reason, jobs=len(jobs)):
                    self.answers[_JOBS % _PREVIOUS] = {"total_count": len(jobs), "jobs": jobs}
                    self._assert_heavy(reason)

    # The push.

    def test_a_large_push_is_heavy(self):
        files = [_file("donner/svg/tests/T%d_tests.cc" % index)
                 for index in range(retest.MAX_CHANGED_FILES + 1)]
        self.answers[_PUSH]["files"] = files[:-1]
        self.assertEqual(admission.LIGHT, self._classify().cls)
        self.answers[_PUSH]["files"] = files
        self._assert_heavy("3 files changed since the previous run, more than 2")

    def test_a_push_that_changes_more_than_test_sources_is_heavy(self):
        for item in (_file("donner/svg/SVGElement.cc"), _file("donner/svg/SVGElement.h"),
                     _file("donner/svg/tests/TestUtils.cc"), _file("donner/base/Latest.cc"),
                     _file("donner/svg/tests/A_tests.h"), _file("donner/svg/tests/BUILD.bazel"),
                     _file("donner/svg/tests/testdata/a.svg"), _file("MODULE.bazel"),
                     _file(".bazelrc"), _file("tools/lint_tests.py"),
                     _file("donner/svg/tests/New_tests.cc", "added"),
                     _file("donner/svg/tests/Old_tests.cc", "removed"),
                     _file("donner/svg/tests/B_tests.cc", "renamed"),
                     _file("donner/svg/tests/B_tests.cc", None)):
            with self.subTest(item=item):
                self.answers[_PUSH]["files"] = [_file(), item]
                self._assert_heavy("the push changed more than the sources of existing tests")

    def test_the_test_source_names_of_the_tree_are_known(self):
        for name in ("donner/base/tests/RcString_tests.cc", "examples/svg_video_tests.cc",
                     "donner/svg/renderer/tests/wpt_svg_reftests.cc", "a/b_test.cc"):
            with self.subTest(name=name):
                self.answers[_PUSH]["files"] = [_file(name)]
                self.assertEqual(admission.LIGHT, self._classify().cls)

    def test_a_push_that_replaces_the_previous_commit_is_heavy(self):
        # After a rebase or an amended commit the comparison starts at an older commit.
        for status in ("diverged", "behind", "", None):
            with self.subTest(status=status):
                self.answers[_PUSH]["status"] = status
                self._assert_heavy("does not continue the commit of the previous run")

    # The pull request.

    def test_a_pull_request_that_changes_the_workflow_is_heavy(self):
        for item in (_file(".github/workflows/main.yml"),
                     _file(".github/actions/re-turnstile/retest.py", "added"),
                     _file("tools/ci/determine_targets.sh"),
                     _file("moved.yml", "renamed", previous_filename=".github/workflows/x.yml")):
            with self.subTest(item=item):
                self.answers[_PULL]["files"] = [_file(), item]
                self._assert_heavy("the pull request changes the workflow or the planner")

    # The answers.

    def test_an_incomplete_or_unreadable_answer_is_heavy(self):
        full = [_file("f%d" % index) for index in range(retest.COMPARE_FILE_LIMIT)]
        for url, answer, reason in (
                (_RUNS, {"total_count": 2, "workflow_runs": [_run()]}, "is not complete"),
                (_JOBS % _PREVIOUS, {"total_count": 9, "jobs": self.jobs}, "is not complete"),
                (_PUSH, {"status": "ahead", "files": full}, "too long to be complete"),
                (_PULL, {"status": "ahead", "files": full}, "too long to be complete")):
            with self.subTest(url=url):
                with mock.patch.dict(self.answers, {url: answer}):
                    self._assert_heavy(reason)
            for broken in (None, [], "text", {}, {"workflow_runs": 1, "jobs": 1, "files": 1},
                           {"workflow_runs": [1], "jobs": [1], "files": [1]},
                           {"workflow_runs": None, "jobs": None, "files": [{}]}):
                with self.subTest(url=url, broken=broken):
                    with mock.patch.dict(self.answers, {url: broken}):
                        self._assert_heavy("cannot be read")
        for steps in (None, "text", [1]):
            with self.subTest(steps=steps):
                with mock.patch.dict(self.gate, steps=steps):
                    self._assert_heavy("the step list of the previous run cannot be read")

    def test_an_api_failure_is_heavy(self):
        window = retest.rate.RateLimit()
        for url in list(self.answers):
            for error in (retest.rate.ApiError(url, 502, "Bad Gateway"),
                          retest.rate.RateLimited(window, "refused")):
                with self.subTest(url=url, error=type(error).__name__):
                    with mock.patch.dict(self.answers, {url: error}):
                        self._assert_heavy("the Actions API did not answer")

    def test_an_unexpected_error_is_heavy(self):
        for url in list(self.answers):
            for error in (http.client.IncompleteRead(b""), RuntimeError("x"), TypeError("x")):
                with self.subTest(url=url, error=type(error).__name__):
                    with mock.patch.dict(self.answers, {url: error}):
                        self._assert_heavy("not a retest: the check stopped with an unexpected "
                                           "error (%s)" % type(error).__name__)


class _Response(io.BytesIO):
    """A response of the fake opener, with the headers that make the client log its budget."""

    status = 200
    headers = {"X-RateLimit-Limit": "1000", "X-RateLimit-Remaining": "900"}


class _CutOff(io.BytesIO):
    """The body of a response whose connection closes while it is read."""

    def read(self, *_):
        raise http.client.IncompleteRead(b"")


class _Opener:
    """Answers the requests of the real client from the table."""

    def __init__(self, answers):
        self.answers = answers

    def open(self, request, timeout):
        del timeout
        answer = self.answers[request.full_url]
        if isinstance(answer, Exception):
            raise answer
        return _Response(json.dumps(answer).encode("utf-8"))


class CommandTests(unittest.TestCase):
    def _main(self, answers, **environ):
        """(standard output, log) of the script, with a client that answers from the table."""
        return self._run(mock.patch.object(retest.rate, "ApiClient",
                                           lambda token: _Client(answers)), **environ)

    def _main_with_real_client(self, answers):
        """(standard output, log) of the script, with only the network replaced."""
        return self._run(mock.patch.object(retest.rate, "_OPENER", _Opener(answers)))

    def _run(self, fake, **environ):
        out, log = io.StringIO(), io.StringIO()
        with mock.patch.dict(os.environ, _environ(**environ), clear=True), fake, \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(log):
            self.assertEqual(0, retest.main())
        return out.getvalue(), log.getvalue()

    def test_the_class_goes_to_the_output_and_the_reason_to_the_log(self):
        # The workflow takes the whole standard output as the class.
        out, log = self._main(_answers())
        self.assertEqual("light\n", out)
        self.assertRegex(log, r"\Aturnstile: this run is light: run 100 finished .*\n\Z")
        out, log = self._main({})
        self.assertEqual("heavy\n", out)
        self.assertRegex(log, r"\Aturnstile: this run is heavy: 900 targets are selected, more "
                              r"than 64; not a retest: .*\n\Z")
        out, log = self._main({}, SUITE_WORKER_QUALIFICATION="true")
        self.assertEqual("heavy\n", out)
        self.assertIn("the added suite WORKER_QUALIFICATION is heavy", log)

    def test_the_lines_of_the_real_client_go_to_the_log(self):
        out, log = self._main_with_real_client(_answers())
        self.assertEqual("light\n", out)
        self.assertRegex(log, r"\AGitHub API budget: remaining=900 .*\n"
                              r"turnstile: this run is light: .*\n\Z")

    def test_an_error_answer_that_is_cut_off_is_heavy(self):
        cut = urllib.error.HTTPError(_RUNS, 502, "Bad Gateway", {}, _CutOff())
        out, log = self._main_with_real_client({**_answers(), _RUNS: cut})
        self.assertEqual("heavy\n", out)
        self.assertRegex(log, r"\Aturnstile: this run is heavy: .*; not a retest: the check "
                              r"stopped with an unexpected error \(IncompleteRead\)\n\Z")


class WiringTests(unittest.TestCase):
    """The names that the rule looks for are the ones that the workflow gives."""

    def setUp(self):
        self.text = Path(runfiles.Create().Rlocation(_WORKFLOW)).read_text(encoding="utf-8")

    def _job(self, name):
        found = re.search(r"^  " + name + r":\n(.*?)(?=^  \S)", self.text, re.S | re.M)
        self.assertIsNotNone(found, name)
        return found.group(1)

    def test_the_turnstile_job_records_the_tested_base_commit_once(self):
        job = self._job(retest.TURNSTILE_JOB)
        marked = [name for name in re.findall(r'(?m)^      - name: "?(.*?)"?$', job)
                  if retest.BASE_MARKER in name]
        value = "${{ needs.determine-targets.outputs.base_sha }}"
        self.assertEqual(["Classify remote-execution demand (tested base commit: %s)" % value],
                         marked)
        self.assertEqual(_record()["name"], marked[0].replace(value, _BASE))
        self.assertNotIn(admission.CLASS_MARKER, marked[0])
        self.assertIn("      base_sha: ${{ steps.pr-meta.outputs.base_sha }}\n",
                      self._job("determine-targets"))
        for line in ("TESTED_BASE: " + value, "PREVIOUS_HEAD: ${{ github.event.before }}",
                     "HEAD: ${{ github.event.pull_request.head.sha }}",
                     "TURNSTILE_TOKEN: ${{ github.token }}"):
            self.assertIn("          " + line + "\n", job)

    def test_the_pool_job_has_one_native_platform_build(self):
        self.assertEqual(1, self._job(retest.POOL_JOB).count(
            "      - name: " + retest.BUILD_STEP + "\n"))

    def test_the_rule_needs_no_further_permission(self):
        granted = re.search(r"(?m)^permissions:\n((?:  .*\n)+)", self.text).group(1).split("\n")
        self.assertEqual(["  contents: read", "  pull-requests: read", "  actions: read", ""],
                         granted)
        self.assertNotIn("permissions:", self._job(retest.TURNSTILE_JOB))
        self.assertNotIn("pull_request_target", self.text)

    def test_only_a_trusted_pull_request_reaches_the_turnstile(self):
        condition = re.search(r"(?m)^    if: (.*)$", self._job(retest.TURNSTILE_JOB)).group(1)
        self.assertIn("&& needs.gatekeeper.outputs.use_self_hosted_linux == 'true' }}", condition)


# Invented runs for the replay: name, minute of arrival, minutes in the lane, and whether the
# classes of the old rule and of this one call it heavy.
_REPLAY = (
    ("full-1", 0, 60, True, True),
    ("full-2", 1, 50, True, True),
    ("full-3", 2, 40, True, True),
    ("suite", 3, 4, True, False),       # A few targets and one light extra suite.
    ("retest", 5, 6, True, False),      # A corrected test on the same base commit.
    ("full-4", 6, 45, True, True),
    ("small", 7, 5, False, False),
)
_CAPACITY, _HEAVY_CAPACITY = 4, 2


def _payload(cls, admitted):
    """The jobs listing of a run that waits at its turnstile, or that holds a slot."""
    name = "Wait for Linux self-hosted lane (%s %s)" % (admission.CLASS_MARKER, cls)
    status = "completed" if admitted else "in_progress"
    jobs = [{"name": retest.TURNSTILE_JOB, "status": status,
             "steps": [{"name": name, "status": status}]}]
    return {"jobs": jobs + ([{"name": retest.POOL_JOB, "status": "in_progress"}]
                            if admitted else [])}


class _Replay:
    """_REPLAY minute by minute; `column` holds which runs are heavy."""

    def __init__(self, column):
        self.classes = [admission.HEAVY if run[column] else admission.LIGHT for run in _REPLAY]
        self.started = {}
        self.peak = self.peak_heavy = 0
        for minute in range(600):
            self._step(minute)
        self.waits = {run[0]: self.started[me] - run[1] for me, run in enumerate(_REPLAY)}

    def _active(self, minute):
        return [me for me, start in self.started.items() if minute < start + _REPLAY[me][2]]

    def _waiting(self, minute):
        return [me for me, run in enumerate(_REPLAY)
                if run[1] <= minute and me not in self.started]

    def _admits(self, me, minute):
        others = [other for other in self._active(minute) + self._waiting(minute) if other != me]
        return admission.decide({
            "capacity": _CAPACITY, "heavy_capacity": _HEAVY_CAPACITY, "class": self.classes[me],
            "turnstile_job": retest.TURNSTILE_JOB, "me": me, "pool": [retest.POOL_JOB],
            "runs": [{"id": other, "jobs": _payload(self.classes[other], other in self.started)}
                     for other in others]})["admit"]

    def _step(self, minute):
        for me in self._waiting(minute):
            if self._admits(me, minute):
                self.started[me] = minute
        active = [self.classes[me] for me in self._active(minute)]
        self.peak = max(self.peak, len(active))
        self.peak_heavy = max(self.peak_heavy, active.count(admission.HEAVY))


class ReplayTests(unittest.TestCase):
    """The same invented runs through the admission rule, with the old classes and the new."""

    def test_short_runs_stop_waiting_for_full_builds(self):
        before, after = _Replay(3).waits, _Replay(4).waits
        for name in ("suite", "retest"):
            with self.subTest(name=name):
                self.assertGreater(before[name], 30)
                self.assertEqual(0, after[name])
        self.assertEqual(0, after["small"])

    def test_no_full_build_waits_longer_and_the_limits_hold(self):
        before, replay = _Replay(3).waits, _Replay(4)
        for name in ("full-1", "full-2", "full-3", "full-4"):
            with self.subTest(name=name):
                self.assertLessEqual(replay.waits[name], before[name])
        self.assertLessEqual(replay.peak, _CAPACITY)
        self.assertEqual(_HEAVY_CAPACITY, replay.peak_heavy)


if __name__ == "__main__":
    unittest.main()
