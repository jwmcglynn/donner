"""Tests for the peer benchmark's statistics, acceptance rules and run driver."""

import collections
import json
import os
import sys
import tempfile
import textwrap
import unittest
from types import SimpleNamespace
from unittest import mock
from pathlib import Path

import peer_bench_report as report
import run_peer_bench as driver


def _s(median, mad=0.0):
    return report.Summary(median, mad, median, median, 15)


class SummaryTest(unittest.TestCase):
    def test_median_and_median_absolute_deviation(self):
        summary = report.summarize([10.0, 12.0, 11.0, 30.0, 9.0])
        # Deviations 1, 1, 0, 19, 2: their median is 1, their mean would be 4.6.
        self.assertEqual((summary.median, summary.mad), (11.0, 1.0))
        self.assertEqual((summary.minimum, summary.maximum, summary.count), (9.0, 30.0, 5))

    def test_rejects_no_repetitions(self):
        with self.assertRaises(ValueError):
            report.summarize([])


class NamingTest(unittest.TestCase):
    def test_group_replaces_the_peer_and_keeps_parameters(self):
        name = "W2_parallel_for/taskflow/threads:8/body_ns:25/grain:16/real_time"
        self.assertEqual(report.group_key(name), "W2_parallel_for/*/threads:8/body_ns:25/grain:16")
        self.assertEqual(report.peer_of(name), "taskflow")

    def test_cases_without_threads_group_at_one(self):
        self.assertEqual(report.group_key("W6_loop/serial/body_ns:25/grain:256"),
                         "W6_loop/*/threads:1/body_ns:25/grain:256")

    def test_other_lines_are_not_cases(self):
        self.assertIsNone(report.parse("busy_rounds_per_ns=0.5177"))
        with self.assertRaises(ValueError):
            report.group_key("calibrate")


class MetricTest(unittest.TestCase):
    def test_each_workload_has_its_metric(self):
        expected = {
            "W1_spawn_join": "ns_per_task", "W1_join_stolen": "ns_per_join",
            "W2_parallel_for": "items_per_second", "W3_fib": "ns_per_fork",
            "W3_tree": "ns_per_node", "W4_uneven_loop": "items_per_second",
            "W5_external_wake": "p50_ns", "W6_loop": "real_time", "W8_style": "real_time",
        }
        for workload, counter in expected.items():
            with self.subTest(workload=workload):
                self.assertEqual(report.metric_for(workload).counter, counter)
        self.assertFalse(report.metric_for("W2_parallel_for").lower_is_better)
        self.assertTrue(report.metric_for("W5_local_push_wake").lower_is_better)

    def test_every_per_unit_counter_is_converted_from_seconds(self):
        for counter in ("ns_per_task", "ns_per_join", "ns_per_fork", "ns_per_node"):
            with self.subTest(counter=counter):
                metric = report.Metric(counter, True)
                self.assertAlmostEqual(report.case_value({counter: 3.1e-7}, metric), 310.0)
        rate = report.Metric("items_per_second", False)
        self.assertEqual(report.case_value({"items_per_second": 5.0}, rate), 5.0)

    def test_real_time_must_be_in_nanoseconds(self):
        self.assertEqual(report.case_value({"real_time": 7.0, "time_unit": "ns"}, report.TIME), 7.0)
        with self.assertRaises(ValueError):
            report.case_value({"real_time": 7.0, "time_unit": "us"}, report.TIME)


