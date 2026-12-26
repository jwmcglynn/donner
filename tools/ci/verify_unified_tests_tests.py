"""Regression tests for mixed-platform execution evidence."""

import json
from pathlib import Path
import re
import tempfile
import unittest

from python.runfiles import runfiles

from verify_unified_tests import (
    ARCHIVE,
    EDITOR_BROWSER,
    Evidence,
    KERNELS,
    WASM_CHECKS,
    darwin_classes,
    editor_browser_cases,
    firefox_cases,
    report_kernels,
    verify,
)


SUITE = "//tools/ci:dual_platform_canary"
METAL = "//tools/ci:unified_metal_preflight"
LABELS = ["//tools/ci:ci_linux_kernel_test", "//tools/ci:ci_macos_kernel_test",
          "//donner/base:ci_linux_ndebug_test", "//donner/base:ci_macos_ndebug_test"]
COLOR = "//donner/gpu/metal/tests:metal_color_matrix_tests_ci_metal"


def events(extra=COLOR, synthetic_extra=True):
    expansions = [{"suiteLabel": SUITE, "testLabels": LABELS},
                  {"suiteLabel": METAL, "testLabels": [extra]}]
    yield {"expanded": {"testSuiteExpansions": expansions}}
    for label in LABELS + ([extra] if synthetic_extra else []):
        shards = [{"label": label, "configuration": {"id": "abc"}, "shard": shard, "run": 1}
                  for shard in range(1, 3 if label == COLOR else 2)]
        identity = {"label": label, "configuration": {"id": "abc"}}
        yield {"completed": {"success": True}, "children": [{"testSummary": identity}]}
        yield {"id": {"testSummary": identity}, "testSummary": {
            "overallStatus": "PASSED", "runCount": 1, "shardCount": len(shards)}}
        for shard in shards:
            yield {"id": {"testResult": shard}, "testResult": {
                "status": "PASSED", "executionInfo": {"strategy": "remote"}}}


