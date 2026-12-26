import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { createRequire } from "node:module";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const require = createRequire(import.meta.url);
const testDirectory = path.dirname(fileURLToPath(import.meta.url));
const { launchProbes, probeBrowserLaunch, probeLaunchTimeout } = require("./browser-launch-probe.js");
const { kBrowserLaunchTimeoutMs, kStallGuardMs } = require("./test-timing.cjs");

function fakeBrowserTypes(outcomes = {}) {
  const launches = [];
  const closed = [];
  const events = [];
  const browserType = (name) => ({
    launch: async (options) => {
      launches.push([name, options]);
      events.push([name, "launch"]);
      const outcome = outcomes[name];
      if (outcome instanceof Error) throw outcome;
      const spec = typeof outcome === "object" && outcome !== null ? outcome : {};
      const hangsOnClose = outcome === "hangs on close" || spec.close === "hang";
      return {
        newPage: async () => {
          events.push([name, "newPage"]);
          if (spec.newPage instanceof Error) throw spec.newPage;
          if (spec.newPage === "hang") return new Promise(() => {});
          return {
            setViewportSize: async (size) => {
              events.push([name, "setViewportSize", size]);
              if (spec.setViewportSize instanceof Error) throw spec.setViewportSize;
              if (spec.setViewportSize === "hang") {
                return new Promise((_resolve, reject) => {
                  if (spec.rejectPendingOnClose) {
                    spec.onClose = () => reject(new Error("Target page, context or browser has been closed"));
                  }
                });
              }
            },
            goto: async (url) => {
              events.push([name, "goto", url]);
              if (spec.goto instanceof Error) throw spec.goto;
              if (spec.goto === "hang") return new Promise(() => {});
            },
            close: async () => {
              events.push([name, "page.close"]);
              if (spec.pageClose instanceof Error) throw spec.pageClose;
              if (spec.pageClose === "hang") {
                return new Promise((_resolve, reject) => {
                  if (spec.rejectPendingOnClose) {
                    spec.onClose = () => reject(new Error("Target page, context or browser has been closed"));
                  }
                });
              }
            },
          };
        },
        close: async () => {
          events.push([name, "close"]);
          if (spec.onClose) spec.onClose();
          if (spec.close instanceof Error) throw spec.close;
          if (hangsOnClose) return new Promise(() => {});
          closed.push(name);
        },
      };
    },
  });
  return {
    launches,
    closed,
    events,
    types: { chromium: browserType("chromium"), firefox: browserType("firefox") },
  };
}

const kConfig = {
  projects: [
    {
      name: "chromium-animation",
      use: {
        channel: "chromium",
        headless: true,
        launchOptions: { args: ["--enable-unsafe-webgpu"], env: { BREAKPAD_DUMP_LOCATION: "x" } },
      },
    },
    {
      name: "firefox-animation",
      use: { browserName: "firefox", headless: false, launchOptions: { timeout: 30000 } },
    },
  ],
};

test("the launch allowance is a stall guard, not a latency budget", () => {
  assert.equal(kBrowserLaunchTimeoutMs, 30_000);
  assert.ok(kBrowserLaunchTimeoutMs >= kStallGuardMs, "a cold launch keeps the full stall guard");
});

test("each project's browser is launched once with that project's launch options", async () => {
  const { launches, closed, events, types } = fakeBrowserTypes();
  await probeBrowserLaunch(kConfig, types);
  assert.deepEqual(launches, [
    ["chromium", {
      args: ["--enable-unsafe-webgpu"],
      env: { BREAKPAD_DUMP_LOCATION: "x" },
      channel: "chromium",
      headless: true,
    }],
    ["firefox", { timeout: kBrowserLaunchTimeoutMs, headless: false }],
  ]);
  assert.deepEqual(events, [
    ["chromium", "launch"],
    ["chromium", "newPage"],
    ["chromium", "setViewportSize", { width: 64, height: 64 }],
    ["chromium", "goto", "about:blank"],
    ["chromium", "page.close"],
    ["chromium", "close"],
    ["firefox", "launch"],
    ["firefox", "newPage"],
    ["firefox", "setViewportSize", { width: 64, height: 64 }],
    ["firefox", "goto", "about:blank"],
    ["firefox", "page.close"],
    ["firefox", "close"],
  ]);
  assert.deepEqual(closed, ["chromium", "firefox"], "a healthy probe browser is closed again");
});

test("projects that launch the same browser the same way share one probe", () => {
  const sameLaunch = { use: { channel: "chromium", headless: true } };
  const probes = launchProbes({
    projects: [
      { name: "a", ...sameLaunch },
      { name: "b", ...sameLaunch },
      { name: "c", use: { channel: "chromium", headless: false } },
    ],
  });
  assert.deepEqual(probes.map((probe) => probe.projects), [["a", "b"], ["c"]]);
});

