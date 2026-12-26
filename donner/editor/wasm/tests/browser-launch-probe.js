// Global setup for the Bazel browser lanes: launch and warm each project's browser once before
// any case.
//
// Playwright launches a browser per worker and relaunches it after a failed case, each launch with
// its own timeout. A browser that cannot start at all (a broken archive, a host that refuses the
// GPU process, a sandbox that blocks the binary) therefore failed every case of a lane one launch
// timeout at a time, and a lane with enough cases ran into the Bazel test timeout before it said
// why. On macOS, browser helper `.app` bundles (Renderer, GPU, Network) are also not `execve`'d
// and validated by `syspolicyd`/Gatekeeper until the first page and command execute, which would
// otherwise charge cold helper startup to the first test case's per-test timeout.
//
// One probe here launches the browser, opens a blank page, runs a minimal first-command round-trip
// (`setViewportSize` and `goto("about:blank")`), and closes it cleanly with distinct phase
// attribution (`launch`, `newPage`, `setViewportSize`, `goto`, `close`) on any error or timeout.
// The cases still launch their own browsers with their own options.
const { kBrowserLaunchTimeoutMs } = require("./test-timing.cjs");

const kTimedOut = Symbol("timeout");
const kWarmupViewport = { width: 64, height: 64 };
const kWarmupUrl = "about:blank";

/**
 * The launch timeout a probe uses: never shorter than the launch a case gets. A project that sets
 * none keeps Playwright's default (undefined), 0 keeps no limit, and any other value is raised to
 * the cold-launch allowance every Bazel lane shares.
 *
 * @param {number | undefined} timeout The project's own `launchOptions.timeout`.
 * @returns {number | undefined}
 */
function probeLaunchTimeout(timeout) {
  if (timeout === undefined || timeout === 0) return timeout;
  return Math.max(timeout, kBrowserLaunchTimeoutMs);
}

/**
 * The launches to probe: one per distinct browser and launch configuration among the projects.
 * Every project is probed: no target filters the projects of a probed config
 * (browser-matrix.spec.mjs).
 *
 * @param {{ projects: Array<{ name: string, use: Record<string, unknown> }> }} config The
 *     resolved Playwright config that global setup receives.
 * @returns {Array<{ browserName: string, projects: string[], options: Record<string, unknown> }>}
 */
function launchProbes(config) {
  const probes = new Map();
  for (const project of config.projects) {
    const use = project.use ?? {};
    const browserName = use.browserName ?? "chromium";
    const launchOptions = use.launchOptions ?? {};
    const options = {
      ...launchOptions,
      ...(use.channel === undefined ? {} : { channel: use.channel }),
      // As Playwright resolves it for a case: the project's `headless` wins over a launch option.
      headless: use.headless ?? launchOptions.headless ?? true,
    };
    const timeout = probeLaunchTimeout(launchOptions.timeout);
    if (timeout === undefined) delete options.timeout;
    else options.timeout = timeout;
    const key = JSON.stringify([browserName, options]);
    const probe = probes.get(key) ?? { browserName, projects: [], options };
    probe.projects.push(project.name || "(default)");
    probes.set(key, probe);
  }
  return [...probes.values()];
}

/**
 * The launch error's full text. Playwright puts the useful part after the first line: the "Call
 * log" of the launch steps and the browser's own output (a sandbox refusal, a crash, a missing
 * library). Setup ends before any case runs, so this message is the only place that evidence
 * reaches the test log; none of it is cut.
 */
function launchErrorText(error) {
  return String(error?.message ?? error);
}

function describeTimeout(timeout) {
  if (timeout === undefined) return "Playwright's default launch timeout";
  if (timeout === 0) return "no launch timeout";
  return `launch timeout ${timeout} ms`;
}