class ThresholdTest(unittest.TestCase):
    def test_thresholds_follow_the_design_at_eight_threads(self):
        cases = {
            "W1_spawn_join/*/threads:8/k:64": 0.05,
            "W2_parallel_for/*/threads:8/body_ns:5/grain:1": 0.05,
            "W2_parallel_for/*/threads:8/body_ns:5/grain:16": 0.05,
            "W2_parallel_for/*/threads:8/body_ns:5/grain:256": 0.10,
            "W2_parallel_for/*/threads:8/body_ns:5/grain:auto": 0.10,
            "W3_fib/*/threads:8/cutoff:0": 0.05,
            "W3_fib/*/threads:8/cutoff:12": 0.10,
            "W3_tree/*/threads:8/balanced": 0.10,
            "W4_uneven_loop/*/threads:8/grain:1": 0.10,
            "W5_external_wake/*/threads:8/samples:10000": 0.10,
            "W8_style/*/threads:8/elements:622/body_ns:1000": 0.03,
            "W6_loop/*/threads:1/body_ns:25/grain:256": None,
            "W3_fib_coroutine/*/threads:8/cutoff:0": None,
        }
        for group, expected in cases.items():
            with self.subTest(group=group):
                self.assertEqual(report.threshold_for(group), expected)

    def test_other_thread_counts_are_not_gated(self):
        for threads in (1, 2, 4, 128):
            with self.subTest(threads=threads):
                self.assertIsNone(report.threshold_for("W1_spawn_join/*/threads:%d/k:64" % threads))


class RelativeTest(unittest.TestCase):
    TIME = report.Metric("ns_per_task", True)
    RATE = report.Metric("items_per_second", False)
    GROUP = "W1_spawn_join/*/threads:8/k:64"

    def compare(self, summaries, metric=None, **kwargs):
        return report.relative("r", self.GROUP, summaries, metric or self.TIME, 0.05, **kwargs)

    def test_best_peer_excludes_the_baseline_and_other_donner_forms(self):
        verdict = self.compare({"donner": _s(100), "taskflow": _s(120), "std_thread_pool": _s(10),
                                "donner_non_worker": _s(5), "enkits": _s(110)})
        self.assertEqual(verdict.reference, "enkits")
        self.assertTrue(verdict.meets)

    def test_within_the_threshold_meets_and_beyond_it_misses(self):
        self.assertTrue(self.compare({"donner": _s(104), "enkits": _s(100)}).meets)
        verdict = self.compare({"donner": _s(106), "enkits": _s(100)})
        self.assertFalse(verdict.meets)
        self.assertFalse(verdict.needs_confirmation)

    def test_a_small_miss_inside_either_deviation_needs_confirmation(self):
        self.assertTrue(self.compare({"donner": _s(106, mad=2), "enkits": _s(100)})
                        .needs_confirmation)
        self.assertTrue(self.compare({"donner": _s(106), "enkits": _s(100, mad=2)})
                        .needs_confirmation)
        self.assertFalse(self.compare({"donner": _s(106, mad=0.5), "enkits": _s(100, mad=0.5)})
                         .needs_confirmation)

    def test_a_confirmed_verdict_is_met_or_missed(self):
        verdict = self.compare({"donner": _s(106, mad=2), "enkits": _s(100)}, confirmed=True)
        self.assertFalse(verdict.meets)
        self.assertFalse(verdict.needs_confirmation)

    def test_throughput_is_compared_in_the_other_direction(self):
        group_rate = {"donner": _s(96), "taskflow": _s(100)}
        self.assertTrue(self.compare(group_rate, self.RATE).meets)
        self.assertFalse(self.compare({"donner": _s(90), "taskflow": _s(100)}, self.RATE).meets)

    def test_w1_one_task_per_item_excludes_partitioned_peers(self):
        summaries = {"donner": _s(100), "enkits": _s(10), "taskflow": _s(102)}
        self.assertFalse(self.compare(summaries).meets)
        per_item = self.compare(summaries, exclude=report.PARTITIONED_W1_PEERS)
        self.assertEqual(per_item.reference, "taskflow")
        self.assertTrue(per_item.meets)

    def test_the_note_sits_beside_its_workload_only(self):
        self.assertEqual(self.compare({"donner": _s(1), "enkits": _s(1)},
                                      workload="W1_spawn_join").note,
                         "one task set of size K, partitioned into ranges")
        self.assertEqual(self.compare({"donner": _s(1), "filament": _s(1)},
                                      workload="W1_spawn_join").note, "")

    def test_no_verdict_without_donner_or_a_peer(self):
        self.assertIsNone(self.compare({"donner": _s(1), "std_thread_pool": _s(1)}))
        self.assertIsNone(self.compare({"enkits": _s(1)}))


