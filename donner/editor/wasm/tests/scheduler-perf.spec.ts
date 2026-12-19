import { expect, test } from "@playwright/test";

import {
  schedulerPerfRunFinished,
  validateSchedulerPerfReport,
} from "./scheduler-perf-report.mjs";

const schedulerPerfPhase = process.env.DONNER_SCHEDULER_PERF_PHASE;
if (!schedulerPerfPhase) {
  throw new Error("DONNER_SCHEDULER_PERF_PHASE was not supplied by the Bazel test target");
}
const w5Phase = schedulerPerfPhase === "w5_external" || schedulerPerfPhase === "w5_local";
const workloadHangGuardMs = w5Phase ? 1_680_000 : 540_000;

test(`threaded editor scheduler ${schedulerPerfPhase} measurements`, async ({ page, browser }, testInfo) => {
  const baseUrl = process.env.DONNER_WASM_BASE_URL;
  if (!baseUrl) throw new Error("DONNER_WASM_BASE_URL was not supplied by the test server");
  const consoleLines: string[] = [];
  page.on("console", (message) => {
    const text = message.text().slice(0, 4096);
    if (consoleLines.length === 512) consoleLines.shift();
    consoleLines.push(`${message.type()}: ${text}`);
    if (message.type() === "error" || text.startsWith("DONNER_SCHEDULER_PERF")) {
      console.log(`scheduler_wasm_browser_${message.type()}=${text}`);
    }
  });
  await page.goto(`${baseUrl}/scheduler-perf.html?phase=${encodeURIComponent(schedulerPerfPhase)}`);

  // This is a hang guard for the design's 10,000 idle-gap W5 samples, not a latency gate.
  let waitFailure = "";
  try {
    await page.waitForFunction(
      () => {
        const state = globalThis as typeof globalThis & {
          DonnerSchedulerPerf?: { complete?: object; errors: string[]; exitStatus: number | null };
        };
        const report = state.DonnerSchedulerPerf;
        return report && (report.exitStatus === 0 || report.errors.length > 0);
      },
      undefined,
      { timeout: workloadHangGuardMs },
    );
  } catch (error) {
    waitFailure = error instanceof Error ? error.message : String(error);
  }
  let observed;
  try {
    observed = await page.evaluate(() => {
      const state = globalThis as typeof globalThis & { DonnerSchedulerPerf?: object };
      return {
        crossOriginIsolated: globalThis.crossOriginIsolated,
        hasSharedArrayBuffer: typeof globalThis.SharedArrayBuffer === "function",
        report: state.DonnerSchedulerPerf ?? null,
      };
    });
  } catch (error) {
    observed = {
      crossOriginIsolated: false,
      hasSharedArrayBuffer: false,
      report: null,
      evaluationError: error instanceof Error ? error.message : String(error),
    };
  }
  const evidence = {
    browserVersion: browser.version(),
    console: consoleLines,
    crossOriginIsolated: observed.crossOriginIsolated,
    report: observed.report,
    waitFailure,
  };
  await testInfo.attach(`scheduler-wasm-perf-${schedulerPerfPhase}.json`, {
    body: Buffer.from(`${JSON.stringify(evidence, null, 2)}\n`),
    contentType: "application/json",
  });
  console.log(`scheduler_wasm_perf=${JSON.stringify(evidence)}`);
  if (waitFailure) throw new Error(`scheduler workload hang guard fired: ${waitFailure}`);
  expect(observed.crossOriginIsolated).toBe(true);
  expect(observed.hasSharedArrayBuffer).toBe(true);
  expect(schedulerPerfRunFinished(observed.report)).toBe(true);
  validateSchedulerPerfReport(observed.report, schedulerPerfPhase);
});
