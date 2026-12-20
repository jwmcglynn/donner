"""Statistics and acceptance rules for the scheduler peer benchmark.

`run_peer_bench.py` collects one value per process for every case; this module reduces them to
medians and median absolute deviations and applies the acceptance rules of the task scheduler
design's peer benchmarks:

- Against the best available peer at 8 participating threads (the std::thread baseline and
  Donner's other forms excluded): W1, W2 at grains 1 and 16 and W3 with cutoff 0 within
  5 percent; W2 at larger and automatic grains, W3 with cutoff 12 and the tree walks, and W4
  within 10 percent; W5's p50 within 10 percent and its p99 within 25 percent, and its idle CPU
  no higher than the best peer's plus 1 percent of one core; W8 with an adopted waiter within
  3 percent. Rates pass when Donner's rate times the margin reaches the best peer's, which is
  the same test as on the inverse times.
- W6 against the plain serial loop: within 2 percent with zero workers or threading compiled out,
  and within 10 percent at one worker.
- W7: Donner's scaling efficiency at 8 threads (its own 1-thread value over its 8-thread value,
  divided by 8; W8 against the serial walk) within 10 points of the best peer's. On Apple
  silicon a count above the performance cores is reported but not gated.
- The confirmation rule: a miss smaller than the larger of the two median absolute deviations is
  rerun once with as many repetitions again, and the pooled values decide.
"""

from __future__ import annotations

import dataclasses
import re
import statistics
from typing import Iterable, Mapping, Sequence

CASE_NAME = re.compile(
    r"^(?P<workload>W\d+_[a-z_]+)/(?P<peer>[a-z_]+)(?:/threads:(?P<threads>\d+))?(?P<rest>/.*)?$")

# The peers whose medians can be the best available peer.
COMPARED_PEERS = frozenset({"taskflow", "enkits", "filament", "libfork", "onetbb"})
DONNER = "donner"

# The Donner form a workload is judged by, where it is not the adopted form: W5's external wake
# needs a submitter that does not run tasks.
DONNER_FORMS = {"W5_external_wake": "donner_non_worker"}


def donner_form(workload: str) -> str:
    return DONNER_FORMS.get(workload, DONNER)
GATED_THREADS = 8

# Peers that are not built, the reason, and the workloads they would have taken part in.
UNAVAILABLE = {
    "onetbb": ("its runtime library uses try and catch without a guard, and the repository builds "
               "without exceptions", "W1 to W5, W7 and W8"),
}

# Beside a peer's number, keyed by (workload prefix, peer), where its form differs from Donner's.
NOTES = {
    ("W1_spawn_join", "enkits"): "one task set of size K, partitioned into ranges",
    ("W4_uneven_task_set", "enkits"): "one partitioned task set",
    ("W4_uneven_task_set", "filament"): "waves of 4,096 children",
}

# Peers whose W1 form is one partitioned task set rather than one task per item; W1's acceptance
# excludes them, and the comparison with every peer is reported beside it.
PARTITIONED_W1_PEERS = frozenset({"enkits"})

# W7's scaling subset: workload, parameters, and whether the reference is the serial case (else
# the peer itself at one thread).
SCALING = (
    ("W2_parallel_for", "/body_ns:25/grain:256", False),
    ("W3_fib", "/cutoff:12", False),
    ("W8_style", "/elements:5137/body_ns:5000", True),
)


@dataclasses.dataclass(frozen=True)
class Case:
    workload: str
    peer: str
    threads: int
    rest: str

    @property
    def group(self) -> str:
        return "%s/*/threads:%d%s" % (self.workload, self.threads, self.rest)


def parse(name: str) -> Case | None:
    """The parts of a case name, or None for a line that is not one."""
    match = CASE_NAME.match(name.removesuffix("/real_time"))
    if not match:
        return None
    return Case(match["workload"], match["peer"], int(match["threads"] or 1), match["rest"] or "")


def group_key(name: str) -> str:
    case = parse(name)
    if case is None:
        raise ValueError("unrecognized case name: " + name)
    return case.group


def peer_of(name: str) -> str:
    case = parse(name)
    if case is None:
        raise ValueError("unrecognized case name: " + name)
    return case.peer


@dataclasses.dataclass(frozen=True)
class Summary:
    median: float
    mad: float
    minimum: float
    maximum: float
    count: int


def summarize(values: Sequence[float]) -> Summary:
    """Median, median absolute deviation, minimum and maximum of `values`."""
    if not values:
        raise ValueError("no repetitions")
    median = statistics.median(values)
    mad = statistics.median(abs(v - median) for v in values)
    return Summary(median, mad, min(values), max(values), len(values))