class OtherRulesTest(unittest.TestCase):
    def test_idle_cpu_allows_one_percent_of_a_core_more(self):
        group = "W5_external_wake/*/threads:8/samples:10000"
        self.assertTrue(report.idle_cpu(group, {"donner_non_worker": _s(1.9), "taskflow": _s(1.0)}).meets)
        self.assertFalse(report.idle_cpu(group, {"donner_non_worker": _s(2.1), "taskflow": _s(1.0)}).meets)

    def test_w6_against_the_serial_loop(self):
        # Each value meets its own margin and would fail the other's.
        verdicts = report.against_serial("W6_loop/*/threads:1/body_ns:25/grain:256", {
            "serial": _s(100), "donner_zero_workers": _s(103),
            "donner_compiled_out": _s(101), "donner_one_worker": _s(108)})
        self.assertEqual([(v.rule, v.meets) for v in verdicts],
                         [("W6 donner_zero_workers", False),
                          ("W6 donner_compiled_out", True),
                          ("W6 donner_one_worker", True)])

    def test_scaling_efficiency_within_ten_points(self):
        self.assertAlmostEqual(report.efficiency(800, 125, 8), 0.8)
        key = "W3_fib/cutoff:12"
        medians = {(key, "donner", 1): 800, (key, "donner", 8): 125,  # 0.80
                   (key, "taskflow", 1): 800, (key, "taskflow", 8): 115}  # 0.87
        [verdict] = report.scaling(medians)
        self.assertTrue(verdict.meets)
        medians[(key, "donner", 8)] = 160  # 0.625
        self.assertFalse(report.scaling(medians)[0].meets)
        ungated = report.scaling(medians, perf_cores=4)[0]
        self.assertFalse(ungated.gated)
        self.assertIn("| not gated (missed) |", report.markdown([ungated], [], ""))

    def test_scaling_inverts_rates_and_uses_the_serial_walk_for_w8(self):
        rate_key = "W2_parallel_for/body_ns:25/grain:256"
        style_key = "W8_style/elements:5137/body_ns:5000"
        medians = {(rate_key, "donner", 1): 1.0, (rate_key, "donner", 8): 7.6,  # 0.95
                   (rate_key, "enkits", 1): 1.0, (rate_key, "enkits", 8): 8.0,  # 1.0
                   (style_key, "serial", 1): 800, (style_key, "donner", 8): 125,  # 0.8
                   (style_key, "filament", 8): 100}  # 1.0
        verdicts = {v.group: v for v in report.scaling(medians)}
        self.assertAlmostEqual(verdicts[rate_key + "/threads:8"].donner, 0.95)
        self.assertTrue(verdicts[rate_key + "/threads:8"].meets)
        self.assertFalse(verdicts[style_key + "/threads:8"].meets)

    def test_markdown_states_the_gate_notes_and_unavailable_peers(self):
        verdict = report.relative("W1_spawn_join", "W1_spawn_join/*/threads:8/k:64",
                                  {"donner": _s(100), "enkits": _s(90)}, report.metric_for(
                                      "W1_spawn_join"), 0.05, workload="W1_spawn_join")
        text = report.markdown([verdict], [("W3_fib_coroutine/libfork/threads:8/cutoff:0",
                                            _s(5))], "Quiet-machine gate: passed.")
        self.assertTrue(text.startswith("Quiet-machine gate: passed."))
        self.assertIn("enkits (one task set of size K, partitioned into ranges)", text)
        self.assertIn("| missed |", text)
        self.assertIn("W3_fib_coroutine/libfork", text)
        self.assertIn("- onetbb:", text)


def _entry(name, **values):
    return {"name": name, "run_type": "iteration", "time_unit": "ns", **values}


class FakeBench:
    """Answers the driver's listing and case runs with a fixed value per case name."""

    def __init__(self, values):
        self.values, self.calls = values, collections.Counter()

    def __call__(self, argv):
        if argv[1] == "--benchmark_list_tests":
            return "busy_rounds_per_ns=0.5\n" + "\n".join(self.values) + "\n"
        name = argv[1].removeprefix("--benchmark_filter=^").removesuffix("$").replace("\\", "")
        self.calls[name] += 1
        return json.dumps({"benchmarks": [_entry(name, **self.values[name])]})