/** Resolves to `kTimedOut` when `work` has not settled within `timeoutMs`. */
async function bounded(work, timeoutMs) {
  // Attach a noop rejection handler so a rejection arriving after the timeout wins Promise.race
  // (for example, closing a browser after a warm-up step timed out) does not surface as an
  // unhandled rejection.
  const settled = Promise.resolve(work);
  settled.catch(() => {});
  if (timeoutMs <= 0) return kTimedOut;
  let timer;
  try {
    return await Promise.race([
      settled,
      new Promise((resolve) => {
        timer = setTimeout(() => resolve(kTimedOut), timeoutMs);
      }),
    ]);
  } finally {
    clearTimeout(timer);
  }
}

/**
 * Report a browser whose close is still pending. The recorder decides whether this host may be
 * described at all; its module is loaded only here, so a browser that closes never loads it.
 */
async function reportCloseStall(stall) {
  const { recordCloseStall } = await import("./browser-stall-diagnostics.mjs");
  await recordCloseStall(stall);
}

/**
 * Close `browser` within `closeTimeoutMs`. Playwright kills the browser after its own 30 s, which
 * is this bound too, so a close still pending after a quarter of the bound is reported while the
 * processes exist. The report's budget ends well before that kill. The close never waits for the
 * report, and the report changes no result.
 */
async function closeBrowser(browser, browserName, closeTimeoutMs, onCloseStall) {
  const pendingMs = closeTimeoutMs * 0.25;
  const budgetMs = closeTimeoutMs * 0.6;
  const timer = setTimeout(() => {
    Promise.resolve()
      .then(() => onCloseStall({ browserName, pendingMs, budgetMs }))
      .catch(() => console.log(`no process record for the pending ${browserName} close`));
  }, pendingMs);
  try {
    return await bounded(browser.close(), closeTimeoutMs);
  } finally {
    clearTimeout(timer);
  }
}

async function runWarmupPhase(phase, action, { browserName, project, deadlineMs, budgetMs }) {
  const remainingMs = Math.max(0, deadlineMs - Date.now());
  if (remainingMs === 0) {
    throw new Error(
      `${browserName} stalled during ${phase} (within ${budgetMs} ms probe budget) `
        + `for ${project}, so no case ran`,
    );
  }
  let result;
  try {
    result = await bounded(action(), remainingMs);
  } catch (error) {
    throw new Error(
      `${browserName} failed during ${phase} for ${project}, so no case ran: `
        + launchErrorText(error),
      { cause: error },
    );
  }
  if (result === kTimedOut) {
    throw new Error(
      `${browserName} stalled during ${phase} (within ${budgetMs} ms probe budget) `
        + `for ${project}, so no case ran`,
    );
  }
  return result;
}

/**
 * Launch, warm with a minimal page round-trip, and close each probed browser, or throw one error
 * that names the failing phase (`launch`, `newPage`, `setViewportSize`, `goto`, or `close`).
 *
 * @param {object} config The resolved Playwright config.
 * @param {Record<string, { launch: (options: object) => Promise<{
 *     newPage: () => Promise<{
 *       setViewportSize: (size: { width: number, height: number }) => Promise<void>,
 *       goto: (url: string) => Promise<unknown>,
 *       close?: () => Promise<void>,
 *     }>,
 *     close: () => Promise<void>,
 *   }> }>} browserTypes Playwright's browser types, by browser name.
 * @param {{ closeTimeoutMs?: number, phaseTimeoutMs?: number,
 *     onCloseStall?: (stall: { browserName: string, pendingMs: number, budgetMs: number }) =>
 *       Promise<void> }} bounds Timeout bounds for warm-up and closing a probed browser, and the
 *     report of a close that is still pending.
 */
