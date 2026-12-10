"""Collect declared browser outputs from the hosted Editor Wasm Bazel invocation."""

import argparse
from collections import defaultdict
import json
import os
from pathlib import Path
import re
import shutil
from zipfile import ZipFile

from verify_unified_tests import (
    HOSTED_EDITOR_BROWSER_NAMES,
    _BAZEL_RUN_DIR_RE,
    declared_test_output,
    editor_browser_cases,
)

PACKAGE = "//donner/editor/wasm/tests:"
HOSTED = {PACKAGE + "hosted_" + name for name in HOSTED_EDITOR_BROWSER_NAMES}
QUARANTINE = PACKAGE + "hosted_firefox_quarantine_report"
RESIDENCY = {PACKAGE + "hosted_chromium_editor_startup_test", PACKAGE + "hosted_firefox_editor_compatibility_test"}
BUDGETS = {"//donner/svg/renderer/wasm:hosted_wasm_size_tests_report",
           "//donner/editor/wasm:hosted_wasm_geode_package_size_tests_report"}
SUMMARY_LINE_RE = re.compile(r"^(renderer|editor(?:-asyncify)?)-payload-budget ")
_SHARD_RUN_COUNTS_RE = re.compile(
    r"(?:shard_(?P<shard>[1-9]\d*)_of_(?P<shards>[1-9]\d*)"
    r"(?:_run_(?P<srun>[1-9]\d*)_of_(?P<sruns>[1-9]\d*))?"
    r"|run_(?P<run>[1-9]\d*)_of_(?P<runs>[1-9]\d*))\Z"
)


def _positive_int(mapping, key, default=1):
    value = mapping.get(key, default)
    if type(value) is not int or value < 1:
        raise ValueError(f"Invalid {key} in Bazel BEP event: {value!r}")
    return value


def declared_file(uri, root, label, suffix):
    return declared_test_output(uri, root, label, suffix, error_kind="Bazel output")


def _extract_run_dir(path, label):
    package, name = label[2:].split(":", 1)
    package_parts = tuple(part for part in package.split("/") if part)
    prefix = ("testlogs", *package_parts, name)
    parts = path.parts
    for index in range(len(parts) - len(prefix)):
        if parts[index:index + len(prefix)] == prefix:
            after = parts[index + len(prefix):]
            if after and _BAZEL_RUN_DIR_RE.fullmatch(after[0]):
                return after[0]
            break
    return None


def _run_subdir_name(path, label, run, shard):
    return _extract_run_dir(path, label) or f"run_{run}_shard_{shard}"


def _sample_declared_path(outputs, root, label):
    if "test.log" in outputs:
        return declared_file(outputs["test.log"], root, label, ("test.log",))
    archive = outputs.get("test.outputs__outputs.zip") or outputs.get("test.outputs/outputs.zip")
    if archive:
        return declared_file(archive, root, label, ("test.outputs", "outputs.zip"))
    return None


def _declared_grid_counts(shards, root, label):
    """Return (expected_runs, expected_shards) implied by declared shard/run directory names."""
    expected = None
    for (_run, _shard), (_attempt, _status, outputs) in sorted(shards.items()):
        sample = _sample_declared_path(outputs, root, label)
        run_dir = _extract_run_dir(sample, label) if sample else None
        if not run_dir:
            continue
        match = _SHARD_RUN_COUNTS_RE.fullmatch(run_dir)
        if match is None:
            continue
        counts = (int(match.group("sruns") or match.group("runs") or 1), int(match.group("shards") or 1))
        if expected is not None and expected != counts:
            raise ValueError(f"Conflicting shard/run layout for {label}: {expected} vs {counts}")
        expected = counts
    return expected


def _check_expected_grid(label, shards, runs, shard_count):
    expected = {(r, s) for r in range(1, runs + 1) for s in range(1, shard_count + 1)}
    if set(shards) != expected:
        raise ValueError(f"Incomplete shards/runs for {label}: expected {runs} runs of {shard_count} shards")


def _verify_completeness(label, shards, summary, root):
    if summary is not None:
        if summary.get("overallStatus") != "PASSED":
            raise ValueError(f"Hosted browser target did not pass: {label}")
        _check_expected_grid(label, shards, _positive_int(summary, "runCount"),
                             _positive_int(summary, "shardCount", default=1))
    declared = _declared_grid_counts(shards, root, label)
    if declared is not None:
        _check_expected_grid(label, shards, declared[0], declared[1])


def test_results(stream):
    for line in stream:
        event = json.loads(line)
        result = event.get("testResult")
        if result is not None:
            result_id = event["id"]["testResult"]
            outputs = {item["name"]: item["uri"] for item in result.get("testActionOutput", []) if "uri" in item}
            yield (
                result_id["label"],
                (_positive_int(result_id, "run"), _positive_int(result_id, "shard")),
                _positive_int(result_id, "attempt"),
                result.get("status"),
                outputs,
            )


def report_budget(outputs, root, label):
    log = declared_file(outputs["test.log"], root, label, ("test.log",))
    for row in log.read_text(errors="replace").splitlines():
        if SUMMARY_LINE_RE.match(row):
            print(row)


def stage_archive(uri, root, label, directory, require_accounting):
    archive = declared_file(uri, root, label, ("test.outputs", "outputs.zip"))
    shutil.copyfile(archive, directory / "outputs.zip")
    with ZipFile(archive) as contents:
        if require_accounting and not any(name.endswith("/gpu-residency-accounting.json") for name in contents.namelist()):
            raise ValueError(f"Missing GPU residency accounting for {label}")
        if label == QUARANTINE:
            report = contents.getinfo("quarantine-report.json")
            if report.file_size > 16 * 1024 * 1024:
                raise ValueError("Oversized quarantine report")
            (directory / "quarantine-report.json").write_bytes(contents.read(report))