def _results(values):
    """Driver results: case name to entries, from per-case lists of counter dictionaries."""
    return {name: [_entry(name, **v) for v in entries] for name, entries in values.items()}


class VerdictsForTest(unittest.TestCase):
    def test_w5_external_wake_is_judged_by_the_non_worker_form(self):
        group = "W5_external_wake/*/threads:8/samples:10000"
        name = "W5_external_wake/%s/threads:8/samples:10000/real_time"
        results = _results({
            name % "donner_non_worker": [{"p50_ns": 105, "p99_ns": 120,
                                          "idle_cpu_percent_of_core": 1.5}],
            name % "taskflow": [{"p50_ns": 100, "p99_ns": 100, "idle_cpu_percent_of_core": 1.0}],
        })
        verdicts = {v.rule: v for v in driver.verdicts_for(group, list(results), results, False)}
        self.assertEqual(set(verdicts), {"W5_external_wake", "W5 p99", "W5 idle CPU"})
        # A 20 percent p99 excess meets the 25 percent rule and would fail a 10 percent one.
        self.assertTrue(verdicts["W5 p99"].meets)
        self.assertTrue(verdicts["W5_external_wake"].meets)
        self.assertTrue(verdicts["W5 idle CPU"].meets)

    def test_w1_and_w6_dispatch(self):
        w1 = "W1_spawn_join/%s/threads:8/k:64/real_time"
        results = _results({w1 % p: [{"ns_per_task": v}] for p, v in
                            (("donner", 1e-7), ("enkits", 1e-8), ("taskflow", 2e-7))})
        rules = [v.rule for v in driver.verdicts_for("W1_spawn_join/*/threads:8/k:64",
                                                     list(results), results, False)]
        verdicts = driver.verdicts_for("W1_spawn_join/*/threads:8/k:64", list(results), results,
                                       False)
        self.assertEqual(rules, ["W1_spawn_join, one task per item", "W1_spawn_join, all peers"])
        # enkiTS's partitioned form is faster, but only the per-item comparison is gated.
        self.assertEqual([(v.reference, v.meets, v.gated) for v in verdicts],
                         [("taskflow", True, True), ("enkits", False, False)])
        self.assertFalse(verdicts[1].needs_confirmation)
        w6 = "W6_loop/%s/body_ns:25/grain:256/real_time"
        results = _results({w6 % p: [{"real_time": 100}] for p in
                            ("serial", "donner_zero_workers", "donner_compiled_out",
                             "donner_one_worker")})
        self.assertEqual(len(driver.verdicts_for("W6_loop/*/threads:1/body_ns:25/grain:256",
                                                 list(results), results, False)), 3)

    def test_other_thread_counts_get_no_verdict(self):
        w1 = "W1_spawn_join/%s/threads:4/k:64/real_time"
        results = _results({w1 % p: [{"ns_per_task": 1e-7}] for p in ("donner", "taskflow")})
        self.assertEqual(driver.verdicts_for("W1_spawn_join/*/threads:4/k:64", list(results),
                                             results, False), [])


