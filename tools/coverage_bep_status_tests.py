"""Tests for the coverage BEP classifier.

The classifier decides whether a missing coverage report is benign, so the
interesting cases are the ones where it must REFUSE to say "benign": a real
build failure, a partial stream, and a run that mixed a skip with a result.
"""

#!/usr/bin/env python3
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import coverage_bep_status as status


def skipped_event(label):
    return json.dumps(
        {
            "id": {"targetCompleted": {"label": label}},
            "aborted": {
                "reason": "SKIPPED",
                "description": "Target %s build was skipped." % label,
            },
        }
    )


def completed_event(label, success=True):
    return json.dumps(
        {"id": {"targetCompleted": {"label": label}}, "completed": {"success": success}}
    )


def test_result_event(label):
    return json.dumps(
        {"id": {"testResult": {"label": label}}, "testResult": {"status": "PASSED"}}
    )


def failed_gpu_events(label, declare_xml=True):
    output = [{"name": "test.xml", "uri": "file:///private/runner/path"}] if declare_xml else []
    return [
        json.dumps({
            "id": {"testResult": {"label": label}},
            "testResult": {"status": "FAILED", "testActionOutput": output},
        }),
        json.dumps({
            "id": {"testSummary": {"label": label}},
            "testSummary": {"overallStatus": "FAILED"},
        }),
    ]


def write_gpu_xml(root, label, xml):
    path = root / status._GTEST_XML_BY_LABEL[label]
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(xml, encoding="utf-8")
    return path


