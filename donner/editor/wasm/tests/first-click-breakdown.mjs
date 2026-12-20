// Splits the time from a click to the presentation of its result into what the GPU queue still had
// to finish from before the click and what came after, from the bridge's queue timeline.
//
// The timeline is what `__donnerReadGpuTimeline` returns, with every time converted to the page
// clock. A submission entry is ["s", device, serial, buffers, draws, submittedAt, completedAt],
// with completedAt 0 while it has not completed. A pipeline entry is
// ["p", device, createdAt, compiledAt, shared], with compiledAt 0 until the pipeline is compiled,
// asynchronously or at first use. A first-use entry ["c", device, at, entryPoint] records a
// pipeline created synchronously where a pass first needed it. The library keeps the latest 1024
// entries, so after a busy boot the earliest may be gone and the counts below are lower bounds.

/**
 * @param {Array<Array<string|number>>} timeline Queue timeline on the page clock.
 * @param {{clickAt: number, completedAt: number, presentedAt: number}} times Page-clock times of
 *     the click, of the worker completing the clicked document's raster, and of the frame that
 *     presented it.
 * @returns {{
 *   presentedMs: number,
 *   resultCompletedMs: number,
 *   queueBacklogMs: number | null,
 *   handoffMs: number | null,
 *   submissionsAheadOfClick: number,
 *   pipelinesCompilingAtClick: number | null,
 *   firstUsePipelineCompiles: number,
 * }} Durations relative to the click. queueBacklogMs is how long after the click the GPU retired
 *     the last submission made before it; handoffMs is what presentation took once both that
 *     backlog and the result were done. Both are null when a submission made before the click had
 *     not completed by the time the timeline was read, so the backlog end is unknown.
 *     firstUsePipelineCompiles counts synchronous first-use creations between the click and the
 *     presentation.
 */
export function firstClickBreakdown(timeline, { clickAt, completedAt, presentedAt }) {
  let backlogEnd = clickAt;
  let backlogKnown = true;
  let submissionsAheadOfClick = 0;
  // Null when the timeline predates compile tracking, whose pipeline entries carry no compile time.
  let pipelinesCompilingAtClick = null;
  let firstUsePipelineCompiles = 0;
  for (const entry of timeline) {
    if (entry[0] === "s" && entry[5] <= clickAt) {
      const completed = Number(entry[6]);
      if (completed <= 0) {
        backlogKnown = false;
      } else if (completed > clickAt) {
        submissionsAheadOfClick += 1;
        backlogEnd = Math.max(backlogEnd, completed);
      }
    } else if (entry[0] === "p" && entry.length >= 5) {
      pipelinesCompilingAtClick ??= 0;
      const compiled = Number(entry[3]);
      const compiling = entry[2] <= clickAt && entry[4] !== 1
        && (compiled <= 0 || compiled > clickAt);
      if (compiling) pipelinesCompilingAtClick += 1;
    } else if (entry[0] === "c" && entry[2] >= clickAt && entry[2] <= presentedAt) {
      firstUsePipelineCompiles += 1;
    }
  }
  const round = (value) => Math.round(value * 10) / 10;
  const queueBacklogMs = backlogKnown ? round(backlogEnd - clickAt) : null;
  const ready = Math.max(completedAt, backlogEnd);
  return {
    presentedMs: round(presentedAt - clickAt),
    resultCompletedMs: round(completedAt - clickAt),
    queueBacklogMs,
    handoffMs: backlogKnown ? round(Math.max(0, presentedAt - ready)) : null,
    submissionsAheadOfClick,
    pipelinesCompilingAtClick,
    firstUsePipelineCompiles,
  };
}

/**
 * Lists the drawing submissions of non-presenting devices that were on the GPU at a click. A
 * device that acquired a surface frame presents; the others render offscreen, as the raster worker
 * does for a sample preview.
 *
 * @param {Array<Array<string|number>>} timeline Queue timeline on the page clock.
 * @param {number} clickAt Page-clock time of the click.
 * @param {Record<string, number>} [seenSerials] Per device, the highest submission serial already
 *     seen; a submission at or below it is left out.
 * @returns {Array<{device: number, serial: number, draws: number, submittedAt: number,
 *     completedAt: number}>} Submissions made at or before the click that completed after it, or
 *     had not completed when the timeline was read (completedAt 0).
 */
export function offscreenSubmissionsAtClick(timeline, clickAt, seenSerials = {}) {
  const presenting = new Set(timeline.filter((entry) => entry[0] === "a").map((entry) => entry[1]));
  return timeline
    .filter((entry) =>
      entry[0] === "s" && !presenting.has(entry[1]) && Number(entry[4]) > 0
      && Number(entry[2]) > (seenSerials[String(entry[1])] ?? 0) && Number(entry[5]) <= clickAt
      && (Number(entry[6]) <= 0 || Number(entry[6]) > clickAt)
    )
    .map((entry) => ({
      device: Number(entry[1]),
      serial: Number(entry[2]),
      draws: Number(entry[4]),
      submittedAt: Number(entry[5]),
      completedAt: Number(entry[6]),
    }));
}

/**
 * @param {Array<Array<string|number>>} timeline Queue timeline.
 * @returns {Record<string, number>} Per non-presenting device, its highest submission serial.
 */
export function offscreenSubmissionSerials(timeline) {
  const presenting = new Set(timeline.filter((entry) => entry[0] === "a").map((entry) => entry[1]));
  const serials = {};
  for (const entry of timeline) {
    if (entry[0] === "s" && !presenting.has(entry[1])) {
      serials[String(entry[1])] = Math.max(serials[String(entry[1])] ?? 0, Number(entry[2]));
    }
  }
  return serials;
}
