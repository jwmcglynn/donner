/**
 * Follows one batch of Layers panel thumbnails from the counters the editor publishes in
 * `__donnerLayerThumbnailStats`.
 *
 * The panel draws at most one row per frame, so how long a batch takes depends on the number of
 * rows and on how fast the host draws frames. A fixed time for the whole batch therefore fails on
 * a slow host that is still working. This follows the batch instead: it is stalled once no further
 * row has finished for `stallMs`, however long it has already run.
 *
 * A changed row count starts a new batch, which counts as an advance. Within one row count only a
 * new best counts, so a batch that keeps starting over still stalls. `renderAttempts` tells a
 * restart from a stop in a failure: it keeps growing while thumbnails are drawn again.
 *
 * @param {{stallMs: number, rows?: number, now?: () => number}} options `rows` is the row count
 *   the finished panel must show; without it, any count above one will do.
 */
export function trackLayerThumbnails({ stallMs, rows, now = () => performance.now() }) {
  const startedAt = now();
  let lastAdvanceAt = startedAt;
  let total = -1;
  let finished = 0;
  let textures = 0;
  return (stats) => {
    const at = now();
    const count = stats?.rowCount ?? 0;
    // A pass that waits for the canvas defers no row, but it has finished none either.
    const drawn = count - (stats?.deferredCount ?? 0)
      - (stats?.skippedForCanvasInvalidationCount ?? 0);
    const withTexture = stats?.textureSnapshotCount ?? 0;
    if (count !== total) {
      total = count;
      finished = drawn;
      textures = withTexture;
      lastAdvanceAt = at;
    } else if (drawn > finished || withTexture > textures) {
      finished = Math.max(finished, drawn);
      textures = Math.max(textures, withTexture);
      lastAdvanceAt = at;
    }
    const settled = (rows === undefined ? count > 1 : count === rows) && drawn === count
      && withTexture === count && (stats?.textureCount ?? 0) >= count;
    const stalled = !settled && at - lastAdvanceAt >= stallMs;
    return {
      state: settled ? "settled" : stalled ? "stalled" : "waiting",
      rows: count,
      drawnRows: drawn,
      rowsWithTexture: withTexture,
      textures: stats?.textureCount ?? 0,
      renderAttempts: stats?.renderAttempts ?? 0,
      lastAdvanceMs: Math.round(lastAdvanceAt - startedAt),
      elapsedMs: Math.round(at - startedAt),
    };
  };
}
