"""Runs the scheduler peer benchmark the way the task scheduler design prescribes.

Every repetition of every case is a fresh process, so only one pool exists at a time;
repetitions are interleaved across peers (each peer's first process, then each peer's second);
each process warms up before its single timed run. A quiet-machine gate runs before, during and
after: the run is rejected when the one-minute load average exceeds 0.5 per core, when processes
other than the benchmark used more than 5 percent of a core during any case's process, or when
the median of the fixed calibration case moved by more than 3 percent between the checks before
and after. A busy case process stops the run there, since the gate has already failed. A
comparison that misses its threshold by less than the larger median absolute
deviation is rerun once with as many repetitions again.

Exit status: 0 when the gate passed (or was skipped), 2 when it refused to start (the load was too
high or the calibration case failed), 3 when it failed during or after the run, 4 when a case
failed or its output could not be read; `raw.json` and `results.md` are written whenever the run
started. A bench or record file that cannot be read stops the driver before the run with a
traceback. After the run the driver waits, up to a bound, for the load average to decay from the
run's own threads before the final checks.

Usage:
  run_peer_bench.py --bench <task_scheduler_peer_bench binary> --cases <regex> --out <dir>
      [--repetitions 15] [--warmup-seconds 1] [--record extra.json] [--no-gate]
"""

from __future__ import annotations

import argparse
import collections
import json
import os
import platform
import re
import resource
import signal
import subprocess
import sys
import time
from pathlib import Path
from typing import Callable, Mapping, Sequence

import peer_bench_report as report

CALIBRATION_CASE = "W0_calibration/serial/threads:1/real_time"
CALIBRATION_RUNS = 5
MAX_LOAD_PER_CORE = 0.5
MAX_OTHER_CORE_FRACTION = 0.05
MAX_CALIBRATION_DRIFT = 0.03

Runner = Callable[[Sequence[str]], str]


class CaseFailed(RuntimeError):
    status = 4


class GateRejected(CaseFailed):
    """The gate failed during the run; the run stops there rather than finishing to no use."""

    status = 3


def run_process(argv: Sequence[str]) -> str:
    return subprocess.run(argv, check=True, capture_output=True, text=True).stdout


def list_cases(bench: str, pattern: str, runner: Runner = run_process) -> list[str]:
    """Case names matching `pattern`; lines that are not case names are ignored."""
    regex = re.compile(pattern)
    return [n for n in runner([bench, "--benchmark_list_tests"]).split()
            if report.parse(n) is not None and regex.search(n)]


def run_case(bench: str, case: str, warmup: float, runner: Runner = run_process) -> dict:
    """One fresh process: warm up, run the case once, return its JSON entry."""
    if case.startswith("W5_"):
        warmup = 0.0  # W5 warms up inside its case: a warm-up iteration would take 100 s.
    try:
        out = runner([bench, "--benchmark_filter=^%s$" % re.escape(case),
                      "--benchmark_min_warmup_time=%g" % warmup, "--benchmark_repetitions=1",
                      "--benchmark_format=json"])
    except subprocess.CalledProcessError as error:
        raise CaseFailed("%s exited with %s" % (case, error.returncode)) from error
    try:
        entries = [b for b in json.loads(out[out.index("{"):])["benchmarks"]
                   if b.get("run_type", "iteration") == "iteration"]
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        raise CaseFailed("%s printed output that is not the benchmark's JSON: %s"
                         % (case, error)) from error
    if len(entries) != 1:
        raise CaseFailed("%s produced %d entries" % (case, len(entries)))
    if entries[0].get("error_occurred"):
        raise CaseFailed("%s failed: %s" % (case, entries[0].get("error_message")))
    return entries[0]


class OtherCpu:
    """CPU time of processes other than the benchmark's, over one window.

    On Linux it is the system's user, nice, system and steal time from /proc/stat minus this
    process's and its children's (each case process is a child), which also counts processes that
    start and exit within the window. Elsewhere it is the growth of every other process's CPU
    time from ps between the window's ends, which sees only processes alive at both ends; ps
    reports macOS times to hundredths of a second.
    """

    def __init__(self, proc: Path = Path("/proc"), runner: Runner = run_process):
        self._proc, self._runner = proc, runner
        self._linux = (proc / "stat").exists()
        self._start = self._sample()

    def _sample(self):
        now = time.monotonic()
        if self._linux:
            fields = [int(f) for f in (self._proc / "stat").read_text().splitlines()[0].split()[1:]]
            busy = sum(fields[i] for i in (0, 1, 2, 7) if i < len(fields))
            own = resource.getrusage(resource.RUSAGE_SELF)
            children = resource.getrusage(resource.RUSAGE_CHILDREN)
            mine = own.ru_utime + own.ru_stime + children.ru_utime + children.ru_stime
            return now, busy / os.sysconf("SC_CLK_TCK") - mine
        return now, cpu_seconds_by_process(self._runner)

    def core_fraction(self) -> float:
        """Other processes' CPU since the window began, in cores, averaged over the window."""
        end = self._sample()
        wall = max(end[0] - self._start[0], 1e-9)
        if self._linux:
            return max(0.0, end[1] - self._start[1]) / wall
        before, after = self._start[1], end[1]
        grown = sum(max(0.0, after[p] - before[p]) for p in after
                    if p in before and p != os.getpid())
        return grown / wall


