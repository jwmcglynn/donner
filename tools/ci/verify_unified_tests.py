"""Verify scheduled targets and test shards in a mixed-platform build event stream."""

import argparse
from collections import defaultdict
import json
import os
import re
from pathlib import Path
from urllib.parse import unquote, urlsplit

from macos_remote_shadow import MAX_ARTIFACT_TOTAL_BYTES, stage_failed_test_outputs


CANARY = {"//tools/ci:ci_linux_kernel_test", "//tools/ci:ci_macos_kernel_test",
          "//donner/base:ci_linux_ndebug_test", "//donner/base:ci_macos_ndebug_test"}


def _shard(identity):
    return (identity["label"], identity["configuration"]["id"], identity["run"], identity["shard"])


def _passed_remotely(result):
    execution = result.get("executionInfo", {})
    cached = result.get("cachedLocally") or execution.get("cachedRemotely")
    if result.get("status") != "PASSED":
        return None
    if cached:
        return "cached"
    return execution.get("strategy") if execution.get("strategy") in ("remote", "local") else None


def _target_outcome(event):
    if event.get("completed", {}).get("success"):
        return "built"
    if event.get("aborted", {}).get("reason") == "SKIPPED":
        return "incompatible"
    return "failed"


def _check_summary_shards(summaries, passed):
    by_test = defaultdict(set)
    for label, config, run, shard in passed:
        by_test[label, config].add((run, shard))
    if summaries.keys() != by_test.keys():
        raise ValueError("incomplete remote shards or missing test summary")
    for key, summary in summaries.items():
        runs = summary["runCount"]
        # Bazel omits the default shard count for an unsharded test.
        shards = summary.get("shardCount") or 1
        seen = by_test[key]
        if (summary["overallStatus"] != "PASSED" or len(seen) != runs * shards
                or any(not (1 <= run <= runs and 1 <= shard <= shards) for run, shard in seen)):
            raise ValueError(f"incomplete remote shards for {key}: expected {runs} runs of {shards} shards")


KERNELS = {"//tools/ci:ci_linux_kernel_test": "Linux aarch64",
           "//tools/ci:ci_macos_kernel_test": "Darwin arm64"}

_BAZEL_RUN_DIR_RE = re.compile(
    r"(?:shard_[1-9]\d*_of_[1-9]\d*(?:_run_[1-9]\d*_of_[1-9]\d*)?|run_[1-9]\d*_of_[1-9]\d*)\Z"
)
_BAZEL_ATTEMPT_LOG_RE = re.compile(r"attempt_[1-9]\d*\.log\Z")
_BAZEL_ATTEMPT_OUTPUTS_DIR_RE = re.compile(r"attempt_[1-9]\d*\.outputs\Z")


def declared_test_output(uri, output_root, label, suffix, *, error_kind="Bazel output"):
    """Resolve a BEP file:// URI under bazel-out/<config>/testlogs/<pkg>/<name>/.

    Accepts unsharded, sharded (shard_<k>_of_<n>/), multi-run (run_<r>_of_<m>/),
    combined (shard_<k>_of_<n>_run_<r>_of_<m>/), and retried
    (test_attempts/attempt_<n>.*) Bazel testlogs layouts.
    """
    location = urlsplit(uri)
    if location.scheme != "file" or location.netloc:
        raise ValueError(f"Missing local {error_kind} for {label}")
    path = Path(unquote(location.path)).resolve(strict=True)
    root = Path(output_root).resolve(strict=True)
    package, name = label.removeprefix("//").split(":", 1)
    package_parts = tuple(part for part in package.split("/") if part)
    prefix = ("testlogs", *package_parts, name)
    if not path.is_relative_to(root) or not path.is_file():
        raise ValueError(f"Unexpected {error_kind} location for {label}")
    rel = path.relative_to(root).parts
    leaf_start = 1 + len(prefix)
    if len(rel) <= leaf_start or rel[1:leaf_start] != prefix:
        raise ValueError(f"Unexpected {error_kind} location for {label}")
    rest = rel[leaf_start:]
    if len(rest) > 1 and _BAZEL_RUN_DIR_RE.fullmatch(rest[0]):
        rest = rest[1:]
    if rest == tuple(suffix):
        return path
    if (suffix == ("test.log",) and len(rest) == 2
            and rest[0] == "test_attempts" and _BAZEL_ATTEMPT_LOG_RE.fullmatch(rest[1])):
        return path
    if (suffix == ("test.outputs", "outputs.zip") and len(rest) == 3
            and rest[0] == "test_attempts"
            and _BAZEL_ATTEMPT_OUTPUTS_DIR_RE.fullmatch(rest[1])
            and rest[2] == "outputs.zip"):
        return path
    raise ValueError(f"Unexpected {error_kind} location for {label}")


