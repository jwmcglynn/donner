import { chromium } from "@playwright/test";
import assert from "node:assert/strict";
import fs from "node:fs";
import test from "node:test";
import { fileURLToPath } from "node:url";
import launchHelpers from "./chromium-launch-env.cjs";

export async function verifyArchiveLaunch(
  browserType,
  channel,
  launch = launchHelpers.launchChromiumForTest,
) {
  const browser = await launch(browserType, {
    channel,
    headless: true,
    args: ["--no-sandbox"],
  });
  let closeError;
  try {
    const page = await browser.newPage();
    await page.goto("data:text/html,<title>archive launch</title>");
    assert.equal(await page.title(), "archive launch");
  } finally {
    try {
      await browser.close();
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
