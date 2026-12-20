const { defineConfig, devices } = require("@playwright/test");
const path = require("node:path");

const { browserExecutablePaths } = require("./prepare-browser-archives.js");
const { kStallGuardMs } = require("./test-timing.cjs");

function requireEnvironment(name) {
  const value = process.env[name];
  if (!value) throw new Error(`${name} must be supplied by the Bazel test target`);
  return value;
}

function shellQuote(value) {
  return `'${value.replaceAll("'", `'"'"'`)}'`;
}

const packageDirectory = path.resolve(requireEnvironment("DONNER_WASM_PACKAGE_DIR"));
const server = path.resolve(requireEnvironment("DONNER_WASM_TEST_SERVER"));
const phase = process.env.DONNER_SCHEDULER_PERF_PHASE ?? "core";
if (!new Set(["core", "w5_external", "w5_local"]).has(phase)) {
  throw new Error(`unsupported DONNER_SCHEDULER_PERF_PHASE: ${phase}`);
}
const w5Phase = phase === "w5_external" || phase === "w5_local";

module.exports = defineConfig({
  forbidOnly: true,
  globalSetup: require.resolve("./prepare-browser-archives.js"),
  globalTimeout: w5Phase ? 1_800_000 : 660_000,
  expect: { timeout: kStallGuardMs },
  metadata: { pinnedBrowsers: ["chromium"] },
  outputDir: path.join(
    process.env.TEST_UNDECLARED_OUTPUTS_DIR ?? process.env.TEST_TMPDIR,
    "playwright",
  ),
  reporter: "list",
  testMatch: "scheduler-perf.spec.ts",
  timeout: w5Phase ? 1_740_000 : 600_000,
  workers: 1,
  use: {
    ...devices["Desktop Chrome"],
    browserName: "chromium",
    headless: true,
    launchOptions: {
      executablePath: browserExecutablePaths(process.env).chromium,
      timeout: 15_000,
    },
  },
  webServer: {
    command: [
      shellQuote(process.execPath),
      shellQuote(server),
      "--port 0",
      `--dir ${shellQuote(packageDirectory)}`,
    ].join(" "),
    timeout: 30_000,
    wait: {
      stdout: /DONNER_WASM_BASE_URL=(?<DONNER_WASM_BASE_URL>http:\/\/127\.0\.0\.1:\d+)/,
    },
  },
});