def _declared_logs(label, locations, output_root):
    entry = locations.get(label, "")
    uris = list(entry) if isinstance(entry, (list, tuple)) else [entry]
    if not uris:
        raise ValueError(f"Missing local probe log for {label}")
    return [declared_test_output(uri, output_root, label, ("test.log",), error_kind="probe log")
            for uri in uris]


def report_kernels(locations, output_root):
    for label, kernel in KERNELS.items():
        marker = "test worker: " + kernel
        for log_path in _declared_logs(label, locations, output_root):
            with log_path.open("rb") as stream:
                body = stream.read(65537)
            if len(body) > 65536 or marker.encode() not in body.splitlines():
                raise ValueError(f"Missing kernel and architecture evidence for {label}")
        print(marker)


def firefox_cases(log):
    # The pinned list reporter writes the outcome totals last, even on a long diagnostic run.
    with log.open("rb") as stream:
        end = stream.seek(0, 2)
        stream.seek(max(0, end - 65536))
        trailer = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", stream.read(65536))
    counts = re.findall(rb"(?m)^\s*(\d+) passed(?: \([^\r\n]*\))?\s*$", trailer)
    skipped = re.search(rb"(?m)^\s*[1-9]\d* (?:skipped|did not run|failed|flaky)\b", trailer)
    if not counts or not int(counts[-1]) or skipped:
        raise ValueError("Headed Firefox did not report a complete passing case set")
    return int(counts[-1])


class Evidence:
    def __init__(self):
        self.members = {}
        self.targets = {}
        self.summaries = {}
        self.passed = defaultdict(set)
        self.test_rules = set()
        self.tags = {}
        self.test_logs = {}
        self._test_log_attempts = defaultdict(dict)

    def _record_test_log(self, result_id, result, shard):
        label = shard[0]
        if label not in KERNELS and label not in HEADED and label not in EDITOR_BROWSER:
            return
        uri = next((f.get("uri", "") for f in result.get("testActionOutput", [])
                    if f.get("name") == "test.log"), "")
        rank = (result.get("status") == "PASSED", result_id.get("attempt", 1))
        slot = (shard[1], shard[2], shard[3])
        attempts = self._test_log_attempts[label]
        if slot not in attempts or rank >= attempts[slot][0]:
            attempts[slot] = (rank, uri)
        ordered = [entry[1] for _, entry in sorted(attempts.items())]
        self.test_logs[label] = ordered[0] if len(ordered) == 1 else ordered

    def read(self, event):
        identity = event.get("id", {})
        for item in event.get("expanded", {}).get("testSuiteExpansions", []):
            self.members[item["suiteLabel"]] = set(item["testLabels"])
        if "targetConfigured" in identity and "testSize" in event.get("configured", {}):
            label = identity["targetConfigured"]["label"]
            self.test_rules.add(label)
            self.tags[label] = set(event["configured"].get("tag", []))
        target = identity.get("targetCompleted")
        # Bazel also emits targetCompleted for aspects applied to skipped targets.
        if target and not target.get("aspect"):
            self.targets[target["label"]] = _target_outcome(event)
        if "testSummary" in event:
            key = identity["testSummary"]
            self.summaries[key["label"], key["configuration"]["id"]] = event["testSummary"]
        if "testResult" in event:
            result = event["testResult"]
            result_id = identity["testResult"]
            shard = _shard(result_id)
            self.passed[_passed_remotely(result)].add(shard)
            self._record_test_log(result_id, result, shard)