class UnifiedTest(unittest.TestCase):
    def test_all_requested_shards_executed(self):
        verify(events(), [SUITE, METAL])

    def test_selected_linux_hardware_variant_requires_fresh_remote_results(self):
        label = "//pkg:ci_linux_gpu_device_test"
        target = {"label": label, "configuration": {"id": "gpu"}}
        shard = {**target, "shard": 1, "run": 1}
        records = list(events()) + [
            {"id": {"targetCompleted": target}, "completed": {"success": True}},
            {"id": {"testSummary": target}, "testSummary": {"overallStatus": "PASSED", "runCount": 1}},
        ]
        for strategy, cached in [("remote", False), ("remote", True), ("local", False)]:
            result = {"id": {"testResult": shard}, "testResult": {"status": "PASSED",
                      "cachedLocally": cached, "executionInfo": {"strategy": strategy}}}
            with self.subTest(strategy=strategy, cached=cached):
                if strategy == "remote" and not cached:
                    verify(records + [result], [SUITE, METAL], linux=[label])
                else:
                    with self.assertRaises(ValueError):
                        verify(records + [result], [SUITE, METAL], linux=[label])
        skipped = {"id": {"targetCompleted": target}, "aborted": {"reason": "SKIPPED"}}
        with self.assertRaises(ValueError):
            verify(list(events()) + [skipped], [SUITE, METAL], linux=[label])

    def test_missing_shard_or_suite(self):
        with self.assertRaisesRegex(ValueError, "incomplete remote shards"):
            verify(list(events())[:-1], [SUITE, METAL])
        with self.assertRaisesRegex(ValueError, "No test suite expansion"):
            verify(events(), [SUITE, METAL + "_missing"])

    def test_recorded_summary_only_completion_with_five_shards(self):
        fixture = runfiles.Create().Rlocation("donner/tools/testdata/macos_remote_shadow_build_events.json")
        label = "//donner/base/parser:parser_tests"
        records = []
        for line in Path(fixture).read_text().splitlines():
            event = json.loads(line)
            if next(iter(event["id"].values())).get("label") == label:
                records.append(event)
        roots = list(events(extra=label, synthetic_extra=False))
        with self.assertRaisesRegex(ValueError, "incomplete remote shards"):
            verify(roots + records, [SUITE, METAL])  # The recorded results came from the cache.
        for event in records:
            if "testResult" in event:
                event["testResult"].update(cachedLocally=False, executionInfo={"strategy": "remote"})
        verify(roots + records, [SUITE, METAL])
        # Repeating shard 2 cannot satisfy a missing shard 5.
        for event in records:
            identity = event["id"].get("testResult", {})
            if identity.get("shard") == 5:
                identity["shard"] = 2
        with self.assertRaisesRegex(ValueError, "incomplete remote shards"):
            verify(roots + records, [SUITE, METAL])

    def test_ordinary_test_can_reuse_cache(self):
        label = "//pkg:ci_darwin_example"
        shard = {"label": label, "configuration": {"id": "darwin"}, "shard": 1, "run": 1}
        records = list(events()) + [
            {"id": {"targetConfigured": {"label": label}}, "configured": {"testSize": "SMALL"}},
            {"id": {"targetCompleted": {"label": label}}, "completed": {"success": True},
             "children": [{"testResult": shard}]},
            {"id": {"testSummary": {"label": label, "configuration": {"id": "darwin"}}},
             "testSummary": {"overallStatus": "PASSED", "runCount": 1}},
            {"id": {"testResult": shard}, "testResult": {"status": "PASSED", "cachedLocally": True}},
        ]
        verify(records, [SUITE, METAL], [label])
        with self.assertRaisesRegex(ValueError, "incomplete remote shards"):
            verify(records[:-1], [SUITE, METAL], [label])

    def test_aspect_cannot_establish_a_target_outcome(self):
        label = "//pkg:platform_test"
        target = {"label": label, "configuration": {"id": "linux"}}
        configured = {"id": {"targetConfigured": {"label": label}}, "configured": {"testSize": "SMALL"}}
        aspect = {"id": {"targetCompleted": dict(target, aspect="//pkg:venue.bzl%venue")},
                  "completed": {"success": True}}
        skipped = {"id": {"targetCompleted": target}, "aborted": {"reason": "SKIPPED"}}
        built = {"id": {"targetCompleted": target}, "completed": {"success": True}}
        records = list(events()) + [configured]
        for pair in ([skipped, aspect], [aspect, skipped]):
            verify(records + pair, [SUITE, METAL], linux=[label])
        with self.assertRaisesRegex(ValueError, "did not finish"):
            verify(records + [aspect], [SUITE, METAL], linux=[label])
        with self.assertRaisesRegex(ValueError, "Test label mismatch"):
            verify(records + [built, aspect], [SUITE, METAL], linux=[label])

    def test_missing_build_and_incompatible_headed_browser_fail(self):
        label = "//donner/editor/wasm/tests:ci_darwin_animation_preview_browser_test"
        skipped = {"id": {"targetCompleted": {"label": label}}, "aborted": {"reason": "SKIPPED"}}
        for extra in [[], [skipped]]:
            with self.subTest(extra=extra), self.assertRaisesRegex(ValueError, "did not finish"):
                verify(list(events()) + extra, [SUITE, METAL], [label])

    def test_selected_wasm_payload_check_cannot_be_platform_skipped(self):
        linux = "//donner/svg/renderer/wasm:graph_wasm_size_tests"
        darwin = "//donner/editor/wasm:ci_darwin_graph_wasm_geode_package_size_tests"
        for label, kwargs in [(linux, {"linux": [linux]}), (darwin, {"ordinary": [darwin]})]:
            skip = {"id": {"targetCompleted": {"label": label}}, "aborted": {"reason": "SKIPPED"}}
            with self.subTest(label=label), self.assertRaisesRegex(ValueError, "did not finish"):
                verify(list(events()) + [skip], [SUITE, METAL], **kwargs)

    def test_full_graph_cannot_omit_the_editor_qualification(self):
        with self.assertRaisesRegex(ValueError, "Full graph omitted editor Wasm targets"):
            verify(events(), [SUITE, METAL], full_graph=True)

    def test_kernel_log_must_match_its_platform_and_declared_output(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            locations = {}
            for label, kernel in KERNELS.items():
                path = root / "config/testlogs/tools/ci" / label.split(":")[1] / "test.log"
                path.parent.mkdir(parents=True)
                path.write_text(f"test worker: {kernel}\n")
                locations[label] = path.as_uri()
            report_kernels(locations, root)
            path.write_text("test worker: Linux x86_64\n")
            with self.assertRaisesRegex(ValueError, "architecture evidence"):
                report_kernels(locations, root)
            with self.assertRaisesRegex(ValueError, "log location"):
                report_kernels(locations, path.parent)

    def test_declared_log_accepts_sharded_multirun_and_retried_layouts(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # Kernel logs under sharded, multi-run, combined, and retried paths.
            for rel in (
                "shard_1_of_2/test.log",
                "run_1_of_2/test.log",
                "shard_1_of_2_run_2_of_2/test.log",
                "test_attempts/attempt_1.log",
                "shard_1_of_2/test_attempts/attempt_2.log",
            ):
                with self.subTest(rel=rel):
                    locations = {}
                    for label, kernel in KERNELS.items():
                        path = root / "config/testlogs/tools/ci" / label.split(":")[1] / rel
                        path.parent.mkdir(parents=True, exist_ok=True)
                        path.write_text(f"test worker: {kernel}\n")
                        locations[label] = path.as_uri()
                    report_kernels(locations, root)

            # Non-Bazel intermediate path is still rejected.
            bad_locations = {}
            for label, kernel in KERNELS.items():
                path = root / "config/testlogs/tools/ci" / label.split(":")[1] / "evil/test.log"
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f"test worker: {kernel}\n")
                bad_locations[label] = path.as_uri()
            with self.assertRaisesRegex(ValueError, "log location"):
                report_kernels(bad_locations, root)

            # Sharded editor browser test sums case counts across all shards, and retries prefer the final passing attempt.
            browser = "//donner/editor/wasm/tests:ci_darwin_chromium_editor_smoke_test"
            browser_target = {"label": browser, "configuration": {"id": "darwin"}}
            records = list(events())
            # Attach kernel logs to the canary testResult events so verify(..., output_root=root) checks them.
            for record in records:
                if "testResult" in record:
                    label = record["id"]["testResult"]["label"]
                    if label in KERNELS:
                        path = root / "config/testlogs/tools/ci" / label.split(":")[1] / "test.log"
                        path.parent.mkdir(parents=True, exist_ok=True)
                        path.write_text(f"test worker: {KERNELS[label]}\n")
                        record["testResult"]["testActionOutput"] = [
                            {"name": "test.log", "uri": path.as_uri()}
                        ]
            shard1_attempt1 = (root / "config/testlogs/donner/editor/wasm/tests"
                               / "ci_darwin_chromium_editor_smoke_test"
                               / "shard_1_of_2/test_attempts/attempt_1.log")
            shard1_attempt1.parent.mkdir(parents=True, exist_ok=True)
            shard1_attempt1.write_text("failed attempt without count\n")
            shard1_pass = (root / "config/testlogs/donner/editor/wasm/tests"
                           / "ci_darwin_chromium_editor_smoke_test"
                           / "shard_1_of_2/test.log")
            shard1_pass.write_text("Editor browser cases passed: 4\n")
            shard2_pass = (root / "config/testlogs/donner/editor/wasm/tests"
                           / "ci_darwin_chromium_editor_smoke_test"
                           / "shard_2_of_2/test.log")
            shard2_pass.parent.mkdir(parents=True, exist_ok=True)
            shard2_pass.write_text("Editor browser cases passed: 6\n")
            records += [
                {"id": {"targetConfigured": {"label": browser}}, "configured": {"testSize": "LARGE"}},
                {"id": {"targetCompleted": browser_target}, "completed": {"success": True}},
                {"id": {"testSummary": browser_target},
                 "testSummary": {"overallStatus": "PASSED", "runCount": 1, "shardCount": 2}},
                {"id": {"testResult": {**browser_target, "run": 1, "shard": 1, "attempt": 1}},
                 "testResult": {"status": "FAILED", "executionInfo": {"strategy": "remote"},
                                "testActionOutput": [{"name": "test.log", "uri": shard1_attempt1.as_uri()}]}},
                {"id": {"testResult": {**browser_target, "run": 1, "shard": 1, "attempt": 2}},
                 "testResult": {"status": "PASSED", "executionInfo": {"strategy": "remote"},
                                "testActionOutput": [{"name": "test.log", "uri": shard1_pass.as_uri()}]}},
                {"id": {"testResult": {**browser_target, "run": 1, "shard": 2, "attempt": 1}},
                 "testResult": {"status": "PASSED", "executionInfo": {"strategy": "remote"},
                                "testActionOutput": [{"name": "test.log", "uri": shard2_pass.as_uri()}]}},
            ]
            verify(records, [SUITE, METAL], ordinary=[browser], output_root=root)

    def test_receipt_counts_only_verified_work_of_each_darwin_class(self):
        evidence = Evidence()
        self.assertEqual(darwin_classes(evidence, set()), {})
        evidence.members = {"//tools/ci:unified_editor_geode": {"g1", "g2"},
                            "//tools/ci:unified_mac_browser_archive": {ARCHIVE}}
        evidence.test_rules = {"headless", "headed", ARCHIVE}
        evidence.tags = {"headless": {"launches-browser"}, "headed": {"launches-browser", "requires_desktop_session"},
                         ARCHIVE: {"launches-browser"}}
        counts = darwin_classes(evidence, {"binary", "headless", "headed", ARCHIVE})
        self.assertEqual(counts, {"darwin-build": 4, "darwin-test": 3, "geode": 2,
                                  "browser-archive": 1, "headless-browser": 1, "desktop-browser": 1})
        self.assertNotIn("metal-profile", counts)

    def test_editor_browser_receipt_requires_one_positive_execution_count(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "test.log"
            log.write_text("Running 12 tests\nEditor browser cases passed: 10\n")
            self.assertEqual(editor_browser_cases(log), 10)
            for body in ("12 skipped", "Editor browser cases passed: 0",
                         "Editor browser cases passed: 10\nEditor browser cases passed: 10"):
                with self.subTest(body=body), self.assertRaisesRegex(ValueError, "case count"):
                    log.write_text(body)
                    editor_browser_cases(log)

    def test_headed_firefox_requires_executed_cases(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "test.log"
            log.write_bytes(b"Browser output\n  \x1b[32m4 passed\x1b[39m (1.3m)\n")
            self.assertEqual(firefox_cases(log), 4)
            for trailer in ("1 skipped", "0 passed", "3 passed (50s)\n1 skipped",
                            "1 flaky\n4 passed (2m)", "no test output"):
                with self.subTest(trailer=trailer), self.assertRaisesRegex(ValueError, "complete passing"):
                    log.write_text(trailer)
                    firefox_cases(log)

    def test_shortened_canary_cannot_pass(self):
        records = list(events())
        records[0]["expanded"]["testSuiteExpansions"][0]["testLabels"] = LABELS[:3]
        with self.assertRaisesRegex(ValueError, "canary coverage"):
            verify(records, [SUITE, METAL])

    def test_rejects_cached_local_failed_or_skipped_results(self):
        for change in [{"cachedLocally": True}, {"executionInfo": {"strategy": "local"}},
                       {"executionInfo": {"strategy": "remote", "cachedRemotely": True}},
                       {"status": "FAILED"}, {"status": "INCOMPLETE"}]:
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "incomplete remote shards"):
                records = list(events())
                records[-1]["testResult"].update(change)
                verify(records, [SUITE, METAL])

    def test_paired_target_skipped_in_both_lanes_fails(self):
        linux_label = "//donner/editor/tests:editor_native_basic_dependency_test"
        darwin_label = "//donner/editor/tests:ci_darwin_editor_native_basic_dependency_test"
        linux_configured = {"id": {"targetConfigured": {"label": linux_label}}, "configured": {"testSize": "SMALL"}}
        darwin_configured = {"id": {"targetConfigured": {"label": darwin_label}}, "configured": {"testSize": "SMALL"}}
        linux_skip = {"id": {"targetCompleted": {"label": linux_label}}, "aborted": {"reason": "SKIPPED"}}
        darwin_skip = {"id": {"targetCompleted": {"label": darwin_label}}, "aborted": {"reason": "SKIPPED"}}
        with self.assertRaisesRegex(ValueError, "incompatible in both Linux and Darwin"):
            verify(list(events()) + [linux_configured, darwin_configured, linux_skip, darwin_skip],
                   [SUITE, METAL], ordinary=[darwin_label], linux=[linux_label])

    def test_paired_non_test_targets_skipped_in_both_lanes_pass(self):
        non_tests = (
            ("//donner/editor:editor_app", "//donner/editor:ci_darwin_editor_app"),
            ("//donner/svg/renderer/benchmarks:renderer_bench_no_text_resource_audit_checker",
             "//donner/svg/renderer/benchmarks:ci_darwin_renderer_bench_no_text_resource_audit_checker"),
            ("//donner/editor:requires_text_true_and_text_full_true",
             "//donner/editor:ci_darwin_requires_text_true_and_text_full_true"),
            ("//donner/editor/wasm:_asyncify_wasm", "//donner/editor/wasm:ci_darwin__asyncify_wasm"),
        )
        records = list(events())
        ordinary, linux = [], []
        for linux_label, darwin_label in non_tests:
            linux.append(linux_label)
            ordinary.append(darwin_label)
            records += [
                {"id": {"targetConfigured": {"label": linux_label}}, "configured": {"targetKind": "cc_library rule"}},
                {"id": {"targetConfigured": {"label": darwin_label}}, "configured": {"targetKind": "cc_library rule"}},
                {"id": {"targetCompleted": {"label": linux_label}}, "aborted": {"reason": "SKIPPED"}},
                {"id": {"targetCompleted": {"label": darwin_label}}, "aborted": {"reason": "SKIPPED"}},
            ]
        verify(records, [SUITE, METAL], ordinary=ordinary, linux=linux)

    def test_paired_target_built_on_one_platform_passes(self):
        linux_label = "//donner/gpu/vulkan/tests:vulkan_smoke_test"
        darwin_label = "//donner/gpu/vulkan/tests:ci_darwin_vulkan_smoke_test"
        shard = {"label": linux_label, "configuration": {"id": "linux"}, "shard": 1, "run": 1}
        records = list(events()) + [
            {"id": {"targetConfigured": {"label": linux_label}}, "configured": {"testSize": "SMALL"}},
            {"id": {"targetCompleted": {"label": linux_label}}, "completed": {"success": True}},
            {"id": {"testSummary": {"label": linux_label, "configuration": {"id": "linux"}}},
             "testSummary": {"overallStatus": "PASSED", "runCount": 1}},
            {"id": {"testResult": shard}, "testResult": {"status": "PASSED", "executionInfo": {"strategy": "remote"}}},
            {"id": {"targetCompleted": {"label": darwin_label}}, "aborted": {"reason": "SKIPPED"}},
        ]
        verify(records, [SUITE, METAL], ordinary=[darwin_label], linux=[linux_label])

    def test_paired_base_target_skipped_when_variant_built_passes(self):
        base = "//donner/svg/renderer/tests:text_engine_tests"
        variant = base + "_text_full"
        darwin_base = "//donner/svg/renderer/tests:ci_darwin_text_engine_tests"
        darwin_variant = "//donner/svg/renderer/tests:ci_darwin_text_engine_tests_text_full"
        shard = {"label": variant, "configuration": {"id": "linux"}, "shard": 1, "run": 1}
        records = list(events()) + [
            {"id": {"targetConfigured": {"label": base}}, "configured": {"testSize": "SMALL"}},
            {"id": {"targetConfigured": {"label": darwin_base}}, "configured": {"testSize": "SMALL"}},
            {"id": {"targetCompleted": {"label": base}}, "aborted": {"reason": "SKIPPED"}},
            {"id": {"targetCompleted": {"label": darwin_base}}, "aborted": {"reason": "SKIPPED"}},
            {"id": {"targetConfigured": {"label": variant}}, "configured": {"testSize": "SMALL"}},
            {"id": {"targetCompleted": {"label": variant}}, "completed": {"success": True}},
            {"id": {"testSummary": {"label": variant, "configuration": {"id": "linux"}}},
             "testSummary": {"overallStatus": "PASSED", "runCount": 1}},
            {"id": {"testResult": shard}, "testResult": {"status": "PASSED", "executionInfo": {"strategy": "remote"}}},
            {"id": {"targetConfigured": {"label": darwin_variant}}, "configured": {"testSize": "SMALL"}},
            {"id": {"targetCompleted": {"label": darwin_variant}}, "aborted": {"reason": "SKIPPED"}},
        ]
        verify(records, [SUITE, METAL], ordinary=[darwin_base, darwin_variant], linux=[base, variant])
        # If the variant itself is also skipped in both lanes, fail.
        variant_skip = {"id": {"targetCompleted": {"label": variant}}, "aborted": {"reason": "SKIPPED"}}
        with self.assertRaisesRegex(ValueError, "incompatible in both Linux and Darwin"):
            verify(list(events()) + [
                {"id": {"targetConfigured": {"label": base}}, "configured": {"testSize": "SMALL"}},
                {"id": {"targetConfigured": {"label": darwin_base}}, "configured": {"testSize": "SMALL"}},
                {"id": {"targetCompleted": {"label": base}}, "aborted": {"reason": "SKIPPED"}},
                {"id": {"targetCompleted": {"label": darwin_base}}, "aborted": {"reason": "SKIPPED"}},
                {"id": {"targetConfigured": {"label": variant}}, "configured": {"testSize": "SMALL"}},
                {"id": {"targetConfigured": {"label": darwin_variant}}, "configured": {"testSize": "SMALL"}},
                variant_skip,
                {"id": {"targetCompleted": {"label": darwin_variant}}, "aborted": {"reason": "SKIPPED"}},
            ], [SUITE, METAL], ordinary=[darwin_base, darwin_variant], linux=[base, variant])

    def _skipped_pair(self, linux_label, darwin_label, tags=()):
        configured = {"testSize": "SMALL"}
        if tags:
            configured["tag"] = list(tags)
        return [
            {"id": {"targetConfigured": {"label": linux_label}}, "configured": configured},
            {"id": {"targetConfigured": {"label": darwin_label}}, "configured": configured},
            {"id": {"targetCompleted": {"label": linux_label}}, "aborted": {"reason": "SKIPPED"}},
            {"id": {"targetCompleted": {"label": darwin_label}}, "aborted": {"reason": "SKIPPED"}},
        ]

    def _passed_test(self, label, config_id="linux"):
        shard = {"label": label, "configuration": {"id": config_id}, "shard": 1, "run": 1}
        return [
            {"id": {"targetConfigured": {"label": label}}, "configured": {"testSize": "SMALL"}},
            {"id": {"targetCompleted": {"label": label}}, "completed": {"success": True}},
            {"id": {"testSummary": {"label": label, "configuration": {"id": config_id}}},
             "testSummary": {"overallStatus": "PASSED", "runCount": 1}},
            {"id": {"testResult": shard},
             "testResult": {"status": "PASSED", "executionInfo": {"strategy": "remote"}}},
        ]

    def test_paired_impl_skipped_passes_only_when_wrapper_built(self):
        cases = (
            ("//donner/svg/renderer/geode:geode_device_tests_impl",
             "//donner/svg/renderer/geode:ci_darwin_geode_device_tests_impl",
             "//donner/svg/renderer/geode:geode_device_tests",
             "//donner/svg/renderer/geode:ci_darwin_geode_device_tests"),
            ("//donner/svg/renderer/geode/benchmarks:draw_cpu_benchmark_impl_correctness",
             "//donner/svg/renderer/geode/benchmarks:ci_darwin_draw_cpu_benchmark_impl_correctness",
             "//donner/svg/renderer/geode/benchmarks:draw_cpu_benchmark_correctness",
             "//donner/svg/renderer/geode/benchmarks:ci_darwin_draw_cpu_benchmark_correctness"),
        )
        for impl, darwin_impl, wrapper, darwin_wrapper in cases:
            with self.subTest(impl=impl, platform="linux"):
                records = (list(events()) + self._skipped_pair(impl, darwin_impl)
                           + self._passed_test(wrapper, "linux")
                           + [{"id": {"targetCompleted": {"label": darwin_wrapper}},
                               "aborted": {"reason": "SKIPPED"}}])
                verify(records, [SUITE, METAL],
                       ordinary=[darwin_impl, darwin_wrapper], linux=[impl, wrapper])
            with self.subTest(impl=impl, platform="darwin"):
                records = (list(events()) + self._skipped_pair(impl, darwin_impl)
                           + self._passed_test(darwin_wrapper, "darwin")
                           + [{"id": {"targetCompleted": {"label": wrapper}},
                               "aborted": {"reason": "SKIPPED"}}])
                verify(records, [SUITE, METAL],
                       ordinary=[darwin_impl, darwin_wrapper], linux=[impl, wrapper])
            with self.subTest(impl=impl, platform="none"):
                records = (list(events()) + self._skipped_pair(impl, darwin_impl)
                           + self._skipped_pair(wrapper, darwin_wrapper))
                with self.assertRaisesRegex(
                    ValueError, f"incompatible in both Linux and Darwin.*{re.escape(impl)}"
                ):
                    verify(records, [SUITE, METAL],
                           ordinary=[darwin_impl, darwin_wrapper], linux=[impl, wrapper])

    def test_paired_impl_passes_when_wrapper_ran_via_suite(self):
        impl = "//donner/svg/renderer/tests:renderer_geode_surface_target_tests_impl"
        darwin_impl = (
            "//donner/svg/renderer/tests:ci_darwin_renderer_geode_surface_target_tests_impl"
        )
        wrapper = "//donner/svg/renderer/tests:renderer_geode_surface_target_tests"
        records = (list(events()) + self._skipped_pair(impl, darwin_impl)
                   + self._passed_test(wrapper))
        records[0]["expanded"]["testSuiteExpansions"].append(
            {"suiteLabel": "//tools/ci:unified_editor_geode", "testLabels": [wrapper]})
        verify(records, [SUITE, METAL, "//tools/ci:unified_editor_geode"],
               ordinary=[darwin_impl], linux=[impl])

    def test_variant_fuzzer_tags_exempt_only_tagged_fuzzers(self):
        linux_label = "//donner/svg/renderer/geode:geode_svg_geometry_budget_fuzzer"
        darwin_label = "//donner/svg/renderer/geode:ci_darwin_geode_svg_geometry_budget_fuzzer"
        for tag in ("fuzz_geode", "fuzz_text_full"):
            with self.subTest(tag=tag):
                records = list(events()) + self._skipped_pair(
                    linux_label, darwin_label, tags=("fuzz_target", tag))
                verify(records, [SUITE, METAL], ordinary=[darwin_label], linux=[linux_label])
        non_fuzzer_linux = "//donner/svg/renderer/geode:non_fuzzer_variant_tag_test"
        non_fuzzer_darwin = "//donner/svg/renderer/geode:ci_darwin_non_fuzzer_variant_tag_test"
        records = list(events()) + self._skipped_pair(
            non_fuzzer_linux, non_fuzzer_darwin, tags=("fuzz_geode",))
        with self.assertRaisesRegex(
            ValueError, f"incompatible in both Linux and Darwin.*{re.escape(non_fuzzer_linux)}"
        ):
            verify(records, [SUITE, METAL], ordinary=[non_fuzzer_darwin], linux=[non_fuzzer_linux])
        untagged_linux = "//tools/mcp-servers/editor-control:editor_control_mcp_fuzzer"
        untagged_darwin = "//tools/mcp-servers/editor-control:ci_darwin_editor_control_mcp_fuzzer"
        records = list(events()) + self._skipped_pair(
            untagged_linux, untagged_darwin, tags=("fuzz_target", "fuzz_ubsan"))
        with self.assertRaisesRegex(
            ValueError, f"incompatible in both Linux and Darwin.*{re.escape(untagged_linux)}"
        ):
            verify(records, [SUITE, METAL], ordinary=[untagged_darwin], linux=[untagged_linux])

    def test_darwin_geode_suite_variant_requires_exact_passing_target(self):
        linux_label = "//donner/svg/compositor:compositor_geode_splash_tests"
        darwin_label = "//donner/svg/compositor:ci_darwin_compositor_geode_splash_tests"
        geode_label = "//donner/svg/compositor:ci_darwin_geode_compositor_geode_splash_tests"
        geode_suite = "//tools/ci:unified_editor_geode"

        with self.subTest(case="passed"):
            records = (list(events()) + self._skipped_pair(linux_label, darwin_label)
                       + self._passed_test(geode_label, "darwin_geode"))
            records[0]["expanded"]["testSuiteExpansions"].append(
                {"suiteLabel": geode_suite, "testLabels": [geode_label]})
            verify(records, [SUITE, METAL, geode_suite],
                   ordinary=[darwin_label], linux=[linux_label])

        with self.subTest(case="skipped"):
            records = (list(events()) + self._skipped_pair(linux_label, darwin_label) + [
                {"id": {"targetConfigured": {"label": geode_label}},
                 "configured": {"testSize": "SMALL"}},
                {"id": {"targetCompleted": {"label": geode_label}},
                 "aborted": {"reason": "SKIPPED"}},
            ])
            with self.assertRaisesRegex(
                ValueError, f"incompatible in both Linux and Darwin.*{re.escape(linux_label)}"
            ):
                verify(records, [SUITE, METAL],
                       ordinary=[darwin_label], linux=[linux_label])

        with self.subTest(case="missing"):
            records = list(events()) + self._skipped_pair(linux_label, darwin_label)
            with self.assertRaisesRegex(
                ValueError, f"incompatible in both Linux and Darwin.*{re.escape(linux_label)}"
            ):
                verify(records, [SUITE, METAL],
                       ordinary=[darwin_label], linux=[linux_label])

        with self.subTest(case="unmapped_prefix_not_accepted"):
            other_linux = "//donner/svg/compositor:other_geode_only_test"
            other_darwin = "//donner/svg/compositor:ci_darwin_other_geode_only_test"
            other_geode = "//donner/svg/compositor:ci_darwin_geode_other_geode_only_test"
            records = (list(events()) + self._skipped_pair(other_linux, other_darwin)
                       + self._passed_test(other_geode, "darwin_geode"))
            records[0]["expanded"]["testSuiteExpansions"].append(
                {"suiteLabel": geode_suite, "testLabels": [other_geode]})
            with self.assertRaisesRegex(
                ValueError, f"incompatible in both Linux and Darwin.*{re.escape(other_linux)}"
            ):
                verify(records, [SUITE, METAL, geode_suite],
                       ordinary=[other_darwin], linux=[other_linux])

    def test_x86_64_linux_only_entries_allow_paired_skips_and_reject_stale(self):
        x86_pairs = (
            ("//donner/editor/wasm/tests:linux_browser_archive_tests",
             "//donner/editor/wasm/tests:ci_darwin_linux_browser_archive_tests"),
            ("//tools:native_delivery_elf_tests",
             "//tools:ci_darwin_native_delivery_elf_tests"),
        )
        for linux_label, darwin_label in x86_pairs:
            with self.subTest(label=linux_label, case="skipped_both_arm64"):
                records = list(events()) + self._skipped_pair(linux_label, darwin_label)
                verify(records, [SUITE, METAL], ordinary=[darwin_label], linux=[linux_label])

            with self.subTest(label=linux_label, case="stale_built_on_linux"):
                records = (list(events()) + self._passed_test(linux_label, "linux")
                           + [{"id": {"targetCompleted": {"label": darwin_label}},
                               "aborted": {"reason": "SKIPPED"}}])
                with self.assertRaisesRegex(
                    ValueError, f"Stale x86_64-only.*{re.escape(linux_label)}"
                ):
                    verify(records, [SUITE, METAL], ordinary=[darwin_label], linux=[linux_label])

            with self.subTest(label=linux_label, case="stale_built_on_darwin"):
                records = (list(events()) + self._passed_test(darwin_label, "darwin")
                           + [{"id": {"targetCompleted": {"label": linux_label}},
                               "aborted": {"reason": "SKIPPED"}}])
                with self.assertRaisesRegex(
                    ValueError, f"Stale x86_64-only.*{re.escape(linux_label)}"
                ):
                    verify(records, [SUITE, METAL], ordinary=[darwin_label], linux=[linux_label])

        with self.subTest(case="unlisted_target_still_fails"):
            unlisted_linux = "//tools:unlisted_x86_64_only_test"
            unlisted_darwin = "//tools:ci_darwin_unlisted_x86_64_only_test"
            records = list(events()) + self._skipped_pair(unlisted_linux, unlisted_darwin)
            with self.assertRaisesRegex(
                ValueError, f"incompatible in both Linux and Darwin.*{re.escape(unlisted_linux)}"
            ):
                verify(records, [SUITE, METAL], ordinary=[unlisted_darwin], linux=[unlisted_linux])

        with self.subTest(case="stale_absent_in_full_graph"):
            records = list(events())
            ordinary, linux = [], []
            for label in sorted(EDITOR_BROWSER | WASM_CHECKS):
                records += self._passed_test(label, "wasm")
                if ":ci_darwin_" in label:
                    ordinary.append(label)
                else:
                    linux.append(label)
            # Only include one of the two x86_64 entries; the missing one must fail full_graph.
            present_linux, present_darwin = x86_pairs[0]
            missing_linux = x86_pairs[1][0]
            records += self._skipped_pair(present_linux, present_darwin)
            ordinary.append(present_darwin)
            linux.append(present_linux)
            with self.assertRaisesRegex(
                ValueError, f"Stale x86_64-only.*{re.escape(missing_linux)}"
            ):
                verify(records, [SUITE, METAL], ordinary=ordinary, linux=linux, full_graph=True)

            # Including both x86_64 entries plus the passing Geode splash suite passes full_graph.
            records += self._skipped_pair(x86_pairs[1][0], x86_pairs[1][1])
            ordinary.append(x86_pairs[1][1])
            linux.append(x86_pairs[1][0])
            splash_linux = "//donner/svg/compositor:compositor_geode_splash_tests"
            splash_darwin = "//donner/svg/compositor:ci_darwin_compositor_geode_splash_tests"
            splash_geode = "//donner/svg/compositor:ci_darwin_geode_compositor_geode_splash_tests"
            records += self._skipped_pair(splash_linux, splash_darwin)
            records += self._passed_test(splash_geode, "darwin_geode")
            records[0]["expanded"]["testSuiteExpansions"].append(
                {"suiteLabel": "//tools/ci:unified_editor_geode", "testLabels": [splash_geode]})
            ordinary.append(splash_darwin)
            linux.append(splash_linux)
            verify(records, [SUITE, METAL, "//tools/ci:unified_editor_geode"],
                   ordinary=ordinary, linux=linux, full_graph=True)


if __name__ == "__main__":
    unittest.main()