test("a probe never shortens the launch a case would get", () => {
  // No timeout of its own: Playwright's default applies to the probe as to the cases.
  assert.equal(probeLaunchTimeout(undefined), undefined);
  // No limit stays no limit.
  assert.equal(probeLaunchTimeout(0), 0);
  // Any other value: the larger of the project's and the shared cold-launch allowance.
  assert.equal(probeLaunchTimeout(15000), kBrowserLaunchTimeoutMs);
  assert.equal(probeLaunchTimeout(kBrowserLaunchTimeoutMs * 3), kBrowserLaunchTimeoutMs * 3);
  const probes = launchProbes({
    projects: [
      { name: "default", use: {} },
      { name: "unbounded", use: { launchOptions: { timeout: 0 } } },
      { name: "short", use: { launchOptions: { timeout: 15000 } } },
    ],
  });
  assert.equal("timeout" in probes[0].options, false, "no timeout is passed to Playwright");
  assert.equal(probes[1].options.timeout, 0);
  assert.equal(probes[2].options.timeout, kBrowserLaunchTimeoutMs);
});

test("the project's headless setting wins over a launch option, as for a case", () => {
  const headless = (use) => launchProbes({ projects: [{ name: "p", use }] })[0].options.headless;
  assert.equal(headless({ headless: false, launchOptions: { headless: true } }), false);
  assert.equal(headless({ launchOptions: { headless: false } }), false);
  assert.equal(headless({}), true);
});

test("a probed browser that does not close fails setup within its own bound", async () => {
  const { types } = fakeBrowserTypes({ chromium: "hangs on close" });
  await assert.rejects(
    probeBrowserLaunch({ projects: [{ name: "p", use: {} }] }, types, {
      closeTimeoutMs: 10,
      onCloseStall: async () => {},
    }),
    { message: "chromium launched for project p but did not close within 10 ms, so no case ran" },
  );
});

// Runs the probe on one project with a recording close-stall report.
async function probeWithReport(outcome, report, bounds) {
  const { types } = fakeBrowserTypes({ chromium: outcome });
  const stalls = [];
  const failure = await probeBrowserLaunch({ projects: [{ name: "p", use: {} }] }, types, {
    ...bounds,
    onCloseStall: (stall) => {
      stalls.push(stall);
      return report();
    },
  }).then(() => null, (error) => error.message);
  return { failure, stalls };
}

const kCloseFailure = "chromium launched for project p but did not close within 100 ms, "
  + "so no case ran";
const kCloseStall = { browserName: "chromium", pendingMs: 25, budgetMs: 60 };

test("a close that hangs is reported once while it is pending and still fails", async () => {
  let reportedBeforeVerdict = false;
  const { failure, stalls } = await probeWithReport("hangs on close", async () => {
    reportedBeforeVerdict = true;
  }, { closeTimeoutMs: 100 });
  assert.deepEqual([failure, stalls, reportedBeforeVerdict], [kCloseFailure, [kCloseStall], true]);
});

test("a close report that fails or never ends does not change the verdict", async () => {
  const reports = {
    throws: () => {
      throw new Error("report broke");
    },
    rejects: () => Promise.reject(new Error("report broke")),
    "never ends": () => new Promise(() => {}),
  };
  for (const [name, report] of Object.entries(reports)) {
    const { failure, stalls } = await probeWithReport("hangs on close", report, {
      closeTimeoutMs: 100,
    });
    assert.deepEqual([failure, stalls], [kCloseFailure, [kCloseStall]], name);
  }
});

test("a pending cleanup close is reported behind the first error", async () => {
  const { failure, stalls } = await probeWithReport(
    { newPage: new Error("newPage broke"), close: "hang" },
    async () => {},
    { closeTimeoutMs: 100 },
  );
  assert.deepEqual([failure, stalls], [
    "chromium failed during newPage for project p, so no case ran: newPage broke "
      + "(cleanup close also timed out after 100 ms)",
    [kCloseStall],
  ]);
});

// Lets everything that waits on no timer finish, while setTimeout is mocked.
async function settle() {
  for (let turn = 0; turn < 20; ++turn) await new Promise((resolve) => setImmediate(resolve));
}

test("a browser that closes is never reported", async (context) => {
  context.mock.timers.enable({ apis: ["setTimeout"] });
  const { failure, stalls } = await probeWithReport("closes", async () => {}, {
    closeTimeoutMs: 100,
  });
  context.mock.timers.tick(1_000);
  await settle();
  assert.deepEqual([failure, stalls], [null, []]);
});