BROWSER_PACKAGE = "//donner/editor/wasm/tests:ci_darwin_"
ARCHIVE = BROWSER_PACKAGE + "mac_browser_archive_tests"
HEADED = {BROWSER_PACKAGE + "animation_preview_browser_test", BROWSER_PACKAGE + "canvas_snapshot_browser_test"}
HOSTED_EDITOR_BROWSER_NAMES = (
    "chromium_editor_smoke_test", "chromium_editor_presentation_test", "chromium_editor_startup_test",
    "firefox_editor_compatibility_test", "webkit_editor_carousel_test",
    "chromium_composited_invariants_test", "firefox_composited_invariants_test",
)
EDITOR_BROWSER = {BROWSER_PACKAGE + name for name in HOSTED_EDITOR_BROWSER_NAMES}
EDITOR_BROWSER.add(BROWSER_PACKAGE + "chromium_editor_jspi_startup_test")
NATIVE_BROWSER = {ARCHIVE} | HEADED | EDITOR_BROWSER


def editor_browser_cases(log):
    with log.open("rb") as stream:
        stream.seek(max(0, stream.seek(0, 2) - 65536))
        counts = re.findall(rb"(?m)^Editor browser cases passed: ([1-9][0-9]*)\r?$", stream.read(65536))
    if len(counts) != 1:
        raise ValueError("Missing editor browser case count")
    return int(counts[0])

QUALIFY = "//tools/ci:unified_worker_qualification"


# Only the side that owns each configured artifact must pass. The other platform skips it.
WASM_CHECKS = {
    "//donner/editor/wasm:ci_darwin_graph_wasm_geode_package_size_tests",
    "//donner/editor/wasm:ci_darwin_graph_wasm_shipped_browser_dependency_audit_test",
} | {"//donner/svg/renderer/wasm:graph_" + name for name in (
    "render_test", "render_text_test", "threading_symbol_check_test",
    "wasm_size_tests", "geode_browser_default_audit_test",
)}


_VARIANT_SUFFIXES = ("_tiny", "_text_full", "_geode", "_basic", "_full", "_none")
_VARIANT_FUZZER_TAGS = frozenset({"fuzz_geode", "fuzz_text_full"})

# Suite-executed Darwin Geode targets that have no ordinary Linux or Darwin variant.
# Mapped explicitly by exact label rather than stripping the `ci_darwin_geode_` prefix in general.
_DARWIN_GEODE_SUITE_VARIANTS = {
    "//donner/svg/compositor:compositor_geode_splash_tests": (
        "//donner/svg/compositor:ci_darwin_geode_compositor_geode_splash_tests"
    ),
}

# Tests constrained to linux+x86_64 that cannot run on ARM64 Linux or Darwin CI.
# Each entry names the x86_64 workflow job that executes it. Verification fails if
# an entry stops being skipped in both ARM64 lanes or disappears from a full-graph run.
_X86_64_LINUX_ONLY_TESTS = {
    "//donner/editor/wasm/tests:linux_browser_archive_tests": (
        "main.yml linux (ubuntu-26.04 x86_64)"
    ),
    "//tools:native_delivery_elf_tests": "main.yml linux (ubuntu-26.04 x86_64)",
}


def _base_label(label):
    package, name = label.split(":", 1)
    return f"{package}:{name.removeprefix('ci_darwin_')}"


def _wrapper_candidates(label):
    package, name = label.split(":", 1)
    candidates = [label]
    if name.endswith("_impl"):
        candidates.append(f"{package}:{name.removesuffix('_impl')}")
    elif "_impl_" in name:
        candidates.append(f"{package}:{name.replace('_impl_', '_', 1)}")
    return candidates


def _has_passing_variant(label, by_base_passed, passed_labels):
    geode_variant = _DARWIN_GEODE_SUITE_VARIANTS.get(label)
    if geode_variant and geode_variant in passed_labels:
        return True
    for candidate in _wrapper_candidates(label):
        if candidate != label and candidate in by_base_passed:
            return True
        if any(f"{candidate}{suffix}" in by_base_passed for suffix in _VARIANT_SUFFIXES):
            return True
    return False


def _ordinary_built(evidence, selected):
    missing = {label for label in selected if evidence.targets.get(label) not in ("built", "incompatible")}
    compatible = {label for label in selected if evidence.targets.get(label) == "built"}
    missing.update((selected & (NATIVE_BROWSER | WASM_CHECKS)) - compatible)
    if missing:
        raise ValueError(f"Selected target did not finish: {sorted(missing)}")
    return compatible