def cpu_seconds_by_process(runner: Runner = run_process) -> dict[int, float]:
    """CPU time of every process, from ps, keyed by pid."""
    seconds: dict[int, float] = {}
    for line in runner(["ps", "-A", "-o", "pid=,time="]).splitlines():
        parts = line.split()
        if len(parts) != 2:
            continue
        days, _, clock = parts[1].rpartition("-")
        fields = [float(f) for f in clock.split(":")]
        while len(fields) < 3:
            fields.insert(0, 0.0)
        seconds[int(parts[0])] = (int(days or 0) * 86400 + fields[0] * 3600 + fields[1] * 60
                                  + fields[2])
    return seconds


def calibration_median(bench: str, runner: Runner = run_process) -> float:
    values = [float(run_case(bench, CALIBRATION_CASE, 0.1, runner)["real_time"])
              for _ in range(CALIBRATION_RUNS)]
    return report.summarize(values).median


def platform_record(runner: Runner = run_process) -> dict:
    """What the results record beside the numbers about the machine."""
    record = {"system": platform.system(), "machine": platform.machine(),
              "release": platform.release(), "cpus": os.cpu_count()}
    governor = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
    if governor.exists():
        record["governor"] = governor.read_text().strip()
    if platform.system() == "Darwin":
        for key in ("hw.model", "hw.perflevel0.physicalcpu", "hw.perflevel1.physicalcpu"):
            try:
                record[key] = runner(["sysctl", "-n", key]).strip()
            except (subprocess.CalledProcessError, OSError):
                record[key] = "unavailable"
        for key, argv in (("power", ["pmset", "-g", "batt"]), ("thermal", ["pmset", "-g", "therm"])):
            try:
                record[key] = runner(argv).strip()
            except (subprocess.CalledProcessError, OSError):
                record[key] = "unavailable"
    return record


def performance_cores(record: Mapping[str, object]) -> int | None:
    value = record.get("hw.perflevel0.physicalcpu")
    return int(value) if isinstance(value, str) and value.isdigit() else None


def interleaved(groups: Mapping[str, Sequence[str]], repetitions: int) -> list[str]:
    """Each group's cases in peer order, the whole order repeated: first processes, then second."""
    order = []
    for _ in range(repetitions):
        for cases in groups.values():
            order.extend(cases)
    return order


def collect(bench: str, order: Sequence[str], warmup: float, results: dict[str, list[dict]],
            gate: dict | None, runner: Runner = run_process) -> None:
    """Runs `order`, appending to `results`; with `gate`, records any case whose process ran
    while other processes used more than the allowed share of a core."""
    for case in order:
        window = OtherCpu() if gate is not None else None
        results[case].append(run_case(bench, case, warmup, runner))
        if window is not None:
            share = window.core_fraction()
            if share > MAX_OTHER_CORE_FRACTION:
                gate.setdefault("busy_windows", []).append({"case": case, "cores": share})
                gate["passed"] = False
                raise GateRejected("the gate failed during %s: other processes used %.2f cores"
                                   % (case, share))


def summaries_for(group_cases: Sequence[str], results: Mapping[str, list[dict]],
                  metric: report.Metric) -> dict[str, report.Summary]:
    return {report.peer_of(c): report.summarize([report.case_value(e, metric)
                                                 for e in results[c]])
            for c in group_cases if results.get(c)}


def verdicts_for(group: str, group_cases: Sequence[str], results: Mapping[str, list[dict]],
                 confirmed: bool) -> list:
    """Every rule that applies to one group."""
    workload = group.split("/", 1)[0]
    if workload.startswith("W6_"):
        return report.against_serial(group, summaries_for(group_cases, results, report.TIME),
                                     confirmed)
    threshold = report.threshold_for(group)
    if threshold is None:
        return []
    metric = report.metric_for(workload)
    summaries = summaries_for(group_cases, results, metric)
    found = [report.relative(workload, group, summaries, metric, threshold,
                             confirmed=confirmed, workload=workload)]
    if workload == "W1_spawn_join":
        # W1 is judged against the peers that spawn one task per item; the comparison with every
        # peer, partitioned forms included, is reported beside it.
        found = [report.relative("W1_spawn_join, one task per item", group, summaries, metric,
                                 threshold, exclude=report.PARTITIONED_W1_PEERS,
                                 confirmed=confirmed, workload=workload),
                 report.reported_only(report.relative("W1_spawn_join, all peers", group,
                                                      summaries, metric, threshold,
                                                      workload=workload))]
    if workload.startswith("W5_"):
        found.append(report.relative("W5 p99", group, summaries_for(group_cases, results,
                                                                    report.P99),
                                     report.P99, 0.25, confirmed=confirmed, workload=workload))
        if workload == "W5_external_wake":
            found.append(report.idle_cpu(group, summaries_for(group_cases, results, report.IDLE),
                                         confirmed))
    return [v for v in found if v is not None]


