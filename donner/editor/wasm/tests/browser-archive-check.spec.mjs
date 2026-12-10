import assert from "node:assert/strict";
import { mkdtempSync, rmSync, statSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { verifyArchiveLaunch } from "./browser-archive-check.mjs";
import launchHelpers from "./chromium-launch-env.cjs";

function makeFakeBrowser() {
  let closed = false;
  return {
    get closed() {
      return closed;
    },
    newPage: async () => ({
      goto: async () => {},
      title: async () => "archive launch",
    }),
    close: async () => {
      closed = true;
    },
  };
}

test("first-attempt launch succeeds without diagnostic logs", async () => {
  const logs = [];
  let attempts = 0;
  let receivedOptions;
  const fakeBrowser = makeFakeBrowser();
  await verifyArchiveLaunch(
    {},
    "chromium",
    async (_browserType, options) => {
      attempts += 1;
      receivedOptions = options;
      return fakeBrowser;
    },
    {
      now: () => 1000,
      log: (message) => logs.push(message),
    },
  );
  assert.equal(attempts, 1);
  assert.equal(receivedOptions.channel, "chromium");
  assert.equal(receivedOptions.timeout, undefined);
  assert.equal(fakeBrowser.closed, true);
  assert.deepEqual(logs, []);
});

test("slow first-attempt launch logs a diagnostic message", async () => {
  const logs = [];
  const timestamps = [1000, 17_500];
  let index = 0;
  const fakeBrowser = makeFakeBrowser();
  await verifyArchiveLaunch(
    {},
    undefined,
    async () => fakeBrowser,
    {
      now: () => timestamps[index++],
      log: (message) => logs.push(message),
    },
  );
  assert.equal(logs.length, 1);
  assert.match(logs[0], /slow launch for channel=chromium-headless-shell elapsedMs=16500/);
});

test("launch timeout logs diagnostics and propagates immediately without retrying", async () => {
  const logs = [];
  const timestamps = [1000, 181_000];
  let index = 0;
  let attempts = 0;
  await assert.rejects(
    () =>
      verifyArchiveLaunch(
        {},
        "chromium",
        async () => {
          attempts += 1;
          throw new Error("browserType.launch: Timeout 180000ms exceeded.");
        },
        {
          now: () => timestamps[index++],
          log: (message) => logs.push(message),
        },
      ),
    /Timeout 180000ms exceeded/,
  );
  assert.equal(attempts, 1);
  assert.equal(logs.length, 1);
  assert.match(logs[0], /launch failed for channel=chromium/);
  assert.match(logs[0], /elapsedMs=180000/);
  assert.match(logs[0], /timeout=true/);
});

test("non-timeout launch error logs diagnostics and propagates immediately without retrying", async () => {
  const logs = [];
  let attempts = 0;
  await assert.rejects(
    () =>
      verifyArchiveLaunch(
        {},
        "chromium",
        async () => {
          attempts += 1;
          throw new Error("Executable doesn't exist at /missing/chrome");
        },
        {
          now: () => 500,
          log: (message) => logs.push(message),
        },
      ),
    /Executable doesn't exist/,
  );
  assert.equal(attempts, 1);
  assert.equal(logs.length, 1);
  assert.match(logs[0], /launch failed for channel=chromium elapsedMs=0 timeout=false/);
});

test("hung browser.close() is bounded by closeTimeoutMs", async () => {
  const fakeBrowser = {
    newPage: async () => ({
      goto: async () => {},
      title: async () => "archive launch",
    }),
    close: () => new Promise(() => {}),
  };
  await assert.rejects(
    () =>
      verifyArchiveLaunch({}, "chromium", async () => fakeBrowser, {
        closeTimeoutMs: 25,
      }),
    /browser\.close\(\) timed out after 25ms/,
  );
});

test("chromiumLaunchEnvironment isolates HOME and XDG_CACHE_HOME under TEST_TMPDIR on darwin", (t) => {
  const directory = mkdtempSync(path.join(os.tmpdir(), "archive-check-env-"));
  t.after(() => rmSync(directory, { recursive: true, force: true }));
  const callerEnv = { HOME: "/Users/runner", XDG_CACHE_HOME: "/Users/runner/.cache", KEEP: "1" };
  const isolated = launchHelpers.chromiumLaunchEnvironment(callerEnv, directory, "darwin");
  assert.equal(isolated.KEEP, "1");
  assert.equal(isolated.HOME, path.join(directory, "chromium-home"));
  assert.equal(isolated.XDG_CACHE_HOME, path.join(directory, "chromium-cache"));
  assert.equal(isolated.BREAKPAD_DUMP_LOCATION, path.join(directory, "chromium-crashpad"));
  assert.ok(statSync(path.join(isolated.HOME, "Library/Application Support")).isDirectory());
  assert.ok(statSync(path.join(isolated.HOME, "Library/Caches")).isDirectory());
  assert.ok(statSync(isolated.XDG_CACHE_HOME).isDirectory());
  assert.equal(callerEnv.HOME, "/Users/runner");
});