test("the close report ends before Playwright kills the browser", async (context) => {
  context.mock.timers.enable({ apis: ["setTimeout"] });
  const { types } = fakeBrowserTypes({ chromium: "hangs on close" });
  const stalls = [];
  let failure = null;
  const probing = probeBrowserLaunch({ projects: [{ name: "p", use: {} }] }, types, {
    onCloseStall: async (stall) => {
      stalls.push(stall);
    },
  }).catch((error) => {
    failure = error.message;
  });
  await settle();
  context.mock.timers.tick(7_499);
  await settle();
  assert.deepEqual(stalls, []);
  context.mock.timers.tick(1);
  await settle();
  // Playwright 1.65.2 kills a browser 30 s after browser.close() (DEFAULT_PLAYWRIGHT_TIMEOUT). The
  // report ends 25.5 s after it.
  assert.deepEqual(stalls, [{ browserName: "chromium", pendingMs: 7_500, budgetMs: 18_000 }]);
  context.mock.timers.tick(22_499);
  await settle();
  assert.equal(failure, null);
  context.mock.timers.tick(1);
  await probing;
  assert.equal(
    failure,
    "chromium launched for project p but did not close within 30000 ms, so no case ran",
  );
});

test("a newPage stall names newPage and still closes the browser cleanly", async () => {
  const { closed, events, types } = fakeBrowserTypes({ chromium: { newPage: "hang" } });
  await assert.rejects(
    probeBrowserLaunch(
      { projects: [{ name: "p", use: {} }] },
      types,
      { phaseTimeoutMs: 15, closeTimeoutMs: 50 },
    ),
    {
      message: "chromium stalled during newPage (within 15 ms probe budget) for project p, "
        + "so no case ran",
    },
  );
  assert.deepEqual(closed, ["chromium"], "browser is closed after newPage stall");
  assert.deepEqual(events, [
    ["chromium", "launch"],
    ["chromium", "newPage"],
    ["chromium", "close"],
  ]);
});

test("a newPage error names newPage, keeps cause, and still closes the browser cleanly", async () => {
  const newPageError = new Error("browser.newPage: Renderer helper failed to start");
  const { closed, types } = fakeBrowserTypes({ chromium: { newPage: newPageError } });
  const failure = await probeBrowserLaunch({ projects: [{ name: "p", use: {} }] }, types).then(
    () => assert.fail("setup should have failed"),
    (error) => error,
  );
  assert.equal(
    failure.message,
    "chromium failed during newPage for project p, so no case ran: "
      + "browser.newPage: Renderer helper failed to start",
  );
  assert.equal(failure.cause, newPageError);
  assert.deepEqual(closed, ["chromium"]);
});

test("a setViewportSize stall names setViewportSize and still closes the browser cleanly", async () => {
  const { closed, events, types } = fakeBrowserTypes({
    chromium: { setViewportSize: "hang", rejectPendingOnClose: true },
  });
  await assert.rejects(
    probeBrowserLaunch(
      { projects: [{ name: "p", use: {} }] },
      types,
      { phaseTimeoutMs: 15, closeTimeoutMs: 50 },
    ),
    {
      message: "chromium stalled during setViewportSize (within 15 ms probe budget) for project p, "
        + "so no case ran",
    },
  );
  assert.deepEqual(closed, ["chromium"], "browser is closed after setViewportSize stall");
  assert.deepEqual(events, [
    ["chromium", "launch"],
    ["chromium", "newPage"],
    ["chromium", "setViewportSize", { width: 64, height: 64 }],
    ["chromium", "close"],
  ]);
});

test("a setViewportSize error names setViewportSize, keeps cause, and closes the browser", async () => {
  const viewportError = new Error("page.setViewportSize: Target closed");
  const { closed, types } = fakeBrowserTypes({
    chromium: { setViewportSize: viewportError },
  });
  const failure = await probeBrowserLaunch({ projects: [{ name: "p", use: {} }] }, types).then(
    () => assert.fail("setup should have failed"),
    (error) => error,
  );
  assert.equal(
    failure.message,
    "chromium failed during setViewportSize for project p, so no case ran: "
      + "page.setViewportSize: Target closed",
  );
  assert.equal(failure.cause, viewportError);
  assert.deepEqual(closed, ["chromium"]);
});