class GateTest(unittest.TestCase):
    def calibration(self, nanoseconds):
        def runner(argv):
            return json.dumps({"benchmarks": [_entry(driver.CALIBRATION_CASE,
                                                     real_time=nanoseconds)]})
        return runner

    def test_waits_for_the_load_to_decay_then_checks_drift(self):
        loads = iter([0.9, 0.8, 0.4, 0.4])
        slept = []
        gate = {"calibration_before_ns": 100.0}
        passed = driver.finish_gate("b", gate, self.calibration(102.0), slept.append,
                                    lambda: next(loads))
        self.assertTrue(passed)
        self.assertEqual(gate["cool_down_seconds"], 2 * driver.COOL_DOWN_STEP_SECONDS)
        self.assertEqual(len(slept), 2)

    def test_fails_on_drift_busy_windows_or_a_load_that_stays_high(self):
        quiet = lambda: 0.1  # noqa: E731
        gate = {"calibration_before_ns": 100.0}
        self.assertFalse(driver.finish_gate("b", gate, self.calibration(104.0), lambda s: None,
                                            quiet))
        gate = {"calibration_before_ns": 100.0, "busy_windows": [{"case": "x", "cores": 1}]}
        self.assertFalse(driver.finish_gate("b", gate, self.calibration(100.0), lambda s: None,
                                            quiet))
        gate = {"calibration_before_ns": 100.0}
        self.assertFalse(driver.finish_gate("b", gate, self.calibration(100.0), lambda s: None,
                                            lambda: 0.9))
        self.assertEqual(gate["cool_down_seconds"], driver.COOL_DOWN_LIMIT_SECONDS)

    def test_a_busy_window_stops_the_run(self):
        class Busy:
            def core_fraction(self):
                return 0.5

        bench = FakeBench({DriverTest.W1 % "donner": {"ns_per_task": 1e-7},
                           DriverTest.W1 % "taskflow": {"ns_per_task": 1e-7}})
        gate, results = {}, collections.defaultdict(list)
        with mock.patch.object(driver, "OtherCpu", Busy), \
                self.assertRaisesRegex(driver.GateRejected, "0.50 cores") as stopped:
            driver.collect("b", list(bench.values) * 2, 0, results, gate, bench)
        self.assertEqual(stopped.exception.status, 3)
        self.assertFalse(gate["passed"])
        self.assertEqual(sum(bench.calls.values()), 1)

    def test_results_state_the_gate_or_the_error(self):
        with tempfile.TemporaryDirectory(dir=os.environ.get("TEST_TMPDIR")) as root:
            out = Path(root)
            for record, expected in (({"gate": "skipped"}, "gate: skipped"),
                                     ({"gate": {"passed": True}}, "gate: passed"),
                                     ({"gate": {"passed": False}}, "gate: FAILED"),
                                     ({"gate": {}, "error": "x failed"}, "The run stopped: x")):
                with self.subTest(expected=expected):
                    driver.write(out, record, {}, [], {})
                    self.assertIn(expected, (out / "results.md").read_text())
                    self.assertEqual(json.loads((out / "raw.json").read_text())["record"], record)

    def test_a_recorded_row_that_cannot_be_read_still_writes_the_results(self):
        case = "W8_style/donner_non_worker/threads:1/elements:200/body_ns:1000/real_time"
        groups = {"W8_style/*/threads:1/elements:200/body_ns:1000": [case]}
        with tempfile.TemporaryDirectory(dir=os.environ.get("TEST_TMPDIR")) as root:
            out = Path(root)
            driver.write(out, {"gate": "skipped"}, {case: [{"name": case}]}, [], groups)
            self.assertIn("The run stopped: a recorded row", (out / "results.md").read_text())
            self.assertIn(case, json.loads((out / "raw.json").read_text())["results"])


