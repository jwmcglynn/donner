"""Collect sanitizer CI failure diagnostics from BEP, test logs, and runfiles."""

import argparse
from dataclasses import dataclass, field
import json
import os
from pathlib import Path
import re
import shutil
import sys
from urllib.parse import unquote, urlsplit


EXIT_127_MARKERS = (
    re.compile(r"\bexit(?:ed with)? (?:code|status) 127\b", re.IGNORECASE),
    re.compile(r"\breturn code 127\b", re.IGNORECASE),
    re.compile(r"error while loading shared libraries", re.IGNORECASE),
    re.compile(r"Unable to locate transitioned executable runfile"),
)

MAX_SOLIB_ENTRIES = 64


@dataclass
class TestAttempt:
    """One non-passing testResult event from a Bazel BEP stream."""

    label: str
    status: str
    run: int = 1
    shard: int = 1
    attempt: int = 1
    duration_ms: str = ""
    status_details: str = ""
    strategy: str = ""
    cached: bool = False
    outputs: list[tuple[str, str]] = field(default_factory=list)


@dataclass
class PhaseReport:
    """Parsed BEP summary for one sanitizer test phase."""

    phase: str
    bep_path: Path
    malformed_lines: int = 0
    finished_exit_code: str | None = None
    failed_attempts: list[TestAttempt] = field(default_factory=list)
    failed_summaries: dict[str, str] = field(default_factory=dict)
    build_failures: list[str] = field(default_factory=list)


def _uri_to_local_path(uri):
    if not uri:
        return None
    parsed = urlsplit(uri)
    if parsed.scheme != "file" or parsed.netloc:
        return None
    return Path(unquote(parsed.path))


def _label_parts(label):
    stripped = label.lstrip("@/")
    if ":" not in stripped:
        return "", stripped
    pkg, name = stripped.split(":", 1)
    return pkg, name


def _parse_test_result(event):
    result_id = event["id"]["testResult"]
    body = event["testResult"]
    status = body.get("status", "UNKNOWN")
    if status == "PASSED":
        return None
    execution = body.get("executionInfo", {})
    cached = bool(body.get("cachedLocally") or execution.get("cachedRemotely"))
    outputs = [
        (entry.get("name", ""), entry.get("uri", ""))
        for entry in body.get("testActionOutput", [])
    ]
    duration = body.get("testAttemptDurationMillis") or body.get("testAttemptDuration") or ""
    return TestAttempt(
        label=result_id.get("label", "<unknown>"),
        status=status,
        run=int(result_id.get("run", 1)),
        shard=int(result_id.get("shard", 1)),
        attempt=int(result_id.get("attempt", 1)),
        duration_ms=str(duration),
        status_details=body.get("statusDetails", ""),
        strategy=execution.get("strategy", ""),
        cached=cached,
        outputs=outputs,
    )


def _record_event(report, event):
    event_id = event.get("id", {})
    if "testResult" in event_id and "testResult" in event:
        attempt = _parse_test_result(event)
        if attempt is not None:
            report.failed_attempts.append(attempt)
        return
    if "testSummary" in event_id and "testSummary" in event:
        status = event["testSummary"].get("overallStatus", "UNKNOWN")
        if status != "PASSED":
            report.failed_summaries[event_id["testSummary"].get("label", "<unknown>")] = status
        return
    if "targetCompleted" in event_id and "completed" in event:
        if not event["completed"].get("success", False):
            report.build_failures.append(event_id["targetCompleted"].get("label", "<unknown>"))
        return
    if "buildFinished" in event_id and "finished" in event:
        code = event["finished"].get("exitCode", {})
        report.finished_exit_code = f"{code.get('code', '?')} ({code.get('name', 'UNKNOWN')})"


def parse_phase_bep(phase, phase_dir):
    """Parse one phase directory's bep.json into a PhaseReport."""
    bep_path = phase_dir / "bep.json"
    report = PhaseReport(
        phase=phase,
        bep_path=bep_path,
    )
    if not bep_path.is_file():
        return report
    with bep_path.open("r", encoding="utf-8", errors="replace") as stream:
        for raw_line in stream:
            line = raw_line.strip()
            if not line:
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError:
                report.malformed_lines += 1
                continue
            _record_event(report, event)
    return report


