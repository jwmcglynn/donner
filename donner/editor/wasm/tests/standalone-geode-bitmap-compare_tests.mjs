import assert from "node:assert/strict";
import fs from "node:fs";
import { createRequire } from "node:module";
import path from "node:path";
import { test } from "node:test";
import { PNG } from "pngjs";

import {
  assertCallerProtocolFilesUnchanged,
  kCompletedReport,
  writeCallerProtocolFiles,
  writeIncompleteComparators,
} from "./incomplete-comparators.mjs";

const require = createRequire(import.meta.url);
assert.ok(process.env.DONNER_STANDALONE_GEODE_BITMAP_COMPARE, "Bazel must provide the helper");
assert.ok(process.env.DONNER_BROWSER_GOLDEN_COMPARE, "Bazel must provide the native comparator");
assert.ok(process.env.TEST_TMPDIR, "Bazel must provide sandbox scratch space");
assert.ok(process.env.TEST_UNDECLARED_OUTPUTS_DIR, "Bazel must retain comparison evidence");
const { compareStandaloneGeodeBitmaps } = require(
  path.resolve(process.env.DONNER_STANDALONE_GEODE_BITMAP_COMPARE),
);
const comparator = process.env.DONNER_BROWSER_GOLDEN_COMPARE;
const evidence = fs.mkdtempSync(
  path.join(process.env.TEST_UNDECLARED_OUTPUTS_DIR, "standalone-geode-bitmap-compare-"),
);
const kDescription = "the renderer output must match the committed golden";

/** The calling test's environment with every googletest selection setting pointing elsewhere. */
function setup(name) {
  const outputDirectory = path.join(evidence, name);
  fs.mkdirSync(outputDirectory);
  const caller = writeCallerProtocolFiles(outputDirectory);
  const environment = { ...process.env };
  for (const key of Object.keys(environment)) {
    if (key.startsWith("GTEST_") || key.startsWith("TESTBRIDGE_")) delete environment[key];
  }
  Object.assign(environment, caller.settings, {
    TEST_UNDECLARED_OUTPUTS_DIR: outputDirectory,
    DONNER_BROWSER_COMPARE_MODE: "invalid-inherited-mode",
    DONNER_EXPECTED_PNG: path.join(outputDirectory, "inherited-expected.png"),
    GTEST_FILTER: "NoSuchSuite.NoSuchCase",
    GTEST_REPEAT: "0",
    GTEST_TOTAL_SHARDS: "4",
    GTEST_SHARD_INDEX: "3",
    GTEST_LIST_TESTS: "1",
    GTEST_OUTPUT: `json:${caller.report}`,
    TESTBRIDGE_TEST_ONLY: "NoSuchSuite.NoSuchCase",
  });
  return { outputDirectory, environment, callerFiles: caller.files };
}

/** Writes an authored PNG; `seed` changes every pixel. */
function writePng(file, seed, width = 16, height = 12) {
  const data = Buffer.alloc(width * height * 4);
  for (let index = 0; index < data.length; index += 4) {
    const pixel = index / 4;
    data[index] = (seed * 37 + pixel * 5) % 256;
    data[index + 1] = (seed * 53 + pixel * 3) % 256;
    data[index + 2] = (seed * 71 + pixel) % 256;
    data[index + 3] = 255;
  }
  fs.writeFileSync(file, PNG.sync.write({ width, height, data }));
  assert.deepEqual(PNG.sync.read(fs.readFileSync(file)).data, data);
  return file;
}

/** Asserts that `reportPath` holds the comparator's report of one completed comparison. */
function assertCompletedReport(reportPath, failures) {
  const report = JSON.parse(fs.readFileSync(reportPath, "utf8"));
  assert.deepEqual([report.tests, report.failures, report.disabled, report.errors], [
    1,
    failures,
    0,
    0,
  ]);
  const record = report.testsuites[0].testsuite[0];
  assert.deepEqual([record.classname, record.name, record.status, record.result], [
    "StandaloneGeodeBrowserPngCompare",
    "CanvasMatchesGolden",
    "RUN",
    "COMPLETED",
  ]);
}

/** Returns `expectedError` with the helper's `description: ` prefix in front of its message. */
function withDescription(expectedError) {
  const message = expectedError.message.source.replace(/^\^/, "");
  return { message: new RegExp(`^${kDescription}: ${message}`) };
}