@dataclasses.dataclass(frozen=True)
class Metric:
    counter: str  # A user counter of the JSON entry, or "real_time".
    lower_is_better: bool


TIME = Metric("real_time", True)
P99 = Metric("p99_ns", True)
IDLE = Metric("idle_cpu_percent_of_core", True)


def metric_for(workload: str) -> Metric:
    """The metric each workload is judged by."""
    if workload.startswith(("W2_", "W4_")):
        return Metric("items_per_second", lower_is_better=False)
    if workload == "W1_spawn_join":
        return Metric("ns_per_task", True)
    if workload.startswith("W1_join"):
        return Metric("ns_per_join", True)
    if workload.startswith("W3_fib"):
        return Metric("ns_per_fork", True)
    if workload.startswith("W3_tree"):
        return Metric("ns_per_node", True)
    if workload.startswith("W5_"):
        return Metric("p50_ns", True)
    return TIME


def case_value(entry: Mapping[str, object], metric: Metric) -> float:
    """The metric's value in one JSON entry, with times in nanoseconds.

    The per-unit counters (`ns_per_*`) are inverted rate counters, which Google Benchmark writes
    in seconds per unit.
    """
    value = entry.get(metric.counter)
    if not isinstance(value, (int, float)):
        raise ValueError("%s has no %s" % (entry.get("name"), metric.counter))
    if metric.counter == "real_time" and entry.get("time_unit") != "ns":
        raise ValueError("%s reports real_time in %s" % (entry.get("name"), entry.get("time_unit")))
    return float(value) * (1e9 if metric.counter.startswith("ns_per_") else 1.0)


def threshold_for(group: str) -> float | None:
    """Donner's margin over the best peer for a peer comparison, or None when not gated."""
    workload, _, rest = group.partition("/*/")
    threads = re.match(r"threads:(\d+)", rest)
    if threads is None or int(threads[1]) != GATED_THREADS:
        return None
    if workload.startswith("W1_"):
        return 0.05
    if workload == "W2_parallel_for":
        return 0.05 if re.search(r"/grain:(1|16)$", rest) else 0.10
    if workload == "W3_fib":
        return 0.05 if rest.endswith("/cutoff:0") else 0.10
    if workload == "W3_tree" or workload.startswith("W4_") or workload.startswith("W5_"):
        return 0.10
    if workload == "W8_style":
        return 0.03
    return None


@dataclasses.dataclass(frozen=True)
class Verdict:
    rule: str
    group: str
    donner: float
    reference: str  # The best peer, or the serial reference.
    reference_value: float
    limit: str
    meets: bool
    needs_confirmation: bool
    note: str = ""
    gated: bool = True


def _peers(summaries: Mapping[str, Summary], exclude: Iterable[str] = ()) -> dict:
    excluded = set(exclude)
    return {p: s for p, s in summaries.items() if p in COMPARED_PEERS and p not in excluded}


def relative(rule: str, group: str, summaries: Mapping[str, Summary], metric: Metric,
             threshold: float, exclude: Iterable[str] = (), confirmed: bool = False,
             workload: str = "") -> Verdict | None:
    """Donner within `threshold` of the best peer for `metric`."""
    peers = _peers(summaries, exclude)
    form = donner_form(workload)
    if form not in summaries or not peers:
        return None
    pick = min if metric.lower_is_better else max
    best_peer = pick(peers, key=lambda p: peers[p].median)
    best, donner = peers[best_peer], summaries[form]
    if metric.lower_is_better:
        miss = donner.median - best.median * (1 + threshold)
    else:
        miss = best.median - donner.median * (1 + threshold)
    meets = miss <= 0
    confirm = not meets and not confirmed and miss < max(donner.mad, best.mad)
    return Verdict(rule, group, donner.median, best_peer, best.median,
                   "within %d%%" % round(threshold * 100), meets, confirm,
                   NOTES.get((workload, best_peer), ""))


def reported_only(verdict: Verdict | None) -> Verdict | None:
    """A verdict shown beside the gated ones without deciding acceptance or a rerun."""
    if verdict is None:
        return None
    return dataclasses.replace(verdict, needs_confirmation=False, gated=False)


def idle_cpu(group: str, summaries: Mapping[str, Summary], confirmed: bool = False):
    """W5: Donner's idle CPU no higher than the best peer's plus 1 percent of one core."""
    peers = _peers(summaries)
    form = donner_form("W5_external_wake")
    if form not in summaries or not peers:
        return None
    best_peer = min(peers, key=lambda p: peers[p].median)
    best, donner = peers[best_peer], summaries[form]
    miss = donner.median - (best.median + 1.0)
    meets = miss <= 0
    confirm = not meets and not confirmed and miss < max(donner.mad, best.mad)
    return Verdict("W5 idle CPU", group, donner.median, best_peer, best.median,
                   "at most +1% of a core", meets, confirm)