def _is_skipped_in_both_lanes(evidence, label, by_base_ordinary):
    darwin = by_base_ordinary.get(label)
    if not darwin or evidence.targets.get(label) != "incompatible":
        return False
    if evidence.targets.get(darwin) != "incompatible":
        return False
    return label in evidence.test_rules or darwin in evidence.test_rules


def _check_x86_64_only_entries(evidence, by_base_ordinary, linux, full_graph):
    stale = []
    for label in sorted(_X86_64_LINUX_ONLY_TESTS):
        if label in linux or label in by_base_ordinary:
            if not _is_skipped_in_both_lanes(evidence, label, by_base_ordinary):
                stale.append(label)
        elif full_graph:
            stale.append(label)
    if stale:
        raise ValueError(
            "Stale x86_64-only paired-skip entries (no longer skipped in both ARM64 lanes "
            f"or absent from full-graph selection): {stale}"
        )


def _is_paired_skipped_test(evidence, label, by_base_ordinary, by_base_passed, passed_labels):
    if not _is_skipped_in_both_lanes(evidence, label, by_base_ordinary):
        return False
    if label in _X86_64_LINUX_ONLY_TESTS:
        return False
    darwin = by_base_ordinary[label]
    tags = evidence.tags.get(label, set()) | evidence.tags.get(darwin, set())
    if "fuzz_target" in tags and bool(tags & _VARIANT_FUZZER_TAGS):
        return False
    return not _has_passing_variant(label, by_base_passed, passed_labels)


def _check_no_paired_skips(evidence, ordinary, linux, passed_labels, full_graph=False):
    """Fail when a test selected on both Linux and Darwin is skipped as incompatible on both."""
    by_base_ordinary = {_base_label(label): label for label in ordinary}
    _check_x86_64_only_entries(evidence, by_base_ordinary, linux, full_graph)
    by_base_passed = {_base_label(label) for label in passed_labels}
    skipped_both = [
        label
        for label in sorted(linux)
        if _is_paired_skipped_test(evidence, label, by_base_ordinary, by_base_passed, passed_labels)
    ]
    if skipped_both:
        raise ValueError(
            "Targets incompatible in both Linux and Darwin lanes "
            f"(no runnable variant executed): {skipped_both}"
        )


def _qualification_runs(evidence):
    for label in evidence.members.get(QUALIFY, ()):
        if {run for target, _, run, _ in evidence.passed["remote"] if target == label} != {1, 2, 3, 4}:
            raise ValueError(f"Expected four uncached remote runs for {label}")


def _expected_tests(mandatory, built, test_rules, full_graph):
    editor = EDITOR_BROWSER | WASM_CHECKS
    if full_graph and editor - built:
        raise ValueError(f"Full graph omitted editor Wasm targets: {sorted(editor - built)}")
    return mandatory | (built & (test_rules | editor))


def _verify_declared_logs(evidence, compatible, output_root):
    report_kernels(evidence.test_logs, output_root)
    for label in sorted(compatible & EDITOR_BROWSER):
        cases = sum(editor_browser_cases(log)
                    for log in _declared_logs(label, evidence.test_logs, output_root))
        print(f"{label}: {cases} editor browser cases passed")
    for label in sorted(compatible & HEADED):
        cases = sum(firefox_cases(log)
                    for log in _declared_logs(label, evidence.test_logs, output_root))
        print(f"{label}: {cases} headed Firefox cases passed")