for (const mode of ["golden", "presented_canvas", "cross_engine_reference"]) {
  const comparison = (actual, reference) =>
    mode === "golden"
      ? { DONNER_ACTUAL_PNG: actual, DONNER_GOLDEN_PNG: reference }
      : {
        DONNER_BROWSER_COMPARE_MODE: mode,
        DONNER_ACTUAL_PNG: actual,
        DONNER_EXPECTED_PNG: reference,
      };

  test(`${mode}: identical images match through the native comparator`, () => {
    const context = setup(`${mode}-match`);
    const actual = writePng(path.join(context.outputDirectory, "actual.png"), 1);
    const reference = writePng(path.join(context.outputDirectory, "reference.png"), 1);
    const reportPath = path.join(context.outputDirectory, "report.json");
    fs.writeFileSync(reportPath, JSON.stringify({ stale: true }));
    const result = compareStandaloneGeodeBitmaps(
      kDescription,
      comparator,
      reportPath,
      comparison(actual, reference),
      context.environment,
    );
    assert.equal(result.matched, true, result.detail);
    assertCompletedReport(reportPath, 0);
    assertCallerProtocolFilesUnchanged(context.callerFiles);
  });

  test(`${mode}: different images do not match`, () => {
    const context = setup(`${mode}-mismatch`);
    const width = mode === "cross_engine_reference" ? 24 : 16;
    const height = mode === "cross_engine_reference" ? 16 : 12;
    const actual = writePng(path.join(context.outputDirectory, "actual.png"), 1, width, height);
    const reference = writePng(
      path.join(context.outputDirectory, "reference.png"),
      2,
      width,
      height,
    );
    const reportPath = path.join(context.outputDirectory, "report.json");
    const result = compareStandaloneGeodeBitmaps(
      kDescription,
      comparator,
      reportPath,
      comparison(actual, reference),
      context.environment,
    );
    assert.equal(result.matched, false, result.detail);
    assertCompletedReport(reportPath, 1);
    assertCallerProtocolFilesUnchanged(context.callerFiles);
  });
}

const kIncompleteComparators = writeIncompleteComparators(
  fs.mkdtempSync(path.join(process.env.TEST_TMPDIR, "incomplete-comparator-")),
);

for (const { behavior, comparator: incomplete, expectedError } of kIncompleteComparators) {
  test(`a comparator that ${behavior} fails the comparison with its description`, () => {
    const context = setup(`incomplete-${path.basename(incomplete, ".sh")}`);
    const actual = writePng(path.join(context.outputDirectory, "actual.png"), 1);
    const reportPath = path.join(context.outputDirectory, "report.json");
    // A completed report from an earlier run must not stand in for this one.
    fs.writeFileSync(reportPath, JSON.stringify(kCompletedReport));
    assert.throws(
      () =>
        compareStandaloneGeodeBitmaps(kDescription, incomplete, reportPath, {
          DONNER_ACTUAL_PNG: actual,
          DONNER_GOLDEN_PNG: actual,
        }, context.environment),
      withDescription(expectedError),
    );
    assertCallerProtocolFilesUnchanged(context.callerFiles);
  });
}

test("the comparator starts from the environment the caller passes", () => {
  const context = setup("inherited-environment");
  // A stand-in comparator that records one inherited setting the runner keeps, then reports one
  // completed, passing comparison.
  const recorded = path.join(context.outputDirectory, "recorded-setting");
  const report = path.join(context.outputDirectory, "stand-in-report.json");
  fs.writeFileSync(report, JSON.stringify(kCompletedReport));
  const standIn = path.join(context.outputDirectory, "recording-comparator.sh");
  fs.writeFileSync(standIn, [
    "#!/bin/sh",
    `printf '%s' "$DONNER_CALLER_SETTING" > '${recorded}'`,
    "for arg in \"$@\"; do",
    `  case "$arg" in --gtest_output=json:*) cp '${report}' "\${arg#*json:}" ;; esac`,
    "done",
    "exit 0",
    "",
  ].join("\n"), { mode: 0o755 });
  const result = compareStandaloneGeodeBitmaps(
    kDescription,
    standIn,
    path.join(context.outputDirectory, "report.json"),
    { DONNER_ACTUAL_PNG: "unused.png", DONNER_GOLDEN_PNG: "unused.png" },
    { ...context.environment, DONNER_CALLER_SETTING: "from the caller" },
  );
  assert.equal(result.matched, true, result.detail);
  assert.equal(fs.readFileSync(recorded, "utf8"), "from the caller");
});