def against_serial(group: str, summaries: Mapping[str, Summary], confirmed: bool = False):
    """W6: inline modes within 2 percent and one worker within 10 percent of serial."""
    serial = summaries.get("serial")
    verdicts = []
    for form, threshold in (("donner_zero_workers", 0.02), ("donner_compiled_out", 0.02),
                            ("donner_one_worker", 0.10)):
        if serial is None or form not in summaries:
            continue
        donner = summaries[form]
        miss = donner.median - serial.median * (1 + threshold)
        meets = miss <= 0
        confirm = not meets and not confirmed and miss < max(donner.mad, serial.mad)
        verdicts.append(Verdict("W6 " + form, group, donner.median, "serial", serial.median,
                                "within %d%%" % round(threshold * 100), meets, confirm))
    return verdicts


def efficiency(time_at_one: float, time_at_n: float, threads: int) -> float:
    """Speedup over the 1-thread (or serial) time divided by the participating thread count."""
    return time_at_one / time_at_n / threads


def _efficiencies(medians: Mapping[tuple[str, str, int], float], key: str, rate: bool,
                  use_serial: bool) -> dict[str, float]:
    """Each peer's scaling efficiency at 8 threads for one scaling case."""
    found = {}
    for (k, peer, threads), value in medians.items():
        base = medians.get((key, "serial" if use_serial else peer, 1))
        if k != key or threads != GATED_THREADS or base is None:
            continue
        t1, tn = (1 / base, 1 / value) if rate else (base, value)
        found[peer] = efficiency(t1, tn, GATED_THREADS)
    return found


def scaling(medians: Mapping[tuple[str, str, int], float], perf_cores: int | None = None):
    """W7 verdicts from medians keyed by (workload and parameters, peer, threads).

    Rates (W2) are turned into times by inversion. On machines with fewer than 8 performance
    cores the verdict is reported as not gated. W7 has no confirmation rerun: its efficiencies
    come from medians the other rules have already settled.
    """
    gated = perf_cores is None or perf_cores >= GATED_THREADS
    verdicts = []
    for workload, params, use_serial in SCALING:
        key = workload + params
        efficiencies = _efficiencies(medians, key, workload.startswith("W2_"), use_serial)
        peers = {p: e for p, e in efficiencies.items() if p in COMPARED_PEERS}
        if DONNER not in efficiencies or not peers:
            continue
        best_peer = max(peers, key=peers.get)
        meets = efficiencies[DONNER] >= peers[best_peer] - 0.10
        verdicts.append(Verdict("W7 scaling efficiency", key + "/threads:8",
                                efficiencies[DONNER], best_peer, peers[best_peer],
                                "within 10 points", meets, False, gated=gated))
    return verdicts


def verdict_text(v: Verdict) -> str:
    if not v.gated:
        return "not gated (%s)" % ("met" if v.meets else "missed")
    return "met" if v.meets else ("confirm" if v.needs_confirmation else "missed")


def markdown(verdicts: Iterable[Verdict], recorded: Iterable[tuple[str, Summary]],
             status: str) -> str:
    """The results: the gate status, the verdicts with each note beside its number, the rows
    outside the comparison, and the unavailable peers."""
    lines = [status, "",
             "| Rule | Case | Donner | Reference | Reference value | Limit | Verdict |",
             "|---|---|---:|---|---:|---|---|"]
    for v in verdicts:
        verdict = verdict_text(v)
        reference = v.reference + (" (%s)" % v.note if v.note else "")
        lines.append("| %s | %s | %.4g | %s | %.4g | %s | %s |" % (
            v.rule, v.group, v.donner, reference, v.reference_value, v.limit, verdict))
    lines += ["", "Recorded outside the comparison:", "", "| Case | Median | MAD | Min | Max |",
              "|---|---:|---:|---:|---:|"]
    for name, s in recorded:
        lines.append("| %s | %.4g | %.2g | %.4g | %.4g |" % (name, s.median, s.mad, s.minimum,
                                                            s.maximum))
    lines += ["", "Unavailable peers:", ""]
    for peer, (reason, workloads) in sorted(UNAVAILABLE.items()):
        lines.append("- %s: %s; it would have taken part in %s." % (peer, reason, workloads))
    return "\n".join(lines) + "\n"