class DriverTest(unittest.TestCase):
    W1 = "W1_spawn_join/%s/threads:8/k:64/real_time"

    def test_listing_ignores_lines_that_are_not_cases(self):
        bench = FakeBench({self.W1 % "donner": {}})
        self.assertEqual(driver.list_cases("b", ".", bench), [self.W1 % "donner"])

    def test_interleaves_each_peers_repetitions(self):
        groups = {"g1": ["a/donner", "a/taskflow"], "g2": ["b/donner"]}
        self.assertEqual(driver.interleaved(groups, 2), ["a/donner", "a/taskflow", "b/donner"] * 2)

    def test_wake_cases_warm_up_inside_the_case(self):
        argvs = []

        def runner(argv):
            argvs.append(argv)
            return json.dumps({"benchmarks": [_entry(argv[1])]})

        driver.run_case("b", "W5_external_wake/donner_non_worker/threads:8/samples:10000", 1.0,
                        runner)
        driver.run_case("b", self.W1 % "donner", 1.0, runner)
        self.assertIn("--benchmark_min_warmup_time=0", argvs[0])
        self.assertIn("--benchmark_min_warmup_time=1", argvs[1])

    def test_run_case_fails_on_a_benchmark_error(self):
        def runner(argv):
            return json.dumps({"benchmarks": [{"name": "x", "error_occurred": True,
                                               "error_message": "output differs"}]})

        with self.assertRaisesRegex(driver.CaseFailed, "output differs"):
            driver.run_case("bench", "x", 1.0, runner)

    def judge(self, donner, taskflow, repetitions=3):
        values = {self.W1 % "donner": {"ns_per_task": donner},
                  self.W1 % "taskflow": {"ns_per_task": taskflow}}
        bench = FakeBench(values)
        groups = {"W1_spawn_join/*/threads:8/k:64": [self.W1 % "donner", self.W1 % "taskflow"]}
        results = collections.defaultdict(list)
        driver.collect("b", driver.interleaved(groups, repetitions), 0, results, None, bench)
        return driver.judge("b", groups, repetitions, 0, results, None, bench), bench, results

    def test_a_clear_result_is_not_rerun(self):
        verdicts, bench, _ = self.judge(100e-9, 120e-9)
        self.assertEqual(bench.calls[self.W1 % "donner"], 3)
        self.assertTrue(all(v.meets for v in verdicts))

    def test_a_close_miss_is_rerun_with_as_many_repetitions_and_pooled(self):
        values = iter([106e-9, 100e-9, 110e-9])  # MAD 4 ns: a 1 ns miss is inside it.
        bench = FakeBench({self.W1 % "donner": {}, self.W1 % "taskflow": {"ns_per_task": 100e-9}})
        original = bench.__call__

        def runner(argv):
            out = json.loads(original(argv)) if "benchmark_filter" in argv[1] else None
            if out and "donner" in argv[1]:
                out["benchmarks"][0]["ns_per_task"] = next(values, 106e-9)
                return json.dumps(out)
            return json.dumps(out) if out else original(argv)

        groups = {"W1_spawn_join/*/threads:8/k:64": [self.W1 % "donner", self.W1 % "taskflow"]}
        results = collections.defaultdict(list)
        driver.collect("b", driver.interleaved(groups, 3), 0, results, None, runner)
        verdicts = driver.judge("b", groups, 3, 0, results, None, runner)
        self.assertEqual(len(results[self.W1 % "donner"]), 6)
        self.assertTrue(all(not v.needs_confirmation for v in verdicts))

    def test_parses_ps_cpu_times(self):
        self.assertEqual(driver.cpu_seconds_by_process(lambda argv: "  10 00:00:01\n 11 1-00:00:00\n"),
                         {10: 1.0, 11: 86400.0})

    def test_other_cpu_without_proc_uses_the_growth_of_other_processes(self):
        me = os.getpid()
        samples = iter(["  1 0:01.00\n  2 0:00.50\n %d 0:00.00\n" % me,
                        "  1 0:03.00\n  3 0:09.00\n %d 0:05.00\n" % me])
        with tempfile.TemporaryDirectory(dir=os.environ.get("TEST_TMPDIR")) as root, \
                mock.patch.object(driver.time, "monotonic", side_effect=[0.0, 2.0]):
            window = driver.OtherCpu(Path(root), lambda argv: next(samples))
            # Only pid 1 is another process alive at both ends: two seconds over two seconds.
            self.assertAlmostEqual(window.core_fraction(), 1.0)

    def test_other_cpu_reads_proc_stat_minus_this_process_and_its_children(self):
        usage = iter([SimpleNamespace(ru_utime=0.0, ru_stime=0.0),
                      SimpleNamespace(ru_utime=0.0, ru_stime=0.0),
                      SimpleNamespace(ru_utime=1.0, ru_stime=0.0),
                      SimpleNamespace(ru_utime=3.0, ru_stime=1.0)])
        with tempfile.TemporaryDirectory(dir=os.environ.get("TEST_TMPDIR")) as root, \
                mock.patch.object(driver.time, "monotonic", side_effect=[0.0, 2.0]), \
                mock.patch.object(driver.resource, "getrusage", lambda who: next(usage)):
            proc = Path(root)
            ticks = os.sysconf("SC_CLK_TCK")
            (proc / "stat").write_text("cpu 0 0 0 999 0 0 0 0 0 0\ncpu0 0 0 0 0\n")
            window = driver.OtherCpu(proc)
            # Ten seconds of busy time, five of them the driver's and its case processes'.
            (proc / "stat").write_text("cpu %d 0 0 999 0 0 0 0 0 0\n" % (10 * ticks))
            self.assertAlmostEqual(window.core_fraction(), 2.5)


