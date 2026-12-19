function measurement(workload, caseName, mode, metric, unit) {
  return Object.freeze({ workload, case: caseName, mode, metric, unit });
}

function frozenMeasurements(records) {
  return Object.freeze(records);
}

const coreMeasurements = frozenMeasurements([
  ...[1, 64, 4096].map((tasks) =>
    measurement("W1", `spawn_join_k_${tasks}`, "adopted", "time_per_task", "ns_per_task")
  ),
  measurement("W1", "join_unstolen", "adopted", "time_per_join", "ns_per_join"),
  measurement("W1", "join_stolen", "adopted", "time_per_join", "ns_per_join"),
  ...[5, 25, 100].flatMap((bodyNs) =>
    ["auto", "1", "16", "256", "4096"].map((grain) =>
      measurement(
        "W2",
        `body_${bodyNs}_grain_${grain}`,
        "adopted",
        "throughput",
        "items_per_second",
      )
    )
  ),
  ...[200, 622, 1000, 4425, 5137].flatMap((elements) =>
    [1000, 5000].flatMap((bodyNs) =>
      ["serial", "non_worker", "adopted"].map((mode) =>
        measurement("W8", `elements_${elements}_body_${bodyNs}`, mode, "pass_time", "ns")
      )
    )
  ),
]);

export const kExpectedSchedulerPerfMeasurementsByPhase = Object.freeze({
  core: coreMeasurements,
  w5_external: frozenMeasurements([
    measurement("W5", "external", "editor", "wake_latency", "ns"),
  ]),
  w5_local: frozenMeasurements([
    measurement("W5", "local_push", "editor", "wake_latency", "ns"),
  ]),
});

function workloadCounts(records) {
  const counts = {};
  for (const record of records) counts[record.workload] = (counts[record.workload] ?? 0) + 1;
  return Object.freeze(counts);
}

export const kExpectedSchedulerPerfCasesByPhase = Object.freeze(Object.fromEntries(
  Object.entries(kExpectedSchedulerPerfMeasurementsByPhase)
    .map(([phase, records]) => [phase, workloadCounts(records)]),
));

function requireRecord(condition, message) {
  if (!condition) throw new Error(message);
}

function identity(record) {
  return `${record.workload}/${record.case}/${record.mode}`;
}

function requireFiniteNonnegative(record, fields) {
  for (const field of fields) {
    requireRecord(
      Number.isFinite(record[field]) && record[field] >= 0,
      `${field} is not finite and nonnegative: ${JSON.stringify(record)}`,
    );
  }
}

/** True only after a clean runtime exit or an explicit module error; completion alone is partial. */
export function schedulerPerfRunFinished(report) {
  return Boolean(
    report
      && (report.exitStatus === 0 || (Array.isArray(report.errors) && report.errors.length > 0)),
  );
}

/** Validates correctness and completeness only; measured values have no pass/fail threshold. */
export function validateSchedulerPerfReport(report, phase) {
  const expectedMeasurements = kExpectedSchedulerPerfMeasurementsByPhase[phase];
  requireRecord(expectedMeasurements, `unknown scheduler benchmark phase: ${phase}`);
  requireRecord(report && typeof report === "object", "scheduler report is missing");
  requireRecord(report.exitStatus === 0, `scheduler runtime exit was ${report.exitStatus}`);
  requireRecord(
    Array.isArray(report.errors) && report.errors.length === 0,
    `scheduler module errors: ${JSON.stringify(report.errors)}`,
  );
  requireRecord(
    report.complete?.type === "complete" && report.complete.schema === 1,
    "scheduler completion record is missing or invalid",
  );
  requireRecord(report.complete.phase === phase, "scheduler completion phase is wrong");
  requireRecord(report.complete.workers === 2, "scheduler completion worker count is wrong");
  requireRecord(
    report.complete.cases === expectedMeasurements.length,
    "scheduler completion case count is wrong",
  );
  requireRecord(Array.isArray(report.results), "scheduler results are missing");

  const metadata = [];
  const measurements = [];
  for (const record of report.results) {
    requireRecord(record && typeof record === "object", "scheduler result is not a record");
    if (record.type === "metadata") metadata.push(record);
    else if (record.type === "measurement") measurements.push(record);
    else throw new Error(`unexpected scheduler result: ${JSON.stringify(record)}`);
  }
  requireRecord(metadata.length === 1, "scheduler report must contain exactly one metadata record");
  requireRecord(
    metadata[0].schema === 1 && metadata[0].phase === phase,
    "scheduler metadata schema or phase is wrong",
  );
  requireRecord(
    metadata[0].workers === 2 && metadata[0].requested_workers === 2,
    "scheduler metadata does not identify two requested and actual editor workers",
  );
  requireRecord(
    Number.isFinite(metadata[0].busy_rounds_per_ns) && metadata[0].busy_rounds_per_ns > 0,
    "busy-body calibration is invalid",
  );

  const remaining = new Map(expectedMeasurements.map((record) => [identity(record), record]));
  for (const record of measurements) {
    const key = identity(record);
    const expected = remaining.get(key);
    requireRecord(
      record.schema === 1 && expected,
      `unexpected measurement: ${JSON.stringify(record)}`,
    );
    requireRecord(
      record.metric === expected.metric && record.unit === expected.unit,
      `measurement metric or unit is wrong for ${key}`,
    );
    if (record.workload === "W1" && record.case === "join_unstolen") {
      requireRecord(
        record.held_workers === report.complete.workers,
        "the unstolen join requires every scheduler worker to be held",
      );
    }
    remaining.delete(key);
    if (record.workload === "W5") {
      requireFiniteNonnegative(record, ["value", "p99", "maximum"]);
      requireRecord(
        record.value <= record.p99 && record.p99 <= record.maximum,
        `W5 percentile range is unordered: ${JSON.stringify(record)}`,
      );
      requireRecord(record.samples === 10_000, "W5 is not the design's 10,000-sample workload");
      requireRecord(
        record.idle_cpu_percent_of_core === null,
        "browser W5 must not invent unavailable process CPU accounting",
      );
    } else {
      requireFiniteNonnegative(record, ["value", "minimum", "maximum"]);
      requireRecord(
        record.minimum <= record.value && record.value <= record.maximum,
        `measurement range is unordered: ${JSON.stringify(record)}`,
      );
      requireRecord(record.repetitions === 15, `${record.workload} needs 15 repetitions`);
    }
  }
  requireRecord(
    remaining.size === 0,
    `scheduler measurements are missing: ${JSON.stringify([...remaining.keys()])}`,
  );
  requireRecord(
    measurements.length === report.complete.cases,
    "completion count differs from the measurements",
  );
  return { metadata: metadata[0], measurements };
}