async function probeBrowserLaunch(
  config,
  browserTypes = require("@playwright/test"),
  {
    closeTimeoutMs = kBrowserLaunchTimeoutMs,
    phaseTimeoutMs,
    onCloseStall = reportCloseStall,
  } = {},
) {
  for (const { browserName, projects, options } of launchProbes(config)) {
    const browserType = browserTypes[browserName];
    if (!browserType) throw new Error(`no Playwright browser type named ${browserName}`);
    const project = `project ${projects.join(", ")}`;
    let browser;
    try {
      browser = await browserType.launch(options);
    } catch (error) {
      // The first line stays a one-line summary; the launch log follows it, and the original error
      // is kept as the cause.
      throw new Error(
        `${browserName} did not launch (${describeTimeout(options.timeout)}) for ${project}, `
          + `so no case ran: ${launchErrorText(error)}`,
        { cause: error },
      );
    }

    const budgetMs = phaseTimeoutMs ?? (
      typeof options.timeout === "number" && options.timeout > 0
        ? options.timeout
        : kBrowserLaunchTimeoutMs
    );
    const deadlineMs = Date.now() + budgetMs;
    const phaseContext = { browserName, project, deadlineMs, budgetMs };
    let page;
    let probeError;
    try {
      page = await runWarmupPhase("newPage", () => browser.newPage(), phaseContext);
      await runWarmupPhase(
        "setViewportSize",
        () => page.setViewportSize(kWarmupViewport),
        phaseContext,
      );
      await runWarmupPhase("goto", () => page.goto(kWarmupUrl), phaseContext);
    } catch (error) {
      probeError = error;
    } finally {
      // Bound page.close() separately so a stalled page close never prevents browser.close().
      let pageCloseResult;
      let pageCloseError;
      if (!probeError && page && typeof page.close === "function") {
        try {
          pageCloseResult = await bounded(page.close(), closeTimeoutMs);
        } catch (error) {
          pageCloseError = error;
        }
      }

      // A browser that launched but cannot close would hold global setup with no bound of its own.
      let closeResult;
      let closeError;
      try {
        closeResult = await closeBrowser(browser, browserName, closeTimeoutMs, onCloseStall);
      } catch (error) {
        closeError = error;
      }

      if (probeError) {
        if (closeResult === kTimedOut) {
          probeError.message += ` (cleanup close also timed out after ${closeTimeoutMs} ms)`;
        } else if (closeError) {
          probeError.message += ` (cleanup close also failed: ${launchErrorText(closeError)})`;
        }
      } else if (pageCloseResult === kTimedOut) {
        probeError = new Error(
          `${browserName} launched for ${project} but did not close page within `
            + `${closeTimeoutMs} ms, so no case ran`,
        );
        if (closeResult === kTimedOut) {
          probeError.message += ` (browser close also timed out after ${closeTimeoutMs} ms)`;
        } else if (closeError) {
          probeError.message += ` (browser close also failed: ${launchErrorText(closeError)})`;
        }
      } else if (pageCloseError) {
        probeError = new Error(
          `${browserName} failed during close for ${project}, so no case ran: `
            + launchErrorText(pageCloseError),
          { cause: pageCloseError },
        );
        if (closeResult === kTimedOut) {
          probeError.message += ` (browser close also timed out after ${closeTimeoutMs} ms)`;
        } else if (closeError) {
          probeError.message += ` (browser close also failed: ${launchErrorText(closeError)})`;
        }
      } else if (closeResult === kTimedOut) {
        probeError = new Error(
          `${browserName} launched for ${project} but did not close within ${closeTimeoutMs} ms, `
            + "so no case ran",
        );
      } else if (closeError) {
        probeError = new Error(
          `${browserName} failed during close for ${project}, so no case ran: `
            + launchErrorText(closeError),
          { cause: closeError },
        );
      }
    }
    if (probeError) throw probeError;
  }
}

module.exports = async function globalSetup(config) {
  await probeBrowserLaunch(config);
};
module.exports.launchProbes = launchProbes;
module.exports.probeLaunchTimeout = probeLaunchTimeout;
module.exports.probeBrowserLaunch = probeBrowserLaunch;
