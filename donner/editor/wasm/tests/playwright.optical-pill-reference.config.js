const path = require("node:path");
const { chromiumLaunchEnvironment } = require("./chromium-launch-env.cjs");
const { stallGuardFor } = require("./test-timing.cjs");

module.exports = {
  testMatch: "optical-pill-browser-reference.spec.ts",
  timeout: 30000,
  expect: { timeout: stallGuardFor(30000) },
  globalTimeout: 120000,
  // Fails the lane once if Chromium cannot launch at all (browser-launch-probe.js).
  globalSetup: require.resolve("./browser-launch-probe.js"),
  retries: 0,
  workers: 1,
  reporter: [["list"]],
  outputDir: path.join(
    process.env.TEST_UNDECLARED_OUTPUTS_DIR || process.env.TEST_TMPDIR,
    "optical-pill-browser-reference",
  ),
  use: {
    browserName: "chromium",
    channel: "chromium",
    headless: true,
    viewport: { width: 640, height: 240 },
    deviceScaleFactor: 1,
    launchOptions: {
      // Pin software rasterization and CPU blending for exact reference pixels.
      args: ["--disable-gpu", "--disable-skia-runtime-opts"],
      env: chromiumLaunchEnvironment(process.env, process.env.TEST_TMPDIR),
    },
  },
};