def _has_exit_127_signal(text):
    return any(pattern.search(text) for pattern in EXIT_127_MARKERS)


def _read_tail_lines(path, max_lines):
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as error:
        return [f"<unable to read {path}: {error}>"], False
    joined = "\n".join(lines)
    return lines[-max_lines:], _has_exit_127_signal(joined)


def _locate_test_log(attempt, workspace_root):
    for name, uri in attempt.outputs:
        if name == "test.log":
            local = _uri_to_local_path(uri)
            if local is not None and local.is_file():
                return local
    pkg, name = _label_parts(attempt.label)
    candidate = workspace_root / "bazel-testlogs" / pkg / name / "test.log"
    return candidate if candidate.is_file() else None


def _runfiles_candidates(label, test_log_path, workspace_root):
    pkg, name = _label_parts(label)
    candidates = []
    if test_log_path is not None:
        parts = test_log_path.parts
        if "bazel-out" in parts:
            idx = parts.index("bazel-out")
            if idx + 2 < len(parts):
                out_root = Path(*parts[: idx + 2])
                candidates.append(out_root / "bin" / pkg / f"{name}.runfiles")
    candidates.append(workspace_root / "bazel-bin" / pkg / f"{name}.runfiles")
    return candidates


def _inspect_solib_entries(runfiles_dir):
    entries = []
    if not runfiles_dir.is_dir():
        return entries
    for solib_dir in sorted(runfiles_dir.glob("*/_solib_*")):
        for root, _, files in os.walk(solib_dir):
            for filename in sorted(files):
                path = Path(root) / filename
                entries.append(_classify_path(path))
                if len(entries) >= MAX_SOLIB_ENTRIES:
                    return entries
    return entries


def _classify_path(path):
    if path.is_symlink():
        target = os.readlink(path)
        prefix = "BROKEN_SYMLINK" if not path.exists() else "SYMLINK"
        return f"{prefix} {path} -> {target}"
    return f"FILE {path}"


def _format_runfiles_section(label, test_log_path, workspace_root):
    for candidate in _runfiles_candidates(label, test_log_path, workspace_root):
        if candidate.is_dir():
            entries = _inspect_solib_entries(candidate)
            header = [f"    runfiles: {candidate}"]
            if not entries:
                return header + ["    _solib_*: (none)"]
            return header + [f"    {entry}" for entry in entries]
    return ["    runfiles: (not found on disk)"]


def _format_attempt(attempt, workspace_root, max_tail_lines):
    log_path = _locate_test_log(attempt, workspace_root)
    tail_lines, log_has_127 = _read_tail_lines(log_path, max_tail_lines) if log_path else ([], False)
    exit_127 = log_has_127 or _has_exit_127_signal(attempt.status_details)
    tag = " [EXIT-127]" if exit_127 else ""
    lines = [
        f"  - {attempt.label} status={attempt.status}{tag} "
        f"run={attempt.run} shard={attempt.shard} attempt={attempt.attempt} "
        f"duration={attempt.duration_ms} strategy={attempt.strategy} cached={attempt.cached}"
    ]
    if attempt.status_details:
        lines.append(f"    details: {attempt.status_details}")
    lines.append(f"    test.log: {log_path if log_path else '(missing)'}")
    lines.extend(_format_runfiles_section(attempt.label, log_path, workspace_root))
    if tail_lines:
        lines.append("    --- test.log tail ---")
        lines.extend(f"    {line}" for line in tail_lines)
    return lines


