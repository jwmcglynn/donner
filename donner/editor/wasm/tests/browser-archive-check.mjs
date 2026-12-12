import { chromium } from "@playwright/test";
import assert from "node:assert/strict";
import fs from "node:fs";
import test from "node:test";
import { fileURLToPath } from "node:url";
import launchHelpers from "./chromium-launch-env.cjs";

export const kDefaultCloseTimeoutMs = 15_000;
export const kSlowLaunchThresholdMs = 15_000;

export function isPlaywrightLaunchTimeout(error) {
  const message = error instanceof Error ? error.message : String(error);
  return /Timeout .* exceeded/i.test(message);
}

async function closeBrowserBounded(browser, closeTimeoutMs) {
  let timer;
  try {
    await Promise.race([
      browser.close(),
      new Promise((_, reject) => {
        timer = setTimeout(() => {
          reject(new Error(`browser.close() timed out after ${closeTimeoutMs}ms`));
        }, closeTimeoutMs);
      }),
    ]);
  } finally {
    clearTimeout(timer);
  }
}

export async function verifyArchiveLaunch(
  browserType,
  channel,
  launch = launchHelpers.launchChromiumForTest,
  {
    closeTimeoutMs = kDefaultCloseTimeoutMs,
    slowLaunchThresholdMs = kSlowLaunchThresholdMs,
    now = () => performance.now(),
    log = (message) => console.error(message),
  } = {},
) {
  const channelLabel = channel ?? "chromium-headless-shell";
  const startedAt = now();
  let browser;
  try {
    browser = await launch(browserType, {
      channel,
      headless: true,
      args: ["--no-sandbox"],
    });
    const elapsedMs = Math.round(now() - startedAt);
    if (elapsedMs > slowLaunchThresholdMs) {
      log(
        `[browser-archive-check] slow launch for channel=${channelLabel} elapsedMs=${elapsedMs}`,
      );
    }
  } catch (error) {
    const elapsedMs = Math.round(now() - startedAt);
    const timedOut = isPlaywrightLaunchTimeout(error);
    const detail = error instanceof Error ? error.message : String(error);
    log(
      `[browser-archive-check] launch failed for channel=${channelLabel} `
        + `elapsedMs=${elapsedMs} timeout=${timedOut}: ${detail}`,
    );
    throw error;
  }
  let closeError;
  try {
    const page = await browser.newPage();
    await page.goto("data:text/html,<title>archive launch</title>");
    assert.equal(await page.title(), "archive launch");
  } finally {
    try {
      await closeBrowserBounded(browser, closeTimeoutMs);
    } catch (error) {
      closeError = error;
    }
  }
  if (closeError) throw closeError;
}

if (
  process.argv[1]
  && fs.realpathSync(fileURLToPath(import.meta.url)) === fs.realpathSync(process.argv[1])
) {
  for (
    const [name, channel] of [
      ["Chrome for Testing", "chromium"],
      ["Chrome headless shell", undefined],
    ]
  ) {
    test(`${name} launches from the Bazel browser archive`, async () => {
      await verifyArchiveLaunch(chromium, channel);
    });
  }
}