def verify(events, suites, ordinary=(), output_root=None, linux=(), full_graph=False):
    evidence = Evidence()
    for event in events:
        evidence.read(event)
    if evidence.members.get("//tools/ci:dual_platform_canary") != CANARY:
        raise ValueError("Missing native platform canary coverage")
    mandatory, fresh = _suite_requirements(evidence.members, suites)
    selected = set(ordinary)
    compatible = _ordinary_built(evidence, selected)
    fresh.update(selected & {ARCHIVE})
    _qualification_runs(evidence)
    linux_built = _ordinary_built(evidence, set(linux))
    hardware = {label for label in linux if ":ci_linux_gpu_" in label}
    mandatory.update(hardware)
    fresh.update(hardware)
    expected = _expected_tests(mandatory, compatible | linux_built, evidence.test_rules, full_graph)
    summary_labels = {label for label, _ in evidence.summaries}
    # The Linux venue verifier and its analysis aspect restrict local actions to the Xvfb roots.
    local = evidence.passed["local"]
    if {shard[0] for shard in local} - (linux_built - hardware):
        raise ValueError("incomplete remote shards: unexpected local execution outside Linux selection")
    passed = evidence.passed["remote"] | evidence.passed["cached"] | local
    _check_summary_shards(evidence.summaries, passed)
    cached_required = {shard for shard in evidence.passed["cached"] if shard[0] in fresh}
    unpassed = evidence.passed[None] - passed
    if summary_labels != expected or cached_required or unpassed:
        raise ValueError(f"Test label mismatch {sorted(expected ^ summary_labels)}, "
                         f"incomplete remote shards {sorted(cached_required | unpassed)}")
    _check_no_paired_skips(evidence, selected, set(linux), summary_labels, full_graph)
    if output_root is not None:
        _verify_declared_logs(evidence, compatible, output_root)
    print(f"{len(expected)} native tests passed across {len(evidence.passed['remote'])} uncached "
          f"remote shards and {len(evidence.passed['cached'])} cached shards; "
          f"{len(compatible)} ordinary Darwin roots built, {len(selected - compatible)} incompatible")
    return darwin_classes(evidence, compatible)


def darwin_classes(evidence, compatible):
    if "//tools/ci:unified_editor_geode" not in evidence.members:
        return {}
    tests = compatible & evidence.test_rules
    counts = {"darwin-build": len(compatible), "darwin-test": len(tests)}
    suites = {
        "geode": "editor_geode", "metal-profile": "metal_full_validation", "metal-preflight": "metal_preflight",
        "metal-compiler": "metal_offline_compiler", "metal-native": "metal_native", "browser-archive": "mac_browser_archive",
    }
    for key, name in suites.items():
        members = evidence.members.get("//tools/ci:unified_" + name)
        if members:
            counts[key] = len(members)
    if "browser-archive" in counts:
        selected = {t for t in tests if t != ARCHIVE and "launches-browser" in evidence.tags[t]}
        headed = {t for t in selected if "requires_desktop_session" in evidence.tags[t]}
        counts["headless-browser"] = len(selected - headed)
        counts["desktop-browser"] = len(headed)
    return counts


def _suite_requirements(members, suites):
    mandatory = set()
    fresh = set()
    for suite in suites:
        if not members.get(suite):
            raise ValueError(f"No test suite expansion for {suite}")
        mandatory.update(members[suite])
        if suite not in ("//tools/ci:unified_editor_geode", "//tools/ci:linux_wgpu_resvg_reference"):
            fresh.update(members[suite])
    return mandatory, fresh


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ordinary", type=Path)
    parser.add_argument("--linux", type=Path)
    parser.add_argument("bep", type=Path)
    parser.add_argument("--stage-failed", type=Path)
    parser.add_argument("suites", nargs="*")
    args = parser.parse_args()
    if args.stage_failed:
        if args.bep.is_file():
            with args.bep.open(encoding="utf-8") as stream:
                stage_failed_test_outputs(stream, args.stage_failed, "mixed", Path("bazel-out"), MAX_ARTIFACT_TOTAL_BYTES)
        else:
            stage_failed_test_outputs((), args.stage_failed, "mixed", Path("bazel-out"), MAX_ARTIFACT_TOTAL_BYTES)
        raise SystemExit(0)
    if not args.suites:
        parser.error("at least one test suite is required")
    ordinary_roots = args.ordinary.read_text().splitlines() if args.ordinary else []
    with args.bep.open(encoding="utf-8") as stream:
        linux_roots = args.linux.read_text().splitlines() if args.linux else []
        full_graph = os.environ.get("TARGETS_FALLBACK") == "true" or os.environ.get("TARGETS_AFFECTED") == "//..."
        counts = verify((json.loads(line) for line in stream), args.suites, ordinary_roots,
                        Path("bazel-out"), linux_roots, full_graph)
    if os.environ.get("GITHUB_OUTPUT"):
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
            print("darwin_classes=" + json.dumps(counts, sort_keys=True), file=output)
