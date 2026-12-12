#!/usr/bin/env python3
"""Runs one Fuzz workflow phase and fails unless every test result came from this run.

A fuzz soak is time-bounded mutation: its result covers only what that run explored. A result
replayed from Bazel's local action cache, disk cache or remote cache did no fuzzing, yet Bazel
prints it as `(cached) PASSED` and the phase still succeeds. The fuzz lane configs in .bazelrc
disable test result caching. This lane also reads the phase's Build Event Protocol file and fails
when any test result was served from a cache, or when no test ran at all, so a lane that loses
that setting fails the workflow instead of passing on earlier results.

Usage: tools/ci/fuzz_lane.py LANE PATTERN...
  Runs `bazelisk test --config=LANE -- PATTERN...` from the repository root, then checks its
  results.
"""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

FAILURE_FILENAME = "fuzz-phase-failures.txt"
ARTIFACTS_DIRNAME = "fuzz-phase-artifacts"
_TEST_ATTEMPT_RE = re.compile(r"^attempt_[^/]+\.(?:log|xml)$")


def _deferred_failure_file():
    """Path where deferred phase failures are recorded, or None when failures are immediate."""
    explicit = os.environ.get("FUZZ_FAILURE_FILE")
    if explicit:
        return Path(explicit)
    if os.environ.get("FUZZ_DEFER_FAILURES") == "1":
        runner_temp = os.environ.get("RUNNER_TEMP")
        if runner_temp:
            return Path(runner_temp) / FAILURE_FILENAME
    return None


def _deferred_artifacts_root(deferred_file):
    explicit = os.environ.get("FUZZ_ARTIFACTS_DIR")
    if explicit:
        return Path(explicit)
    return deferred_file.parent / ARTIFACTS_DIRNAME


def _is_retained_testlog_file(rel_parts):
    """Matches the same test log and undeclared output files as upload-bazel-test-artifacts."""
    name = rel_parts[-1]
    if name in ("test.log", "test.xml"):
        return True
    if "test.outputs" in rel_parts[:-1]:
        return True
    if "test_attempts" in rel_parts[:-1]:
        idx = rel_parts.index("test_attempts")
        tail = rel_parts[idx + 1:]
        if len(tail) == 1 and _TEST_ATTEMPT_RE.match(tail[0]):
            return True
        if len(tail) >= 2 and tail[0].startswith("attempt_") and tail[0].endswith(".outputs"):
            return True
    return False


def _sanitize_phase_name(lane):
    sanitized = re.sub(r"[^A-Za-z0-9_.-]+", "_", lane).strip("._")
    return sanitized or "phase"


def _snapshot_failed_testlogs(testlogs_dir, destination_dir):
    """Copies test logs and undeclared outputs so later phases cannot overwrite them."""
    if not testlogs_dir.exists():
        return
    resolved_root = testlogs_dir.resolve()
    if not resolved_root.is_dir():
        return
    seen_dirs = set()
    for current, dirnames, filenames in os.walk(resolved_root, followlinks=True):
        current_path = Path(current)
        try:
            stat = current_path.stat()
        except OSError:
            dirnames[:] = []
            continue
        key = (stat.st_dev, stat.st_ino)
        if key in seen_dirs:
            dirnames[:] = []
            continue
        seen_dirs.add(key)
        rel_dir = current_path.relative_to(resolved_root)
        for filename in filenames:
            rel_path = rel_dir / filename
            if not _is_retained_testlog_file(rel_path.parts):
                continue
            src = current_path / filename
            if not src.is_file():
                continue
            dest = destination_dir / rel_path
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dest)


def _record_deferred_failure(path, lane, detail, root):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a", encoding="utf-8") as handle:
        handle.write("%s: %s\n" % (lane, detail))
    testlogs_override = os.environ.get("FUZZ_TESTLOGS_DIR")
    testlogs_dir = Path(testlogs_override) if testlogs_override else root / "bazel-testlogs"
    phase_dir = _deferred_artifacts_root(path) / _sanitize_phase_name(lane)
    _snapshot_failed_testlogs(testlogs_dir, phase_dir)


def test_results(lines):
    """(label, cached) for every testResult event in Build Event Protocol JSON lines."""
    results = []
    for number, line in enumerate(lines, 1):
        if not line.strip():
            continue
        try:
            event = json.loads(line)
        except json.JSONDecodeError as error:
            raise ValueError("line %d is not a build event: %s" % (number, error)) from None
        result_id = event.get("id", {}).get("testResult")
        if result_id is None:
            continue
        result = event.get("testResult", {})
        cached = bool(result.get("cachedLocally") or
                      result.get("executionInfo", {}).get("cachedRemotely"))
        results.append((result_id.get("label", "<unknown>"), cached))
    return results


def problems(lines):
    """The ways a phase's build events fail to show that every test executed in this run."""
    results = test_results(lines)
    if not results:
        return ["the phase reported no test results, so no soak ran"]
    return ["%s was served from a cache instead of executing" % label
            for label in sorted({label for label, cached in results if cached})]


def main(argv):
    if len(argv) < 2 or argv[0].startswith("-") or any(
            argument.startswith("--") for argument in argv[1:]):
        print(__doc__.strip().split("\n\n")[-1], file=sys.stderr)
        return 2
    lane, patterns = argv[0], argv[1:]
    root = Path(__file__).resolve().parents[2]
    deferred_file = _deferred_failure_file()
    with tempfile.TemporaryDirectory(prefix="fuzz-lane-") as directory:
        events = Path(directory) / "build_events.json"
        command = ["bazelisk", "test", "--config=" + lane,
                   "--build_event_json_file=" + str(events), "--", *patterns]
        status = subprocess.run(command, cwd=root, check=False).returncode
        if status != 0:
            if deferred_file is not None:
                detail = "bazelisk exited %d" % status
                print("::error::%s: %s (deferred so remaining phases run)" % (lane, detail))
                _record_deferred_failure(deferred_file, lane, detail, root)
                return 0
            return status
        try:
            found = problems(events.read_text(encoding="utf-8").splitlines())
        except (OSError, ValueError) as error:
            found = ["cannot read the phase's build events: %s" % error]
    for problem in found:
        print("::error::%s: %s" % (lane, problem))
    if found:
        print("A fuzz soak result must come from this run; check that the %s config in .bazelrc "
              "keeps --nocache_test_results." % lane, file=sys.stderr)
        if deferred_file is not None:
            _record_deferred_failure(deferred_file, lane, "; ".join(found), root)
            return 0
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
