import assert from "node:assert/strict";
import test from "node:test";

import {
  kExpectedSchedulerPerfCasesByPhase,
  kExpectedSchedulerPerfMeasurementsByPhase,
  schedulerPerfRunFinished,
  validateSchedulerPerfReport,
} from "./scheduler-perf-report.mjs";

function validReport(phase) {
  const results = [{
    type: "metadata",
    schema: 1,
    phase,
    workers: 2,
    requested_workers: 2,
    busy_rounds_per_ns: 1,
  }];
  for (const expected of kExpectedSchedulerPerfMeasurementsByPhase[phase]) {
    results.push(expected.workload === "W5" ? {
      type: "measurement", schema: 1, ...expected,
      value: 1, p99: 2, maximum: 3, samples: 10_000, idle_cpu_percent_of_core: null,
    } : {
      type: "measurement", schema: 1, ...expected,
      ...(expected.case === "join_unstolen" ? { held_workers: 2 } : {}),
      value: 2, minimum: 1, maximum: 3, repetitions: 15,
    });
  }
  return {
    results,
    errors: [],
    stderr: [],
    exitStatus: 0,
    complete: { type: "complete", schema: 1, phase, workers: 2, cases: results.length - 1 },
  };
}

test("accepts every complete informational phase without judging its values", () => {
  for (const [phase, workloads] of Object.entries(kExpectedSchedulerPerfCasesByPhase)) {
    const expected = Object.values(workloads).reduce((sum, count) => sum + count, 0);
    assert.equal(
      validateSchedulerPerfReport(validReport(phase), phase).measurements.length,
      expected,
    );
  }
});

test("the unstolen join requires every scheduler worker to be held", () => {
  for (const held of [undefined, 0, 1, 3]) {
    const report = validReport("core");
    const localJoin = report.results.find((row) => row.case === "join_unstolen");
    localJoin.held_workers = held;
    assert.throws(() => validateSchedulerPerfReport(report, "core"), /unstolen join/);
  }
});

test("rejects missing, duplicate, erroneous, or shortened workload records", () => {
  for (const mutate of [
    (report) => report.results.pop(),
    (report) => report.results.push({ ...report.results[1] }),
    (report) => report.errors.push("module failed"),
    (report) => { report.results.find((record) => record.workload === "W5").samples = 100; },
  ]) {
    const report = validReport("w5_external");
    mutate(report);
    assert.throws(() => validateSchedulerPerfReport(report, "w5_external"));
  }
});

test("rejects a report from the wrong phase or W5 selector", () => {
  assert.throws(() => validateSchedulerPerfReport(validReport("w5_local"), "w5_external"));
  const report = validReport("w5_external");
  report.results[1].case = "local_push";
  assert.throws(() => validateSchedulerPerfReport(report, "w5_external"));
});

test("waits through an early completion record and rejects a later nonzero exit", () => {
  const report = validReport("core");
  report.exitStatus = null;
  assert.equal(schedulerPerfRunFinished(report), false);
  assert.throws(() => validateSchedulerPerfReport(report, "core"));

  report.exitStatus = 1;
  report.errors.push("module exited 1");
  assert.equal(schedulerPerfRunFinished(report), true);
  assert.throws(() => validateSchedulerPerfReport(report, "core"));
});

test("a clean exit still requires a genuine completion record", () => {
  const report = validReport("core");
  report.complete = null;
  assert.equal(schedulerPerfRunFinished(report), true);
  assert.throws(() => validateSchedulerPerfReport(report, "core"));
});

test("rejects substituted identities, metrics, modes, units, and unknown records", () => {
  for (const mutate of [
    (report) => { report.results[1].case = "spawn_join_k_2"; },
    (report) => { report.results[1].mode = "non_worker"; },
    (report) => { report.results[1].metric = "throughput"; },
    (report) => { report.results[1].unit = "ns"; },
    (report) => { report.results.push({ type: "summary", schema: 1 }); },
  ]) {
    const report = validReport("core");
    mutate(report);
    assert.throws(() => validateSchedulerPerfReport(report, "core"));
  }
});

test("rejects invalid metadata and unordered or non-finite ranges", () => {
  for (const mutate of [
    (report) => { report.results[0].schema = 2; },
    (report) => { report.results[0].phase = "w5_local"; },
    (report) => { report.results[0].requested_workers = 1; },
    (report) => { report.results[0].workers = 1; },
    (report) => { report.complete.schema = 2; },
    (report) => { report.complete.workers = 1; },
    (report) => { report.complete.cases -= 1; },
    (report) => { report.results[1].minimum = 3; },
    (report) => { report.results[1].maximum = Number.POSITIVE_INFINITY; },
  ]) {
    const report = validReport("core");
    mutate(report);
    assert.throws(() => validateSchedulerPerfReport(report, "core"));
  }

  const wake = validReport("w5_external");
  wake.results[1].p99 = 4;
  assert.throws(() => validateSchedulerPerfReport(wake, "w5_external"));
});
