import { expect, type Page, test } from "@playwright/test";
import { trackLayerThumbnails } from "./layer-thumbnail-progress.mjs";
import { kStallGuardMs, stallGuardFor } from "./test-timing";

/**
 * Wait until every row of the Layers panel has its thumbnail texture.
 *
 * Fails once no further row has finished for the stall guard that fits the test's timeout. The
 * batch as a whole has no limit of its own; the test's timeout is the only cap. Either failure
 * prints the last counts read and when the batch last advanced, so a slow batch and a stopped one
 * can be told apart.
 *
 * @param page The page with a document open.
 * @param options The failure message, and the row count the panel must show if it is known.
 * @returns The number of rows in the finished panel.
 */
export async function expectLayerThumbnailsToSettle(
  page: Page,
  options: { message: string; rows?: number },
): Promise<number> {
  // A debugger run disables the timeout, which reads as zero.
  const { timeout } = test.info();
  const observe = trackLayerThumbnails({
    stallMs: timeout ? stallGuardFor(timeout) : kStallGuardMs,
    rows: options.rows,
  });
  let last = observe(null);
  await expect
    .poll(async () => {
      last = observe(
        await page.evaluate(() =>
          (window as unknown as { __donnerLayerThumbnailStats?: Record<string, number> })
            .__donnerLayerThumbnailStats ?? null
        ),
      );
      return { waiting: last.state === "waiting", ...last };
      // Zero leaves the test's own timeout as the limit.
    }, { message: options.message, timeout: 0, intervals: [16, 25, 50, 100] })
    .toEqual(expect.objectContaining({ waiting: false }));
  expect(last, options.message).toEqual(expect.objectContaining({ state: "settled" }));
  return last.rows;
}
