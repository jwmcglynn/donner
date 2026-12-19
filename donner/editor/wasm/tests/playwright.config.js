const { defineConfig, devices } = require("@playwright/test");
const { stallGuardFor } = require("./test-timing.cjs");

// The editor is one canvas transferred to a worker that presents into it with
// WebGPU. Chromium's default headless GL path never composites that
// OffscreenCanvas swapchain into the surface `page.screenshot()` captures, so
// every pixel probe in this suite reads the bare page background: the document
// claims cannot fail for the right reason, and the ones that measure the cost
// of presenting are measuring a presentation the compositor never did.
// Routing GL through ANGLE puts the presented canvas into the captured
// surface.
//
// Linux keeps the arguments it already had. Its lane pins an explicit
// GPU/WebGPU configuration of its own (see kLinuxGeodeLaunchArgs in
// smoke.spec.ts), and this file cannot be validated against it from a macOS
// host, so the change stays where it was verified.
const kAngleCompositorArgs = process.platform === "linux" ? [] : ["--use-gl=angle"];

module.exports = defineConfig({
  testDir: ".",
  // The Editor WASM chromium-default lane is the only Chromium run of most editor specs; a
  // committed test.only must fail it rather than quietly narrow it to one case.
  forbidOnly: Boolean(process.env.CI),
  // The .spec.mjs files use Node's test runner and have their own Bazel targets.
  // Playwright's default discovery pattern would also run them without Bazel's archive inputs.
  testMatch: "**/*.spec.ts",
  // The composited-invariant suite samples GPU-composited output every
  // animation frame; under this config's default headless Chromium the
  // rasterizer is SwiftShader, whose CPU cost for the editor's full-canvas
  // passes starves the sampler and fails the suite's usability guard on
  // machines that run the real thing at 110 fps. Both composited suites run on
  // hardware via playwright.composited-chromium.config.js instead.
  testIgnore: [
    "docs-selector.spec.ts",
    "composited-invariants.spec.ts",
    "composited-drag-invariants.spec.ts",
    "font-reference.spec.ts",
    // The dedicated JSPI target supplies an opt-in package independently of this project.
    "jspi-capability.spec.ts",
    // The scheduler benchmark needs a separate Wasm package, server and workload phase.
    "scheduler-perf.spec.ts",
    // This spec serves the standalone renderer package, not the production editor package.
    "standalone-geode-browser-renderer.spec.ts",
    // This spec compares Donner's native optical pill oracle against Chromium directly.
    "optical-pill-browser-reference.spec.ts",
  ],
  timeout: 30000,
  // Web-first assertions wait for a state; bound them by the shared stall guard, not a latency.
  expect: { timeout: stallGuardFor(30000) },
  use: {
    ...devices["Desktop Chrome"],
    // Playwright normally swaps in Chromium's legacy headless shell when
    // headless. The regular Chromium channel uses the new headless path, which
    // presents the transferred WebGPU canvas while still opening no window.
    channel: "chromium",
    headless: true,
    ignoreHTTPSErrors: true,
    launchOptions: {
      args: [
        "--enable-unsafe-webgpu",
        "--ignore-certificate-errors",
        ...kAngleCompositorArgs,
      ],
    },
  },
});
