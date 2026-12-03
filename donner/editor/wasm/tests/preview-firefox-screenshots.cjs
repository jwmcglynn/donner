const assert = require("node:assert/strict");
const { execFileSync } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");
const { firefox } = require("@playwright/test");
const { firefoxLaunchOptions } = require("./firefox-launch-env.cjs");
const { prepareBrowserArchives, browserExecutablePaths } = require("./prepare-browser-archives.js");

function requestedTimes() {
  return (process.env.DONNER_PREVIEW_TIMES ?? "0,1.25,0.25").split(",").map((value) => {
    assert(value.trim() && Number.isFinite(Number(value)) && Number(value) >= 0, "invalid seek time");
    return Number(value);
  });
}

async function captureFirefox(fixture, output, times) {
  prepareBrowserArchives(process.env, ["firefox"]);
  const browser = await firefox.launch({
    ...firefoxLaunchOptions(process.env),
    headless: true,
    executablePath: browserExecutablePaths(process.env).firefox,
  });
  try {
    const page = await browser.newPage({ javaScriptEnabled: false, deviceScaleFactor: 1 });
    await page.route(/^https?:/, (route) => route.abort());
    // Compose transparent SVG regions on the same 16px checkerboard as the Preview framebuffer.
    await page.setContent(`
      <style>
        body { margin: 0; background: repeating-conic-gradient(#282828 0 25%, #3c3c3c 0 50%) 0 0/32px 32px }
        iframe { position: absolute; inset: 0; border: 0; width: 100%; height: 100% }
      </style>
      <iframe></iframe>`);
    const svgFrame = page.frames().find((frame) => frame.parentFrame());
    await svgFrame.goto("data:image/svg+xml;base64," + fs.readFileSync(fixture).toString("base64"));
    const viewport = await svgFrame.evaluate(() => {
      const svg = document.documentElement;
      svg.pauseAnimations();
      return { width: Math.ceil(svg.width.baseVal.value), height: Math.ceil(svg.height.baseVal.value) };
    });
    for (const size of Object.values(viewport)) {
      assert(size > 0 && size <= 2048, "unsupported viewport size");
    }
    await page.setViewportSize(viewport);
    for (const [index, seconds] of times.entries()) {
      await svgFrame.evaluate((t) => document.documentElement.setCurrentTime(t), seconds);
      await page.screenshot({ path: path.join(output, `firefox-${index}.png`) });
    }
    fs.writeFileSync(path.join(output, "samples.txt"), [viewport.width, viewport.height, ...times].join("\n"));
  } finally {
    await browser.close();
  }
}

function writeReport(output, times) {
  const imageCell = (file) => `<td><a href="${file}"><img src="${file}"></a></td>`;
  const rows = times.map((seconds, i) => `<tr><th>${seconds} s</th>
      ${imageCell(`firefox-${i}.png`)}${imageCell(`donner-${i}.png`)}</tr>`).join("\n");
  fs.writeFileSync(path.join(output, "report.html"), `<!doctype html>
    <meta charset="utf-8"><title>Preview screenshot comparison</title>
    <style>body{font:16px system-ui}td,th{padding:6px}img{max-width:43vw}</style>
    <table><tr><th>Time</th><th>Firefox</th><th>Donner Preview</th></tr>${rows}</table>
    <a href="comparison.tsv">Pixel differences per timestamp</a>`);
}

async function main() {
  const times = requestedTimes();
  const fixture = path.resolve(process.env.DONNER_PREVIEW_SVG);
  const output = path.resolve(process.env.TEST_UNDECLARED_OUTPUTS_DIR);
  await captureFirefox(fixture, output, times);
  writeReport(output, times);
  const env = { ...process.env, DONNER_PREVIEW_SVG: fixture, TEST_UNDECLARED_OUTPUTS_DIR: output };
  for (const key of Object.keys(env)) {
    if (/^(GTEST_|TESTBRIDGE_|TEST_SHARD_)/.test(key)) delete env[key];
  }
  delete env.UPDATE_GOLDEN_IMAGES_DIR;
  delete env.XML_OUTPUT_FILE;
  execFileSync(path.resolve(env.DONNER_PREVIEW_DRIVER), [
    "--gtest_also_run_disabled_tests", "--gtest_fail_if_no_test_selected",
    "--gtest_filter=EditorShellTest.DISABLED_ComparePreviewScreenshots",
  ], { env, stdio: "inherit" });
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
