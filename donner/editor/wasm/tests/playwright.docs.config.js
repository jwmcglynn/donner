const path = require("node:path");
const { chromiumLaunchEnvironment } = require("./chromium-launch-env.cjs");
const { stallGuardFor } = require("./test-timing.cjs");

module.exports = {
  testMatch: 'docs-selector.spec.ts',
  // Limits of the test runner, not of the pages: a busy machine can take several times longer.
  timeout: 30000,
  expect: { timeout: stallGuardFor(30000) },
  globalTimeout: 240000,
  // Fails the lane once if Chromium cannot launch at all (browser-launch-probe.js).
  globalSetup: require.resolve("./browser-launch-probe.js"),
  retries: 0,
  workers: 1,
  reporter: [['list']],
  outputDir: path.join(process.env.TEST_UNDECLARED_OUTPUTS_DIR || process.env.TEST_TMPDIR, 'docs-browser'),
  use: {
    browserName: 'chromium', channel: 'chromium', headless: true,
    launchOptions: {env: chromiumLaunchEnvironment(process.env, process.env.TEST_TMPDIR)},
  },
};