test("a goto stall names goto and still closes the browser cleanly", async () => {
  const { closed, types } = fakeBrowserTypes({ chromium: { goto: "hang" } });
  await assert.rejects(
    probeBrowserLaunch(
      { projects: [{ name: "p", use: {} }] },
      types,
      { phaseTimeoutMs: 15, closeTimeoutMs: 50 },
    ),
    {
      message: "chromium stalled during goto (within 15 ms probe budget) for project p, "
        + "so no case ran",
    },
  );
  assert.deepEqual(closed, ["chromium"]);
});

test("cleanup close after a warm-up stall is bounded and preserves the primary phase error", async () => {
  const { types } = fakeBrowserTypes({
    chromium: { setViewportSize: "hang", close: "hang" },
  });
  await assert.rejects(
    probeBrowserLaunch(
      { projects: [{ name: "p", use: {} }] },
      types,
      { phaseTimeoutMs: 15, closeTimeoutMs: 10, onCloseStall: async () => {} },
    ),
    {
      message: "chromium stalled during setViewportSize (within 15 ms probe budget) for project p, "
        + "so no case ran (cleanup close also timed out after 10 ms)",
    },
  );
});

test("a close error after warm-up names close and keeps cause", async () => {
  const closeError = new Error("browser.close: EPIPE");
  const { types } = fakeBrowserTypes({ chromium: { close: closeError } });
  const failure = await probeBrowserLaunch({ projects: [{ name: "p", use: {} }] }, types).then(
    () => assert.fail("setup should have failed"),
    (error) => error,
  );
  assert.equal(
    failure.message,
    "chromium failed during close for project p, so no case ran: browser.close: EPIPE",
  );
  assert.equal(failure.cause, closeError);
});

test("a stalled page.close after warm-up still closes the browser and reports the close stall", async () => {
  const { closed, events, types } = fakeBrowserTypes({
    chromium: { pageClose: "hang", rejectPendingOnClose: true },
  });
  await assert.rejects(
    probeBrowserLaunch({ projects: [{ name: "p", use: {} }] }, types, { closeTimeoutMs: 10 }),
    {
      message: "chromium launched for project p but did not close page within 10 ms, "
        + "so no case ran",
    },
  );
  assert.deepEqual(closed, ["chromium"], "browser.close() still runs after page.close() stalls");
  assert.deepEqual(events, [
    ["chromium", "launch"],
    ["chromium", "newPage"],
    ["chromium", "setViewportSize", { width: 64, height: 64 }],
    ["chromium", "goto", "about:blank"],
    ["chromium", "page.close"],
    ["chromium", "close"],
  ]);
});

test("a browser that cannot launch fails the lane once, naming the browser and its error", async () => {
  const launchError = new Error([
    "browserType.launch: Timeout 30000ms exceeded.",
    "Call log:",
    "  - <launching> /browsers/chromium/chrome --headless",
    "  - [pid=4242][err] No usable sandbox! Update your kernel or see the sandbox docs.",
  ].join("\n"));
  const { launches, types } = fakeBrowserTypes({ chromium: launchError });
  const failure = await probeBrowserLaunch(kConfig, types).then(
    () => assert.fail("setup should have failed"),
    (error) => error,
  );
  const [headline, ...launchLog] = failure.message.split("\n");
  assert.equal(
    headline,
    "chromium did not launch (Playwright's default launch timeout) for project "
      + "chromium-animation, so no case ran: browserType.launch: Timeout 30000ms exceeded.",
  );
  // No case runs after this, so the launch log in the error is the only evidence of why.
  assert.deepEqual(launchLog, launchError.message.split("\n").slice(1),
    "the call log and the browser's own output reach the test log uncut");
  assert.equal(failure.cause, launchError, "the original launch error is kept as the cause");
  assert.equal(launches.length, 1, "the first failed launch ends setup");
});

test("an unknown browser name is an error, not a skipped probe", async () => {
  const { types } = fakeBrowserTypes();
  await assert.rejects(
    probeBrowserLaunch({ projects: [{ name: "w", use: { browserName: "webkit" } }] }, types),
    /no Playwright browser type named webkit/,
  );
});

test("archive extraction composes with the probe instead of replacing it", () => {
  const source = readFileSync(path.join(testDirectory, "prepare-browser-archives.js"), "utf8");
  const start = source.indexOf("module.exports = async function setup(config) {");
  assert.notEqual(start, -1, "the archive setup is the async global setup");
  const setup = source.slice(start);
  const extract = setup.indexOf("prepareBrowserArchives(process.env, config?.metadata?.pinnedBrowsers);");
  const probe = setup.indexOf("probeBrowserLaunch(config)");
  assert.notEqual(extract, -1, "the setup extracts the config's pinned browsers");
  assert.notEqual(probe, -1, "the setup probes the launch");
  assert.ok(extract < probe, "the pinned browsers are extracted before their launch is probed");
});