class ClassifyTest(unittest.TestCase):
    def test_exit34_without_failed_labels_keeps_structured_remote_detail(self):
        events = [
            json.dumps({
                "id": {"buildFinished": {}},
                "finished": {
                    "exitCode": {"code": 34, "name": "REMOTE_ERROR"},
                    "failureDetail": {
                        "message": "grpc://private.example/secret /runner/path token=secret",
                        "remoteExecution": {"code": "TOPLEVEL_OUTPUTS_DOWNLOAD_FAILURE"},
                    },
                },
            }),
            json.dumps({
                "id": {"targetCompleted": {"label": "//fixture:unfinished"}},
                "aborted": {
                    "reason": "REMOTE_ENVIRONMENT_FAILURE",
                    "description": "grpc://private.example/secret /runner/path",
                },
            }),
        ]
        self.assertEqual(status.failure_summary(events)["failedTests"], [])
        result = status.failure_context(events, 34)
        self.assertEqual(result, {
            "schemaVersion": 1,
            "processExitCode": 34,
            "processExitName": "REMOTE_ERROR",
            "bepStatus": "finished",
            "bepExitCode": "REMOTE_ERROR",
            "failureCategory": "remoteExecution",
            "failureCode": "TOPLEVEL_OUTPUTS_DOWNLOAD_FAILURE",
            "abortReasons": ["REMOTE_ENVIRONMENT_FAILURE"],
            "remoteLogObservations": [],
        })
        self.assertNotIn("private", json.dumps(result))
        self.assertNotIn("secret", json.dumps(result))

    def test_failure_context_accepts_only_pinned_spawn_code_and_never_raw_fields(self):
        event = json.dumps({
            "id": {"buildFinished": {}},
            "finished": {
                "exitCode": {"code": 34, "name": "REMOTE_ERROR"},
                "failureDetail": {
                    "message": "token=secret /runner/path",
                    "spawn": {"code": "REMOTE_CACHE_FAILED", "commandLine": "secret"},
                },
            },
        })
        result = status.failure_context([event], 34)
        self.assertEqual((result["failureCategory"], result["failureCode"]),
                         ("spawn", "REMOTE_CACHE_FAILED"))
        self.assertNotIn("secret", json.dumps(result))
        self.assertNotIn("runner", json.dumps(result))

        unsafe = event.replace("REMOTE_CACHE_FAILED", "REMOTE_CACHE_FAILED /runner/secret")
        result = status.failure_context([unsafe], 34)
        self.assertEqual((result["failureCategory"], result["failureCode"]),
                         ("unavailable", "unavailable"))
        self.assertNotIn("secret", json.dumps(result))

    def test_failure_context_partial_malformed_and_conflicting_bep_fail_closed(self):
        self.assertEqual(status.failure_context([], 34)["bepStatus"], "missing")
        self.assertEqual(status.failure_context(["{private invalid json"], 34)["bepStatus"],
                         "malformed")
        deep_json = "[" * 2000 + "0" + "]" * 2000
        self.assertEqual(status.failure_context([deep_json], 34)["bepStatus"], "malformed")
        finished = json.dumps({
            "id": {"buildFinished": {}},
            "finished": {"exitCode": {"code": 34, "name": "REMOTE_ERROR"}},
        })
        mismatch = status.failure_context([finished], 3)
        self.assertEqual(mismatch["bepStatus"], "mismatch")
        self.assertEqual(mismatch["bepExitCode"], "unavailable")
        duplicate = status.failure_context([finished, finished], 34)
        self.assertEqual(duplicate["bepStatus"], "malformed")
        self.assertEqual(duplicate["failureCode"], "unavailable")

    def test_real_build_finished_success_omits_proto_default_zero(self):
        # Bazel 8.8 BEP JSON writes id.buildFinished + payload.finished.
        # The protobuf JSON encoder omits ExitCode.code for SUCCESS (zero).
        event = json.dumps({
            "id": {"buildFinished": {}},
            "finished": {
                "overallSuccess": True,
                "exitCode": {"name": "SUCCESS"},
            },
        })
        result = status.failure_context([event], 0)
        self.assertEqual(result["bepStatus"], "finished")
        self.assertEqual(result["bepExitCode"], "SUCCESS")
        self.assertEqual(result["failureCode"], "unavailable")
        self.assertEqual(status.failure_context([event], 34)["bepStatus"], "mismatch")

    def test_terminal_payload_with_wrong_id_does_not_claim_bep_completion(self):
        wrong_id = json.dumps({
            "id": {"finished": {}},
            "finished": {"exitCode": {"code": 34, "name": "REMOTE_ERROR"}},
        })
        result = status.failure_context([wrong_id], 34)
        self.assertEqual(result["bepStatus"], "missing")
        self.assertEqual(result["bepExitCode"], "unavailable")

    def test_failure_context_bad_schema_and_missing_private_file_do_not_leak(self):
        malformed_reason = json.dumps({
            "id": {"targetCompleted": {"label": "//private:target"}},
            "aborted": {"reason": {"secret": "/private/runner/path"}},
        })
        result = status.failure_context([malformed_reason], 34)
        self.assertEqual(result["abortReasons"], [])
        self.assertNotIn("private", json.dumps(result))
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            exit_code = status.main([
                "coverage_bep_status.py", "--failure-context",
                "/private/runner/token=secret/missing.bep.json", "34",
            ])
        self.assertEqual(exit_code, 0)
        self.assertEqual(stderr.getvalue(), "")
        missing = json.loads(stdout.getvalue())
        self.assertEqual(missing["bepStatus"], "missing")
        self.assertEqual(missing["processExitCode"], 34)
        self.assertNotIn("private", stdout.getvalue())
        self.assertNotIn("secret", stdout.getvalue())

    def test_failure_context_with_every_observation_fits_the_printed_bound(self):
        # tools/coverage.sh prints the context only when it is one line of at
        # most 1024 characters; the largest allowlisted context must fit.
        context = {**status.failure_context([], 34),
                   "remoteLogObservations": sorted(status._REMOTE_LOG_OBSERVATIONS)}
        self.assertLessEqual(len(json.dumps(context)), 1024)

    def test_remote_error_log_tail_emits_only_fixed_observations(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            raw = root / "bazel_coverage.log"
            raw.write_bytes(
                b"x" * 70000 + b"\n"
                b"ERROR: io.grpc.StatusRuntimeException: UNAVAILABLE: "
                b"grpc://private.example/secret /runner/path token=secret "
                b"Failed to download remote output\n"
                b"ERROR: BulkTransferException: digest mismatch "
                b"host=private.example token=secret\n"
            )
            observations = status.remote_log_observations(raw)
            self.assertEqual(observations, [
                "BULK_TRANSFER_FAILURE", "DIGEST_MISMATCH", "DOWNLOAD_FAILURE",
                "GRPC_UNAVAILABLE",
            ])
            encoded = json.dumps(observations)
            for private in ("private.example", "/runner/path", "token=secret"):
                self.assertNotIn(private, encoded)
            raw.write_text("ERROR: grpc://private.example/secret token=secret /runner/path\n")
            self.assertEqual(status.remote_log_observations(raw), [])
            raw.unlink()
            secret = root / "secret"
            secret.write_text("ERROR: io.grpc.StatusRuntimeException: UNAVAILABLE\n")
            raw.symlink_to(secret)
            self.assertEqual(status.remote_log_observations(raw), [])

    def test_remote_log_patterns_are_fixed_and_skip_oversize_lines(self):
        examples = (
            (b"ERROR: rpc error: code = NotFound desc = ", "GRPC_NOT_FOUND"),
            (b"ERROR: io.grpc.StatusRuntimeException: PERMISSION_DENIED: ",
             "GRPC_PERMISSION_DENIED"),
            (b"ERROR: io.grpc.StatusRuntimeException: UNAUTHENTICATED: ",
             "GRPC_UNAUTHENTICATED"),
            (b"ERROR: io.grpc.StatusRuntimeException: RESOURCE_EXHAUSTED: ",
             "GRPC_RESOURCE_EXHAUSTED"),
            (b"ERROR: grpc-status: 14 ", "GRPC_UNAVAILABLE"),
            (b"ERROR: SSLHandshakeException ", "TLS_FAILURE"),
            (b"ERROR: Connection refused ", "CONNECTION_FAILURE"),
            (b"ERROR: checksum mismatch ", "DIGEST_MISMATCH"),
            (b"ERROR: failed to upload ", "UPLOAD_FAILURE"),
            (b"ERROR: failed to download ", "DOWNLOAD_FAILURE"),
            (b"ERROR: BulkTransferException ", "BULK_TRANSFER_FAILURE"),
            # Bazel 8.8 ByteStreamUploader and BulkTransferException formatter shapes.
            (b"ERROR: Error while uploading artifact with digest 'abc/72' ",
             "UPLOAD_FAILURE"),
            (b"ERROR: 181 errors during bulk transfer: ", "BULK_TRANSFER_FAILURE"),
            (b"ERROR: Error while downloading artifact with digest 'abc/72' ",
             "DOWNLOAD_FAILURE"),
            (b"ERROR: NOT_FOUND: Missing digest: abc/72 ", "GRPC_NOT_FOUND"),
            (b"ERROR: UNAVAILABLE: remote request failed ", "GRPC_UNAVAILABLE"),
        )
        with tempfile.TemporaryDirectory() as directory:
            raw = Path(directory) / "bazel_coverage.log"
            for prefix, expected in examples:
                with self.subTest(expected=expected):
                    raw.write_bytes(prefix + b"grpc://private.example/path token=secret\n")
                    self.assertEqual(status.remote_log_observations(raw), [expected])
            raw.write_bytes(
                b"ERROR: io.grpc.StatusRuntimeException: UNAVAILABLE: "
                + b"x" * 9000 + b"\n")
            self.assertEqual(status.remote_log_observations(raw), [])
            raw.write_bytes(
                b"ERROR: io.grpc.StatusRuntimeException: UNAVAILABLE\n"
                + b"x" * 70000 + b"\nERROR: unrelated completion\n")
            self.assertEqual(status.remote_log_observations(raw), [])
            self.assertEqual(status.remote_log_observations(raw.parent / "missing"), [])

    def test_remote_log_cli_is_guarded_by_remote_error_status(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            bep = root / "bep.json"
            bep.write_text(json.dumps({
                "id": {"buildFinished": {}},
                "finished": {"exitCode": {"code": 34, "name": "REMOTE_ERROR"}},
            }))
            raw = root / "bazel_coverage.log"
            raw.write_text("ERROR: rpc error: code = DeadlineExceeded "
                           "desc = grpc://private.example token=secret\n")
            stdout = io.StringIO()
            stderr = io.StringIO()
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
                exit_code = status.main([
                    "coverage_bep_status.py", "--failure-context", str(bep), "34", str(raw),
                ])
            self.assertEqual(exit_code, 0)
            self.assertEqual(stderr.getvalue(), "")
            self.assertEqual(json.loads(stdout.getvalue())["remoteLogObservations"],
                             ["GRPC_DEADLINE_EXCEEDED"])
            self.assertNotIn("private.example", stdout.getvalue())
            stdout = io.StringIO()
            with contextlib.redirect_stdout(stdout):
                self.assertEqual(status.main([
                    "coverage_bep_status.py", "--failure-context", str(bep), "3", str(raw),
                ]), 0)
            self.assertEqual(json.loads(stdout.getvalue())["remoteLogObservations"], [])

    def test_allowlisted_cases_emit_only_validated_identifiers(self):
        golden = "//donner/svg/renderer/tests:renderer_geode_golden_tests"
        color_matrix = "//donner/gpu/vulkan/tests:vulkan_color_matrix_tests"
        xml = (
            '<testsuites failures="2" errors="0" secret="/private/root/secret">'
            '<testsuite name="RendererGeodeGoldenTests">'
            '<testcase classname="RendererGeodeGoldenTests" name="Lion">'
            '<failure message="/private/runner/path">secret assertion text</failure></testcase>'
            '<testcase classname="RendererGeodeGoldenTests" name="PatternSolid">'
            '<error message="/private/runner/path" /></testcase>'
            '</testsuite></testsuites>'
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "bazel-testlogs"
            write_gpu_xml(root, golden, xml)
            write_gpu_xml(root, color_matrix, (
                '<testsuites failures="1"><testcase classname="VulkanColorMatrixTests" '
                'name="PixelParity"><failure message="secret" /></testcase></testsuites>'
            ))
            result = status.allowlisted_failure_cases(
                failed_gpu_events(golden) + failed_gpu_events(color_matrix), root)
        self.assertEqual(result["case_names_unavailable"], 0)
        self.assertEqual([item["target"] for item in result["targets"]], [color_matrix, golden])
        self.assertEqual(result["targets"][1]["failedCases"], [
            "RendererGeodeGoldenTests.Lion", "RendererGeodeGoldenTests.PatternSolid",
        ])
        self.assertEqual(result["targets"][1]["failedCaseCount"], 2)
        self.assertNotIn("private", json.dumps(result))
        self.assertNotIn("secret", json.dumps(result))

    def test_allowlisted_cases_fail_closed_on_missing_or_unsafe_xml(self):
        golden = "//donner/svg/renderer/tests:renderer_geode_golden_tests"
        events = failed_gpu_events(golden)
        documents = {
            "invalid_xml": "<testsuites failures='1'><testcase",
            "unsafe_case_name": (
                '<testsuites failures="1"><testcase classname="RendererGeodeGoldenTests" '
                'name="bad&#10;/private/path"><failure>secret</failure></testcase></testsuites>'
            ),
            "incomplete_xml": '<testsuites failures="1"><testcase name="Lion" /></testsuites>',
        }
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "bazel-testlogs"
            root.mkdir()
            missing = status.allowlisted_failure_cases(events, root)
            self.assertEqual(missing["targets"][0]["reason"], "missing_xml")
            self.assertEqual(missing["case_names_unavailable"], 1)
            for expected, document in documents.items():
                with self.subTest(expected=expected):
                    path = write_gpu_xml(root, golden, document)
                    result = status.allowlisted_failure_cases(events, root)["targets"][0]
                    self.assertEqual(result["status"], "unavailable")
                    self.assertEqual(result["reason"], expected)
                    self.assertNotIn("private", json.dumps(result))
                    self.assertNotIn("secret", json.dumps(result))
            path.write_bytes(b"x" * (status._MAX_GTEST_XML_BYTES + 1))
            self.assertEqual(status.allowlisted_failure_cases(events, root)["targets"][0]
                             ["reason"], "oversize_xml")
            path.write_text('<!DOCTYPE testsuites [<!ENTITY x "secret">]>'
                            '<testsuites failures="1">&x;</testsuites>', encoding="utf-8")
            self.assertEqual(status.allowlisted_failure_cases(events, root)["targets"][0]
                             ["reason"], "invalid_xml")
            path.write_text('<testsuites><testcase classname="RendererGeodeGoldenTests" '
                            'name="Lion"><failure /></testcase></testsuites>', encoding="utf-8")
            self.assertEqual(status.allowlisted_failure_cases(events, root)["targets"][0]
                             ["reason"], "invalid_xml")
            path.unlink()
            external = Path(directory) / "external.xml"
            external.write_text('<testsuites failures="1" />', encoding="utf-8")
            path.symlink_to(external)
            self.assertEqual(status.allowlisted_failure_cases(events, root)["targets"][0]
                             ["reason"], "symlink_xml")
            self.assertEqual(status.allowlisted_failure_cases(
                failed_gpu_events(golden, declare_xml=False), root)["targets"][0]["reason"],
                "undeclared_xml")

    def test_allowlisted_cases_are_capped_and_final_pass_suppresses_attempt(self):
        golden = "//donner/svg/renderer/tests:renderer_geode_golden_tests"
        labels = list(status._GTEST_XML_BY_LABEL)
        passed_summary = json.dumps({
            "id": {"testSummary": {"label": golden}},
            "testSummary": {"overallStatus": "PASSED"},
        })
        cases = "".join(
            '<testcase classname="RendererGeodeGoldenTests" name="Case%02d">'
            '<failure /></testcase>' % index for index in range(23)
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "bazel-testlogs"
            for label in labels:
                write_gpu_xml(root, label, '<testsuites failures="23">' + cases + '</testsuites>')
            self.assertIsNone(status.allowlisted_failure_cases(
                failed_gpu_events(golden) + [passed_summary], root))
            events = sum((failed_gpu_events(label) for label in labels), [])
            result = status.allowlisted_failure_cases(events, root)
        self.assertEqual(len(result["targets"]), 2)
        self.assertEqual([len(item["failedCases"]) for item in result["targets"]], [20, 10])
        self.assertEqual(sum(item["failedCaseCount"] for item in result["targets"]), 46)
        self.assertEqual(result["omittedCases"], 16)
        self.assertEqual(result["case_names_unavailable"], 0)
        self.assertIsNone(status.allowlisted_failure_cases(
            failed_gpu_events("//untrusted:target"), Path("/nonexistent")))

    def test_allowlisted_cases_collect_sharded_multirun_and_retried_xml(self):
        golden = "//donner/svg/renderer/tests:renderer_geode_golden_tests"
        color_matrix = "//donner/gpu/vulkan/tests:vulkan_color_matrix_tests"
        golden_dir = status._GTEST_XML_BY_LABEL[golden].parent
        color_dir = status._GTEST_XML_BY_LABEL[color_matrix].parent
        pass_xml = '<testsuites failures="0" errors="0"></testsuites>'
        lion_xml = (
            '<testsuites failures="1" errors="0">'
            '<testcase classname="RendererGeodeGoldenTests" name="Lion">'
            '<failure message="/private/runner/path">secret</failure></testcase>'
            '</testsuites>'
        )
        pattern_xml = (
            '<testsuites failures="1" errors="0">'
            '<testcase classname="RendererGeodeGoldenTests" name="PatternSolid">'
            '<failure /></testcase></testsuites>'
        )
        matrix_xml = (
            '<testsuites failures="1" errors="0">'
            '<testcase classname="VulkanColorMatrixTests" name="PixelParity">'
            '<failure /></testcase></testsuites>'
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "bazel-testlogs"
            # Sharded: shard 1 passes, shard 2 fails; plus combined shard+run dir.
            for rel, body in (
                (golden_dir / "shard_1_of_2/test.xml", pass_xml),
                (golden_dir / "shard_2_of_2/test.xml", lion_xml),
                (golden_dir / "shard_1_of_2_run_2_of_2/test.xml", pattern_xml),
                (color_dir / "run_1_of_2/test.xml", matrix_xml),
                (color_dir / "run_2_of_2/test.xml", pass_xml),
            ):
                path = root / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(body, encoding="utf-8")
            result = status.allowlisted_failure_cases(
                failed_gpu_events(golden) + failed_gpu_events(color_matrix), root)
            self.assertEqual(result["case_names_unavailable"], 0)
            self.assertEqual(result["targets"][0]["failedCases"],
                             ["VulkanColorMatrixTests.PixelParity"])
            self.assertEqual(result["targets"][1]["failedCases"], [
                "RendererGeodeGoldenTests.Lion",
                "RendererGeodeGoldenTests.PatternSolid",
            ])

            # Retried attempt XML when final test.xml is absent.
            retried_root = Path(directory) / "retried-testlogs"
            attempt = retried_root / golden_dir / "test_attempts/attempt_1.xml"
            attempt.parent.mkdir(parents=True, exist_ok=True)
            attempt.write_text(lion_xml, encoding="utf-8")
            shard_attempt = retried_root / color_dir / "shard_1_of_2/test_attempts/attempt_2.xml"
            shard_attempt.parent.mkdir(parents=True, exist_ok=True)
            shard_attempt.write_text(matrix_xml, encoding="utf-8")
            retried = status.allowlisted_failure_cases(
                failed_gpu_events(golden) + failed_gpu_events(color_matrix), retried_root)
            self.assertEqual(retried["case_names_unavailable"], 0)
            self.assertEqual(retried["targets"][0]["failedCases"],
                             ["VulkanColorMatrixTests.PixelParity"])
            self.assertEqual(retried["targets"][1]["failedCases"],
                             ["RendererGeodeGoldenTests.Lion"])

            # Non-Bazel subdir names are ignored (fail closed as missing_xml).
            bogus_root = Path(directory) / "bogus-testlogs"
            bogus = bogus_root / golden_dir / "arbitrary_dir/test.xml"
            bogus.parent.mkdir(parents=True, exist_ok=True)
            bogus.write_text(lion_xml, encoding="utf-8")
            self.assertEqual(
                status.allowlisted_failure_cases(failed_gpu_events(golden), bogus_root)
                ["targets"][0]["reason"],
                "missing_xml",
            )

            # Symlink inside a shard dir fails closed as symlink_xml.
            symlink_root = Path(directory) / "symlink-testlogs"
            shard_xml = symlink_root / golden_dir / "shard_1_of_2/test.xml"
            shard_xml.parent.mkdir(parents=True, exist_ok=True)
            external = Path(directory) / "external.xml"
            external.write_text(lion_xml, encoding="utf-8")
            shard_xml.symlink_to(external)
            self.assertEqual(
                status.allowlisted_failure_cases(failed_gpu_events(golden), symlink_root)
                ["targets"][0]["reason"],
                "symlink_xml",
            )

    def test_failure_summary_reports_only_safe_bounded_labels(self):
        events = [
            json.dumps({
                "id": {"testSummary": {"label": "//donner/editor:failed_test"}},
                "testSummary": {"overallStatus": "FAILED", "passed": [{"uri": "file:///private/path"}]},
            }),
            json.dumps({
                "id": {"testResult": {"label": "//donner/svg:timed_out"}},
                "testResult": {"status": "TIMEOUT"},
            }),
            completed_event("//tools:failed_build", success=False),
            json.dumps({
                "id": {"targetSummary": {"label": "@@lib+//pkg:compile_test"}},
                "targetSummary": {"overallTestStatus": "FAILED_TO_BUILD"},
            }),
            json.dumps({
                "id": {"configuredLabel": {"label": "//donner/editor:analysis_failed"}},
                "aborted": {"reason": "ANALYSIS_FAILURE", "description": "/private/path"},
            }),
            json.dumps({
                "id": {"testResult": {"label": "//donner/editor:halted"}},
                "testResult": {"status": "TOOL_HALTED_BEFORE_TESTING"},
            }),
            json.dumps({
                "id": {"testSummary": {"label": "//donner/editor:malformed"}},
                "testSummary": {"overallStatus": []},
            }),
            json.dumps({
                "id": {"testSummary": {"label": "//evil\nprivate:path"}},
                "testSummary": {"overallStatus": "FAILED"},
            }),
        ]
        result = status.failure_summary(events)
        self.assertEqual(result["failedTests"], [
            "//donner/editor:failed_test", "//donner/editor:halted",
            "//donner/svg:timed_out", "@@lib+//pkg:compile_test",
        ])
        self.assertEqual(result["failedBuilds"], [
            "//donner/editor:analysis_failed", "//tools:failed_build",
        ])
        self.assertNotIn("private", json.dumps(result))
        self.assertEqual(result["omittedTests"], 0)

    def test_failure_summary_caps_output(self):
        events = [json.dumps({
            "id": {"testSummary": {"label": f"//fixture:failed_{index:02}"}},
            "testSummary": {"overallStatus": "FAILED"},
        }) for index in range(23)]
        result = status.failure_summary(events)
        self.assertEqual(len(result["failedTests"]), 20)
        self.assertEqual(result["omittedTests"], 3)

    def test_final_pass_or_flaky_summary_supersedes_failed_attempt(self):
        events = []
        for label, final_status in (("//fixture:recovered", "PASSED"),
                                    ("//fixture:flaky", "FLAKY")):
            events.append(json.dumps({
                "id": {"testResult": {"label": label}},
                "testResult": {"status": "FAILED"},
            }))
            events.append(json.dumps({
                "id": {"testSummary": {"label": label}},
                "testSummary": {"overallStatus": final_status},
            }))
        events.append(json.dumps({
            "id": {"testResult": {"label": "//fixture:incomplete"}},
            "testResult": {"status": "TIMEOUT"},
        }))
        self.assertEqual(status.failure_summary(events)["failedTests"],
                         ["//fixture:incomplete"])

    def test_single_incompatible_target_is_all_skipped(self):
        # The real shape this was written for: a pull request whose only
        # affected target is restricted to another platform.
        result = status.classify([skipped_event("//donner/editor/wasm/tests:smoke")])
        self.assertEqual(result["status"], status.ALL_SKIPPED)
        self.assertEqual(result["skipped"], ["//donner/editor/wasm/tests:smoke"])

    def test_every_target_skipped_is_all_skipped(self):
        result = status.classify(
            [skipped_event("//a:one"), skipped_event("//b:two")]
        )
        self.assertEqual(result["status"], status.ALL_SKIPPED)
        self.assertEqual(result["skipped"], ["//a:one", "//b:two"])

    def test_one_result_alongside_a_skip_is_not_benign(self):
        # A target really ran, so a missing report means something went wrong
        # with the report, not that there was nothing to measure.
        result = status.classify([skipped_event("//a:one"), completed_event("//b:two")])
        self.assertEqual(result["status"], status.HAS_RESULTS)
        self.assertEqual(result["produced"], ["//b:two"])

    def test_test_result_counts_as_a_result(self):
        result = status.classify([test_result_event("//a:one")])
        self.assertEqual(result["status"], status.HAS_RESULTS)

    def test_failed_completion_is_not_a_result_but_is_not_benign_either(self):
        # An unsuccessful completion with no skip is the ordinary build-failure
        # case; it must stay unknown so the caller keeps failing closed.
        result = status.classify([completed_event("//a:one", success=False)])
        self.assertEqual(result["status"], status.UNKNOWN)

    def test_empty_stream_is_unknown(self):
        self.assertEqual(status.classify([])["status"], status.UNKNOWN)
        self.assertEqual(status.classify(["", "  "])["status"], status.UNKNOWN)

    def test_unparseable_stream_is_unknown(self):
        self.assertEqual(status.classify(["not json"])["status"], status.UNKNOWN)

    def test_partial_trailing_line_does_not_hide_a_skip(self):
        # A run killed mid-write leaves a truncated final line; the completed
        # events before it still classify.
        result = status.classify([skipped_event("//a:one"), '{"id": {"targetCom'])
        self.assertEqual(result["status"], status.ALL_SKIPPED)

    def test_non_object_json_lines_are_ignored(self):
        self.assertEqual(status.classify(["[1,2,3]", "null"])["status"], status.UNKNOWN)

    def test_missing_file_is_unknown(self):
        self.assertEqual(status.main(["prog", "/nonexistent/bep.json"]), 0)


if __name__ == "__main__":
    unittest.main()