def judge(bench: str, groups: Mapping[str, Sequence[str]], repetitions: int, warmup: float,
          results: dict[str, list[dict]], gate: dict | None, runner: Runner = run_process) -> list:
    """Verdicts per group, applying the confirmation rule; extends `results` with any reruns."""
    verdicts = []
    for group, group_cases in groups.items():
        found = verdicts_for(group, group_cases, results, confirmed=False)
        if any(v.needs_confirmation for v in found):
            collect(bench, interleaved({group: group_cases}, repetitions), warmup, results, gate,
                    runner)
            found = verdicts_for(group, group_cases, results, confirmed=True)
        verdicts.extend(found)
    return verdicts


def _rows(cases: Sequence[str], results: Mapping[str, list[dict]], metric: report.Metric,
          suffix: str = "") -> list:
    return [(c + suffix, report.summarize([report.case_value(e, metric) for e in results[c]]))
            for c in cases if results.get(c)]


def _group_rows(group: str, cases: Sequence[str], results: Mapping[str, list[dict]]) -> list:
    workload = group.split("/", 1)[0]
    rows = []
    if workload == "W3_tree" and group.endswith("/unbalanced"):
        rows += _rows(cases, results, report.Metric("peak_rss_kb", True), " peak RSS (KiB)")
    if workload.startswith("W6_"):
        return rows
    form = report.donner_form(workload)
    if not any(report.peer_of(c) == form for c in cases):
        return rows + _rows(cases, results, report.metric_for(workload))
    if workload != "W8_style":
        return rows
    # W8's serial reference and non-worker form (kept for the style pass's threshold
    # calibration) share a group with the compared forms and are recorded beside them.
    return rows + _rows([c for c in cases if report.peer_of(c) in ("serial", "donner_non_worker")],
                        results, report.metric_for(workload))


def recorded_rows(groups: Mapping[str, Sequence[str]], results: Mapping[str, list[dict]]):
    """Rows reported outside the comparison: groups without their Donner form (libfork's
    coroutine forms, the hybrid row, the serial references), W8's non-worker form, and the
    unbalanced tree's peak memory."""
    return [row for group, cases in groups.items() for row in _group_rows(group, cases, results)]


def scaling_medians(results: Mapping[str, list[dict]]) -> dict:
    medians = {}
    for case, entries in results.items():
        parsed = report.parse(case)
        if parsed is None or not entries:
            continue
        metric = report.metric_for(parsed.workload)
        medians[(parsed.workload + parsed.rest, parsed.peer, parsed.threads)] = report.summarize(
            [report.case_value(e, metric) for e in entries]).median
    return medians


def write(out: Path, record: dict, results: Mapping, verdicts: list,
          groups: Mapping[str, Sequence[str]]) -> None:
    try:
        rows = recorded_rows(groups, results)
    except ValueError as error:
        rows = []
        record.setdefault("error", "a recorded row could not be read: %s" % error)
    (out / "raw.json").write_text(json.dumps({"record": record, "results": results}, indent=1,
                                             sort_keys=True))
    gate = record["gate"]
    if "error" in record:
        status = "The run stopped: %s. These numbers are not acceptance evidence." % record["error"]
    elif gate == "skipped":
        status = "Quiet-machine gate: skipped; these numbers are not acceptance evidence."
    else:
        status = "Quiet-machine gate: %s." % ("passed" if gate.get("passed") else
                                              "FAILED; these numbers are not acceptance evidence")
    (out / "results.md").write_text(report.markdown(verdicts, rows, status))