def stage_browser(label, status, outputs, root, destination, complete):
    stage_browser_shards(label, {(1, 1): (1, status, outputs)}, root, destination, complete)


def _shard_destination(base_dir, label, run, shard, outputs, archive, root):
    sample = None
    if "test.log" in outputs:
        sample = declared_file(outputs["test.log"], root, label, ("test.log",))
    elif archive:
        sample = declared_file(archive, root, label, ("test.outputs", "outputs.zip"))
    subdir = _run_subdir_name(sample, label, run, shard) if sample else f"run_{run}_shard_{shard}"
    directory = base_dir / subdir
    directory.mkdir(parents=True, exist_ok=True)
    return directory


def _stage_one_shard(label, status, outputs, root, directory, complete):
    if not complete and status != "PASSED" and "test.log" in outputs:
        shutil.copyfile(declared_file(outputs["test.log"], root, label, ("test.log",)), directory / "test.log")
    # Bazel names the output with double underscores in BEP and a slash on disk.
    archive = outputs.get("test.outputs__outputs.zip") or outputs.get("test.outputs/outputs.zip")
    if archive:
        stage_archive(archive, root, label, directory, complete and label in RESIDENCY)
    elif (complete and label in RESIDENCY) or label == QUARANTINE:
        raise ValueError(f"Missing declared browser output archive for {label}")
    if not complete or label == QUARANTINE:
        return 0
    if status != "PASSED":
        raise ValueError(f"Hosted browser target did not pass: {label}")
    log = declared_file(outputs["test.log"], root, label, ("test.log",))
    return editor_browser_cases(log)


def stage_browser_shards(label, shards, root, destination, complete, summary=None):
    declared = _declared_grid_counts(shards, root, label)
    if label == QUARANTINE and (len(shards) > 1 or (declared is not None and declared != (1, 1))):
        raise ValueError(
            f"Unsupported sharded/multi-run layout for {label}: {len(shards)} shards/runs"
        )
    if complete and label != QUARANTINE:
        _verify_completeness(label, shards, summary, root)
    name = "firefox-quarantine-report" if label == QUARANTINE else label.split(":")[1].removeprefix("hosted_")
    base_dir = destination / name
    base_dir.mkdir(parents=True, exist_ok=True)
    total_cases = 0
    sharded = len(shards) > 1
    for (run, shard), (_attempt, status, outputs) in sorted(shards.items()):
        archive = outputs.get("test.outputs__outputs.zip") or outputs.get("test.outputs/outputs.zip")
        directory = _shard_destination(base_dir, label, run, shard, outputs, archive, root) if sharded else base_dir
        total_cases += _stage_one_shard(label, status, outputs, root, directory, complete)
    if complete and label != QUARANTINE:
        print(f"{label}: {total_cases} editor browser cases passed")
        (base_dir / "case-count.txt").write_text(f"{total_cases}\n")


def selected_browsers(value):
    labels = value.split()
    selected = set(labels)
    if not labels or len(labels) != len(selected) or not selected <= HOSTED:
        raise ValueError("Invalid hosted Editor Wasm browser selection")
    return selected


def _record_result(event, root, selected, subset, seen_attempts, by_label):
    result_id = event["id"]["testResult"]
    label = result_id["label"]
    outputs = {item["name"]: item["uri"] for item in event["testResult"].get("testActionOutput", []) if "uri" in item}
    if label in BUDGETS:
        report_budget(outputs, root, label)
    if subset is not None and label in HOSTED - selected:
        raise ValueError(f"Unexpected hosted browser result: {label}")
    if label not in selected:
        return
    run_shard = (_positive_int(result_id, "run"), _positive_int(result_id, "shard"))
    attempt = _positive_int(result_id, "attempt")
    attempt_key = (label, run_shard, attempt)
    if attempt_key in seen_attempts:
        raise ValueError(f"Repeated hosted browser result: {label}")
    seen_attempts.add(attempt_key)
    prev = by_label[label].get(run_shard)
    if prev is None or attempt >= prev[0]:
        by_label[label][run_shard] = (attempt, event["testResult"].get("status"), outputs)


def _collect_selected_results(stream, root, selected, subset):
    seen_attempts = set()
    by_label = defaultdict(dict)
    summaries = {}
    for line in stream:
        event = json.loads(line)
        if "testSummary" in event:
            label = event["id"]["testSummary"]["label"]
            if label in selected:
                summaries[label] = event["testSummary"]
        if event.get("testResult") is not None:
            _record_result(event, root, selected, subset, seen_attempts, by_label)
    return by_label, summaries


def stage(stream, root, destination, *, quarantine=False, complete=True, subset=None):
    selected = {QUARANTINE} if quarantine else (subset or HOSTED)
    by_label, summaries = _collect_selected_results(stream, root, selected, subset)
    for label in sorted(by_label):
        stage_browser_shards(label, by_label[label], root, destination, complete, summaries.get(label))
    if (complete or quarantine) and set(by_label) != selected:
        raise ValueError(f"Missing hosted browser evidence: {sorted(selected - set(by_label))}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bep", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--quarantine", action="store_true")
    parser.add_argument("--partial", action="store_true")
    args = parser.parse_args()
    selected = os.environ.get("HOSTED_EDITOR_BROWSER_TARGETS")
    subset = selected_browsers(selected) if selected else None
    if args.quarantine or not args.partial or args.bep.exists():
        with args.bep.open(encoding="utf-8") as events:
            stage(events, Path("bazel-out").resolve(strict=True), args.destination,
                  quarantine=args.quarantine, complete=not args.partial, subset=subset)
