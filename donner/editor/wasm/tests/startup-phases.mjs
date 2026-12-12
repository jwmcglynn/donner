/**
 * Startup phase marks for browser cases that open the editor.
 *
 * A case that ends at its deadline is reported by the wait it was in when the deadline arrived.
 * When the time went somewhere else, that report names the wrong thing: a case that spent all but
 * a second of its budget before it ever navigated still fails "waiting for the first frame",
 * because that is the first wait the remaining second could not cover. These marks record when
 * each startup phase began, on the Node clock in epoch milliseconds, so the startup waits can name
 * a pre-navigation stall as one and the failure evidence can show where the budget went.
 *
 * Diagnostics only: recording a mark is one clock read, and nothing here waits or decides whether
 * a case passes.
 *
 * Plain JavaScript with no module-only features beyond `export`, so Playwright can load it from a
 * TypeScript spec and Node's test runner can load it directly.
 */

/** Startup phases in the order a case passes through them. */
export const kStartupPhases = Object.freeze([
  // The case's first beforeEach hook, before the page fixture is set up. In a worker's first case
  // this also precedes the browser launch, which Playwright does not charge to the case's budget.
  "testStart",
  // The case body reached openEditor, so its fixtures were ready.
  "openEditor",
  "gotoStart",
  "gotoEnd",
  "wasmStartAllowed",
  "firstFrameWaitStart",
  "firstFramePresented",
]);

/**
 * Share of the case's budget that may pass before navigation before the startup waits name the
 * stall. Every observed run reached navigation within a few seconds of the 30 s budget.
 */
export const kPreNavigationStallShare = 0.5;

const seconds = (ms) => `${(ms / 1000).toFixed(1)} s`;

/**
 * Where a case's startup time went, from its phase marks.
 *
 * @param {Record<string, number>} marks Phase name to epoch milliseconds; `firstCaseInWorker` is
 *   1 when no case of the worker had used the page before this one, so its marks may include the
 *   browser launch.
 * @param {number} budgetMs The case's timeout.
 * @param {{navigationTimeOrigin?: number | null, now?: number}} [options] The page's
 *   `performance.timeOrigin` when the page answered, and the time of the report.
 * @returns {{budgetMs: number, firstCaseInWorker: boolean, sinceTestStartMs: Record<string, number>,
 *   navigationTimeOriginMs: number | null, preNavigationMs: number | null,
 *   preNavigationStall: boolean, reportedAtMs: number | null}}
 */
export function startupPhaseReport(marks, budgetMs, options = {}) {
  const start = marks.testStart;
  const since = (time) =>
    Number.isFinite(start) && Number.isFinite(time) ? Math.round((time - start) * 10) / 10 : null;
  const sinceTestStartMs = {};
  for (const phase of kStartupPhases) {
    const value = since(marks[phase]);
    if (value !== null) sinceTestStartMs[phase] = value;
  }
  const reportedAtMs = since(options.now ?? Date.now());
  // A case that reached openEditor but never navigated spent everything up to the report before
  // navigation. Without an openEditor mark the case navigates by other means, which these marks
  // do not see, so nothing is said about its navigation.
  const preNavigationMs = sinceTestStartMs.gotoStart
    ?? (sinceTestStartMs.openEditor === undefined ? null : reportedAtMs);
  return {
    budgetMs,
    firstCaseInWorker: marks.firstCaseInWorker === 1,
    sinceTestStartMs,
    navigationTimeOriginMs: since(options.navigationTimeOrigin ?? null),
    preNavigationMs,
    // A budget of zero (no timeout, as under a debugger) has no stall to name.
    preNavigationStall: budgetMs > 0 && preNavigationMs !== null
      && preNavigationMs >= budgetMs * kPreNavigationStallShare,
    reportedAtMs,
  };
}

/**
 * The sentence that names a pre-navigation stall, or null when navigation started in time.
 *
 * @param {ReturnType<typeof startupPhaseReport>} report
 * @returns {string | null}
 */
export function describePreNavigationStall(report) {
  if (!report.preNavigationStall) return null;
  const { sinceTestStartMs: phases } = report;
  const split = `test start to openEditor ${seconds(phases.openEditor)}`
    + (phases.gotoStart === undefined
      ? ", navigation never started"
      : `, openEditor to navigation ${seconds(phases.gotoStart - phases.openEditor)}`);
  // Without a page case before it, the case may have launched the browser, which Playwright does
  // not charge to its budget, so its figure is only an upper bound.
  const bound = report.firstCaseInWorker ? "up to " : "";
  const launch = report.firstCaseInWorker
    ? "; the worker's first page case, so this may include the browser launch the budget does not"
      + " count"
    : "";
  return `pre-navigation stall: ${bound}${seconds(report.preNavigationMs)} of the`
    + ` ${seconds(report.budgetMs)} test budget passed before navigation started (${split}${launch})`;
}

/**
 * A startup wait's message: the wait's own message, led by the pre-navigation stall when one
 * consumed the budget the wait is about to run in.
 *
 * @param {Record<string, number>} marks Phase name to epoch milliseconds.
 * @param {number} budgetMs The case's timeout.
 * @param {string} waitMessage What the wait expects.
 * @param {number} [now] When the wait starts, epoch milliseconds.
 * @returns {string}
 */