FAKE_BENCH = textwrap.dedent("""\
    import json, sys
    VALUES = json.load(open(__file__ + ".json"))
    if sys.argv[1] == "--benchmark_list_tests":
        print("busy_rounds_per_ns=0.5", file=sys.stderr)
        for name in VALUES:
            print(name)
        sys.exit(0)
    name = sys.argv[1].split("^", 1)[1][:-1]  # The case names here need no escaping.
    if VALUES[name] is None:
        print("not json")
        sys.exit(0)
    entry = {"name": name, "run_type": "iteration", "time_unit": "ns", "real_time": 1000.0}
    entry.update(VALUES[name])
    print(json.dumps({"benchmarks": [entry]}))
    """)


class MainTest(unittest.TestCase):
    """The driver end to end against a fake benchmark, as `bazel run` starts it."""

    W8 = "W8_style/%s/threads:1/elements:200/body_ns:1000/real_time"
    W1 = "W1_spawn_join/%s/threads:8/k:64/real_time"

    def run_main(self, values, *extra):
        root = Path(tempfile.mkdtemp(dir=os.environ.get("TEST_TMPDIR")))
        (root / "bench.py").write_text(FAKE_BENCH)
        (root / "bench.py.json").write_text(json.dumps(values))
        bench = root / "bench"
        bench.write_text("#!/bin/sh\nexec %s %s \"$@\"\n" % (sys.executable, root / "bench.py"))
        bench.chmod(0o755)
        (root / "extra.json").write_text(json.dumps({"compiler": "test"}))
        with mock.patch.dict(os.environ, {"BUILD_WORKING_DIRECTORY": str(root)}):
            status = driver.main(["--bench", "bench", "--cases", ".", "--out", "out",
                                  "--repetitions", "1", "--warmup-seconds", "0",
                                  "--record", "extra.json", "--no-gate", *extra])
        out = root / "out"
        return status, (out / "results.md").read_text(), json.loads((out / "raw.json").read_text())

    def test_records_the_serial_reference_and_the_non_worker_form(self):
        values = {self.W8 % "serial": {}, self.W8 % "donner": {},
                  self.W8 % "donner_non_worker": {}, self.W8 % "taskflow": {}}
        status, results, raw = self.run_main(values)
        self.assertEqual(status, 0)
        self.assertEqual(raw["record"]["compiler"], "test")
        self.assertIn("gate: skipped", results)
        for peer in ("serial", "donner_non_worker"):
            self.assertIn(self.W8 % peer, results)

    def test_a_case_whose_output_is_not_json_stops_the_run_and_shows_the_error(self):
        values = {self.W1 % "donner": {"ns_per_task": 1e-7}, self.W1 % "taskflow": None}
        status, results, raw = self.run_main(values)
        self.assertEqual(status, 4)
        self.assertIn("The run stopped: %s printed output" % (self.W1 % "taskflow"), results)
        self.assertIn(self.W1 % "donner", raw["results"])

    def test_a_terminated_run_still_writes_its_results(self):
        stop = mock.patch.object(driver, "judge", side_effect=lambda *a: driver.stop_on_terminate(
            15, None))
        with stop:
            status, results, raw = self.run_main(
                {self.W1 % "donner": {"ns_per_task": 1e-7},
                 self.W1 % "taskflow": {"ns_per_task": 1e-7}})
        self.assertEqual(status, 4)
        self.assertIn("The run stopped: the driver was stopped by signal 15", results)
        self.assertEqual(len(raw["results"][self.W1 % "donner"]), 1)

    def test_a_missing_counter_shows_the_error_and_keeps_the_data(self):
        values = {self.W1 % "donner": {}, self.W1 % "taskflow": {}}
        status, results, raw = self.run_main(values)
        self.assertEqual(status, 4)
        self.assertIn("The run stopped:", results)
        self.assertEqual(len(raw["results"][self.W1 % "donner"]), 1)

if __name__ == "__main__":
    unittest.main()