def parse_args(argv: Sequence[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--bench", required=True)
    parser.add_argument("--cases", required=True, help="regular expression over case names")
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--repetitions", type=int, default=15)
    parser.add_argument("--warmup-seconds", type=float, default=1.0)
    parser.add_argument("--record", type=Path,
                        help="JSON object merged into the record, such as the compiler, the peer "
                        "pins and switches and each peer's sleep primitive")
    parser.add_argument("--list", action="store_true",
                        help="print the selected cases by comparison group and exit")
    parser.add_argument("--no-gate", action="store_true",
                        help="skip the quiet-machine gate; the results say so")
    args = parser.parse_args(argv)
    if args.repetitions < 1:
        parser.error("--repetitions must be at least 1")
    return args


def grouped(bench: str, pattern: str) -> dict[str, list[str]]:
    groups: dict[str, list[str]] = collections.defaultdict(list)
    for case in list_cases(bench, pattern):
        if case != CALIBRATION_CASE:
            groups[report.group_key(case)].append(case)
    return groups


def start_gate(bench: str, gate: dict) -> bool:
    """The checks before the run; returns whether it may start."""
    gate["load_per_core_before"] = load_per_core()
    if gate["load_per_core_before"] > MAX_LOAD_PER_CORE:
        return False
    gate["calibration_before_ns"] = calibration_median(bench)
    return True


COOL_DOWN_LIMIT_SECONDS = 600
COOL_DOWN_STEP_SECONDS = 10


def load_per_core() -> float:
    return os.getloadavg()[0] / (os.cpu_count() or 1)


def cool_down(sleep: Callable[[float], None] = time.sleep,
              load: Callable[[], float] = load_per_core) -> float:
    """Waits, up to a bound, for the one-minute load average to decay below the limit after the
    run's own load; the load average lags the threads that raised it by about a minute. Returns
    the seconds waited."""
    waited = 0.0
    while load() > MAX_LOAD_PER_CORE and waited < COOL_DOWN_LIMIT_SECONDS:
        sleep(COOL_DOWN_STEP_SECONDS)
        waited += COOL_DOWN_STEP_SECONDS
    return waited


def refuse_start(bench: str, gate: dict | None) -> int:
    """The exit status that stops the run before it starts, or 0 to start it."""
    try:
        if gate is not None and not start_gate(bench, gate):
            print("rejected before the run: %s" % gate, file=sys.stderr)
            return 2
    except CaseFailed as error:
        print("the calibration case failed before the run: %s" % error, file=sys.stderr)
        return 2
    return 0


def finish_gate(bench: str, gate: dict, runner: Runner = run_process,
                sleep: Callable[[float], None] = time.sleep,
                load: Callable[[], float] = load_per_core) -> bool:
    """The checks after the run, after the load has decayed; returns whether the gate passed."""
    gate["cool_down_seconds"] = cool_down(sleep, load)
    gate["calibration_after_ns"] = calibration_median(bench, runner)
    gate["load_per_core_after"] = load()
    gate["calibration_drift"] = abs(gate["calibration_after_ns"] - gate["calibration_before_ns"]) \
        / gate["calibration_before_ns"]
    gate["passed"] = not gate.get("busy_windows") and \
        gate["calibration_drift"] <= MAX_CALIBRATION_DRIFT and \
        gate["load_per_core_after"] <= MAX_LOAD_PER_CORE
    return gate["passed"]


def resolve(path: str) -> str:
    """A path given on the command line, against the caller's directory under `bazel run`."""
    base = os.environ.get("BUILD_WORKING_DIRECTORY")
    return os.path.join(base, path) if base else path


def stop_on_terminate(signum, frame) -> None:
    raise CaseFailed("the driver was stopped by signal %d" % signum)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    # A stopped run, such as one at a time limit, still writes what it collected.
    signal.signal(signal.SIGTERM, stop_on_terminate)
    args.bench = resolve(args.bench)
    groups = grouped(args.bench, args.cases)
    if args.list:
        for group, cases in groups.items():
            print("%s: %d cases" % (group, len(cases)))
        print("%d groups, %d cases" % (len(groups), sum(len(c) for c in groups.values())))
        return 0
    out = Path(resolve(args.out))
    out.mkdir(parents=True, exist_ok=True)

    gate: dict | None = None if args.no_gate else {}
    record = {"platform": platform_record(), "gate": "skipped" if gate is None else gate}
    if args.record:
        record.update(json.loads(Path(resolve(args.record)).read_text()))
    refused = refuse_start(args.bench, gate)
    if refused:
        return refused

    results: dict[str, list[dict]] = collections.defaultdict(list)
    verdicts: list = []
    status = 0
    try:
        collect(args.bench, interleaved(groups, args.repetitions), args.warmup_seconds, results,
                gate)
        verdicts = judge(args.bench, groups, args.repetitions, args.warmup_seconds, results, gate)
        verdicts += report.scaling(scaling_medians(results), performance_cores(record["platform"]))
        if gate is not None:
            status = 0 if finish_gate(args.bench, gate) else 3
    except (CaseFailed, ValueError) as error:
        record["error"] = str(error)
        status = getattr(error, "status", 4)
    finally:
        write(out, record, results, verdicts, groups)
    return status


if __name__ == "__main__":
    sys.exit(main())