export function startupWaitMessage(marks, budgetMs, waitMessage, now = Date.now()) {
  const report = startupPhaseReport(marks, budgetMs, { now });
  const stall = describePreNavigationStall(report);
  if (stall === null || report.reportedAtMs === null) return waitMessage;
  return `${stall}; ${seconds(Math.max(0, budgetMs - report.reportedAtMs))} of the budget was`
    + ` left when this wait started: ${waitMessage}`;
}

/** Browser GPU acquisition trace prefix (`library_donner_gpu.js`). */
export const kGpuTracePrefix = "[Geode/browser/gpu-trace]";
/** Browser GPU acquisition failure prefix (`GeodeBrowserRoot.cc`, `GeodeDevice.cc`). */
export const kGpuAcquirePrefix = "[Geode/browser/acquire]";

/**
 * Parse whitespace-separated `key=value` tokens following `prefix` in a console line.
 *
 * @param {string} line
 * @param {string} prefix
 * @returns {Record<string, string> | null}
 */
function parsePrefixedFields(line, prefix) {
  if (typeof line !== "string") return null;
  const index = line.indexOf(prefix);
  if (index === -1) return null;
  const fields = {};
  const rest = line.slice(index + prefix.length).trim();
  if (rest.length === 0) return fields;
  for (const token of rest.split(/\s+/)) {
    const eq = token.indexOf("=");
    if (eq > 0) {
      fields[token.slice(0, eq)] = token.slice(eq + 1);
    }
  }
  return fields;
}

/**
 * Classify a browser session's GPU state from its `[Geode/browser/gpu-trace]` and
 * `[Geode/browser/acquire]` console lines.
 *
 * @param {readonly string[]} [traceLines]
 * @param {readonly string[]} [acquireLines]
 * @returns {{
 *   category: "healthy" | "slow_acquisition" | "unanswered_request" | "adapter_unavailable"
 *     | "acquisition_rejected" | "device_lost" | "page_crashed" | "unknown",
 *   adapter: {vendor: string, architecture: string, device: string, description: string,
 *     fallback: boolean} | null,
 *   lateSettlement: boolean,
 *   stillPending: boolean,
 *   deviceLostReason: string | null,
 *   pageCrashed: boolean,
 *   acquireOutcome: string | null,
 * }}
 */
export function classifyGpuSession(traceLines = [], acquireLines = []) {
  let adapter = null;
  let adapterNull = false;
  let deviceReady = false;
  let deviceNull = false;
  let lateSettlement = false;
  let stillPending = false;
  let requestFailure = null;
  let deviceLostReason = null;
  let pageCrashed = false;
  let acquireOutcome = null;

  for (const line of traceLines ?? []) {
    const fields = parsePrefixedFields(line, kGpuTracePrefix);
    if (fields === null) continue;
    const { step, outcome } = fields;
    if (step === "page" && outcome === "crashed") {
      pageCrashed = true;
      continue;
    }
    if (step === "device" && outcome === "lost") {
      deviceLostReason = fields.reason || "unknown";
      continue;
    }
    if (step === "request" && outcome === "still_pending") {
      stillPending = true;
      continue;
    }
    if (fields.late === "1") {
      lateSettlement = true;
    }
    if (step === "adapter") {
      if (outcome === "ready") {
        adapter = {
          vendor: fields.vendor ?? "",
          architecture: fields.architecture ?? "",
          device: fields.device ?? "",
          description: fields.description ?? "",
          fallback: fields.fallback === "1",
        };
      } else if (outcome === "null") {
        adapterNull = true;
      }
    } else if (step === "device") {
      if (outcome === "ready") {
        deviceReady = true;
      } else if (outcome === "null") {
        deviceNull = true;
      }
    } else if (step === "request" && outcome) {
      requestFailure = outcome;
    }
  }

  for (const line of acquireLines ?? []) {
    const fields = parsePrefixedFields(line, kGpuAcquirePrefix);
    if (fields === null || !fields.outcome) continue;
    // Keep the first specific acquisition outcome; GeodeDevice logs `construction_failed` after
    // GeodeBrowserRoot has already reported the root cause (e.g. `deadline_pending`).
    if (acquireOutcome === null || acquireOutcome === "construction_failed") {
      acquireOutcome = fields.outcome;
    }
  }

  let category = "unknown";
  if (pageCrashed) {
    category = "page_crashed";
  } else if (deviceLostReason !== null) {
    category = "device_lost";
  } else if (
    adapterNull
    || requestFailure === "adapter_null"
    || acquireOutcome === "adapter_null"
    || acquireOutcome === "api_unavailable"
  ) {
    category = "adapter_unavailable";
  } else if (
    deviceNull
    || requestFailure !== null
    || (acquireOutcome !== null && acquireOutcome !== "deadline_pending")
  ) {
    category = "acquisition_rejected";
  } else if ((stillPending || acquireOutcome === "deadline_pending") && !deviceReady) {
    category = "unanswered_request";
  } else if (lateSettlement || ((stillPending || acquireOutcome === "deadline_pending") && deviceReady)) {
    category = "slow_acquisition";
  } else if (deviceReady) {
    category = "healthy";
  }

  return {
    category,
    adapter,
    lateSettlement,
    stillPending,
    deviceLostReason,
    pageCrashed,
    acquireOutcome,
  };
}