def format_phase_report(report, workspace_root, max_tail_lines):
    """Render one PhaseReport into human-readable diagnostic text."""
    lines = [f"=== Phase: {report.phase} ==="]
    if not report.bep_path.is_file():
        # A prior command can stop the job before this phase starts.
        return "\n".join([*lines, "finished_exit_code: (no BEP file)"])
    lines.append(f"bep.json: {report.bep_path}")
    lines.append(f"finished_exit_code: {report.finished_exit_code or '(missing - likely timed out or killed)'}")
    if report.malformed_lines:
        lines.append(f"malformed_bep_lines: {report.malformed_lines}")
    if report.build_failures:
        lines.append(f"build_failures ({len(report.build_failures)}): {', '.join(sorted(set(report.build_failures))[:20])}")
    if report.failed_summaries:
        summary_items = [f"{label}={status}" for label, status in sorted(report.failed_summaries.items())]
        lines.append(f"failed_summaries ({len(summary_items)}): {', '.join(summary_items)}")
    lines.append(f"failed_attempts: {len(report.failed_attempts)}")
    for attempt in report.failed_attempts:
        lines.extend(_format_attempt(attempt, workspace_root, max_tail_lines))
    return "\n".join(lines)


def _stage_relative_path(phase, attempt, output_name, local_path):
    parts = local_path.parts
    if "testlogs" in parts:
        idx = parts.index("testlogs")
        return Path(*parts[idx + 1 :])
    pkg, name = _label_parts(attempt.label)
    safe_name = output_name.lstrip("/") or local_path.name
    return Path(phase) / pkg / name / safe_name


def _copy_regular_file(src, dest, *, overwrite=True):
    if src.is_symlink() or not src.is_file():
        return False
    if not overwrite and dest.exists():
        return False
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dest)
    return True


def _stage_attempt_outputs(report, stage_dir):
    staged = 0
    for attempt in report.failed_attempts:
        for output_name, uri in attempt.outputs:
            local = _uri_to_local_path(uri)
            if local is None:
                continue
            rel = _stage_relative_path(report.phase, attempt, output_name, local)
            if _copy_regular_file(local, stage_dir / rel):
                staged += 1
    return staged


def _stage_fallback_testlogs(workspace_root, stage_dir):
    testlogs = workspace_root / "bazel-testlogs"
    if not testlogs.exists():
        return 0
    staged = 0
    for root, _, files in os.walk(testlogs):
        for filename in sorted(files):
            src = Path(root) / filename
            rel = src.relative_to(testlogs)
            if filename in ("test.log", "test.xml") or "test.outputs" in rel.parts:
                if _copy_regular_file(src, stage_dir / rel, overwrite=False):
                    staged += 1
    return staged


def collect_diagnostics(diagnostics_dir, workspace_root, stage_testlogs=None, max_tail_lines=80):
    """Parse all phases under diagnostics_dir, write summary.txt, and optionally stage testlogs."""
    diagnostics_dir.mkdir(parents=True, exist_ok=True)
    phase_dirs = sorted(p for p in diagnostics_dir.iterdir() if p.is_dir())
    reports = [parse_phase_bep(phase_dir.name, phase_dir) for phase_dir in phase_dirs]

    sections = []
    if not reports:
        sections.append("No sanitizer phase directories found.")
    for report in reports:
        sections.append(format_phase_report(report, workspace_root, max_tail_lines))

    if stage_testlogs is not None:
        if stage_testlogs.exists():
            shutil.rmtree(stage_testlogs)
        stage_testlogs.mkdir(parents=True, exist_ok=True)
        staged = sum(_stage_attempt_outputs(report, stage_testlogs) for report in reports)
        staged += _stage_fallback_testlogs(workspace_root, stage_testlogs)
        sections.append(f"=== Staged testlogs ===\nstaged_files: {staged}\ndir: {stage_testlogs}")

    summary_text = "\n\n".join(sections) + "\n"
    summary_path = diagnostics_dir / "summary.txt"
    summary_path.write_text(summary_text, encoding="utf-8")
    return summary_path, summary_text


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--diagnostics-dir", required=True, type=Path)
    parser.add_argument("--stage-testlogs", type=Path, default=None)
    parser.add_argument("--workspace-root", type=Path, default=Path("."))
    parser.add_argument("--max-log-tail-lines", type=int, default=80)
    args = parser.parse_args(argv)

    summary_path, _ = collect_diagnostics(
        diagnostics_dir=args.diagnostics_dir,
        workspace_root=args.workspace_root,
        stage_testlogs=args.stage_testlogs,
        max_tail_lines=args.max_log_tail_lines,
    )
    print(f"Wrote sanitizer diagnostics summary to {summary_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
