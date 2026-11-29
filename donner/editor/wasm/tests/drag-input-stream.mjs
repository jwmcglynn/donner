/**
 * One measured drag of the responsiveness lane: the input stream it dispatches into the editor
 * canvas, the frames sampled while it runs, and which of its inputs those frames completed.
 *
 * `streamDragInputs` runs in the page. Playwright serializes it, so it reads only its argument
 * and browser globals. It presses at `start`, moves 60 times 16 ms apart, releases, and samples
 * the editor's frame loop and presentation statistics on every animation frame from the press
 * until the release frame completes or the release stall guard, `kReleaseFrameTimeoutMs` after
 * the mouse up, expires. It returns that frame when it completed in time, and null otherwise.
 * The release frame is the only frame certain to represent the final input, and when every held
 * frame lags behind the pointer it is the only one that completes any input. On a slow runner it
 * can complete seconds after the release (#2106); a sampler that stopped observing earlier than
 * the release requirement read a slow but complete drag as one in which no input completed.
 *
 * The rest runs in Node on the returned stream, so the spec and its Node tests share one reading.
 *
 * Plain JavaScript with no module-only features beyond `export`, so Playwright can load it from a
 * TypeScript spec.
 */

/**
 * The release stall guard: how long after the mouse up the frame that represents the release, at
 * the current camera, may take to complete, measured once. It is the only deadline on the release
 * and equals the bound the release had before it was measured once: a 500 ms sampler window, an
 * idle wait of up to 15 s, then a 5 s release poll. It only catches a release that never arrives;
 * how long the release takes is measured by the input latency and stall gates. The sampler
 * observes the drag until then, and the spec fails a drag whose release frame missed it before it
 * reads which inputs completed.
 */
export const kReleaseFrameTimeoutMs = 20500;
export const kPresentationSamplePollMs = 8;
const kPointerMatchTolerance = 1e-6;

/**
 * @typedef {{ inputRepresented: boolean, mouseDown: boolean, completedSerial: number,
 *   completedAtMs: number, pointerX: number, pointerY: number,
 *   viewportZoom: number }} DragPresentation
 *   The editor's completed-frame presentation statistics, as far as a drag reads them.
 * @typedef {{ frame: number, atMs: number, pointerX?: number, pointerY?: number,
 *   selectedCount?: number, dragging?: boolean, workerMs?: number, completedResults?: number,
 *   readbackCount?: unknown, readbackPollIterations?: unknown,
 *   presentation?: DragPresentation }} DragFrame One sampled editor frame.
 * @typedef {{ startedAtMs: number, pressDispatchedAtMs: number, finishedAtMs: number,
 *   dispatchTimes: number[],
 *   dispatchPoints: Array<{ x: number, y: number }>, frames: DragFrame[],
 *   start: { x: number, y: number }, end: { x: number, y: number }, releasedAtMs: number,
 *   releaseFrame: DragPresentation | null }} DragStream One drag's dispatched inputs, sampled
 *   frames, mouse-up time, and its release frame if that completed by the release deadline.
 */

/**
 * Press, drag and release in the page, sampling the editor's frame statistics.
 * @param {{ start: { x: number, y: number }, direction: number,
 *   releaseFrameTimeoutMs: number, presentationSamplePollMs: number }} options Where the drag
 *   starts, the signed fraction of its
 *   120 by 72 pixel travel, and `kReleaseFrameTimeoutMs`.
 * @returns {Promise<DragStream>}
 */
export async function streamDragInputs({ start, direction, releaseFrameTimeoutMs, presentationSamplePollMs }) {
  const state = window;
  const canvas = document.querySelector("canvas#canvas");
  const dispatch = (type, x, y, buttons) => {
    canvas.dispatchEvent(
      new MouseEvent(type, {
        bubbles: true,
        cancelable: true,
        view: window,
        clientX: x,
        clientY: y,
        button: 0,
        buttons,
      }),
    );
  };
  const frames = [];
  const dispatchTimes = [];
  const dispatchPoints = [];
  let previousCompletedSerial = 0;
  let previousFrame = state.__donnerFrameLoopStats?.renderedFrames ?? 0;
  let observing = true;
  let sampleId = 0;
  let sampleTimeoutId = 0;
  // Samples the current frame when it differs from the last sample. The stream keeps at most 256
  // samples before the final one, which follows the release wait, so it holds the release frame
  // whenever that completed in time.
  const sample = (final) => {
    const loop = state.__donnerFrameLoopStats;
    const presentation = state.__donnerPresentationQueueStats;
    if (
      loop
      && (loop.renderedFrames !== previousFrame
        || (presentation?.completedSerial ?? 0) !== previousCompletedSerial)
      && (frames.length < 256 || final)
    ) {
      previousCompletedSerial = presentation?.completedSerial ?? 0;
      previousFrame = loop.renderedFrames;
      frames.push({
        frame: loop.renderedFrames,
        atMs: loop.lastFrameAtMs,
        pointerX: state.__donnerInteractionStats?.pointerX,
        pointerY: state.__donnerInteractionStats?.pointerY,
        selectedCount: state.__donnerInteractionStats?.selectedCount,
        dragging: state.__donnerInteractionStats?.dragging,
        workerMs: state.__donnerWorkerStats?.workerMs,
        completedResults: state.__donnerWorkerStats?.completedResults,
        presentation,
        readbackCount: state.__donnerWorkerStats?.readbackCount,
        readbackPollIterations: state.__donnerWorkerStats?.readbackPollIterations,
      });
    }
  };
  const observe = () => {
    sample(false);
    if (observing) sampleId = requestAnimationFrame(observe);
  };
  // GPU submission completion is not synchronized to animation frames. In particular, Firefox can
  // publish two completed held-drag presentations between successive rAF callbacks. Poll the
  // bounded completion snapshot as well so a later completion cannot erase evidence of the first.
  const observeCompletion = () => {
    sample(false);
    if (observing) sampleTimeoutId = setTimeout(observeCompletion, presentationSamplePollMs);
  };
  const startedAtMs = performance.now();
  observe();
  observeCompletion();
  const pressDispatchedAtMs = performance.now();
  dispatch("mousedown", start.x, start.y, 1);
  let end = start;
  let releasedAtMs = 0;
  let releaseFrame = null;
  try {
    await new Promise((resolve) => {
      let step = 0;
      const move = () => {
        ++step;
        const fraction = step / 60;
        end = {
          x: Math.round(start.x + direction * 120 * fraction),
          y: Math.round(start.y + direction * 72 * fraction),
        };
        dispatchTimes.push(performance.now());
        dispatchPoints.push(end);
        dispatch("mousemove", end.x, end.y, 1);
        if (step < 60) setTimeout(move, 16);
        else resolve();
      };
      setTimeout(move, 16);
    });
  } finally {
    releasedAtMs = performance.now();
    dispatch("mouseup", end.x, end.y, 0);
    if (state.__donnerPresentationQueueStats) {
      const deadline = releasedAtMs + releaseFrameTimeoutMs;
      await new Promise((resolve) => {
        const finish = () => {
          const frame = state.__donnerPresentationQueueStats;
          const viewport = state.__donnerViewportStats;
          if (
            frame?.inputRepresented && !frame.mouseDown && frame.pointerX === end.x
            && frame.pointerY === end.y && frame.completedAtMs <= deadline && viewport
            && Math.abs(frame.viewportZoom - viewport.zoom) < 0.001
          ) {
            releaseFrame = { ...frame };
            resolve();
          } else if (performance.now() >= deadline) resolve();
          else setTimeout(finish, 8);
        };
        finish();
      });
    }
    observing = false;
    cancelAnimationFrame(sampleId);
    clearTimeout(sampleTimeoutId);
    sample(true);
  }
  const stream = {
    startedAtMs,
    pressDispatchedAtMs,
    finishedAtMs: performance.now(),
    dispatchTimes,
    dispatchPoints,
    frames,
    start,
    end,
    releasedAtMs,
    releaseFrame,
  };
  state.__donnerLastDragStream = stream;
  return stream;
}

/**
 * Whether a sampled frame completed after this drag began and independently claims that its sealed
 * pointer/button input is represented by the pixels. Callers separately match that pointer to an
 * input dispatched before the completion.
 * @param {DragFrame} frame Sampled frame.
 * @param {DragStream} stream The drag's stream.
 * @param {number} baselineSerial Completed serial before the drag started.
 * @returns {boolean}
 */
function completesThisDrag(frame, stream, baselineSerial) {
  return Boolean(
    frame.presentation?.inputRepresented
      && frame.presentation.completedSerial > baselineSerial
      && frame.presentation.completedAtMs >= stream.startedAtMs,
  );
}

function matchesDispatchedPoint(point, presentation) {
  return Math.abs(point.x - presentation.pointerX) <= kPointerMatchTolerance
    && Math.abs(point.y - presentation.pointerY) <= kPointerMatchTolerance;
}

/**
 * For each dispatched input, the time from its dispatch to the first sampled frame that completed
 * it or a later input of the drag. An input no sampled frame completed has no latency.
 * @param {DragStream} stream The drag's stream.
 * @param {number} baselineSerial Completed serial before the drag started.
 * @returns {number[]} One latency in milliseconds per completed input, in dispatch order.
 */
export function dragInputLatencies(stream, baselineSerial) {
  return stream.dispatchPoints.flatMap((point, index) => {
    const frame = stream.frames.find((sample) =>
      completesThisDrag(sample, stream, baselineSerial)
      && stream.dispatchPoints.findLastIndex((applied, appliedIndex) =>
          matchesDispatchedPoint(applied, sample.presentation)
          && stream.dispatchTimes[appliedIndex] <= sample.presentation.completedAtMs
        ) >= index
      && sample.presentation.completedAtMs >= stream.dispatchTimes[index]
    );
    return frame ? [frame.presentation.completedAtMs - stream.dispatchTimes[index]] : [];
  });
}

/**
 * For each dispatched input, the time from its dispatch to completion, or to fallbackEndMs
 * (defaulting to stream.finishedAtMs) when no sampled frame completed it, so dropped inputs
 * contribute their full wait duration to latency distributions instead of being omitted.
 * @param {DragStream} stream The drag's stream.
 * @param {number} baselineSerial Completed serial before the drag started.
 * @param {number} [fallbackEndMs] End timestamp used for uncompleted inputs.
 * @returns {number[]} One latency in milliseconds per dispatched input, in dispatch order.
 */
export function uncensoredDragInputLatencies(
  stream,
  baselineSerial,
  fallbackEndMs = stream.finishedAtMs,
) {
  return stream.dispatchPoints.map((point, index) => {
    const frame = stream.frames.find((sample) =>
      completesThisDrag(sample, stream, baselineSerial)
      && stream.dispatchPoints.findLastIndex((applied, appliedIndex) =>
          matchesDispatchedPoint(applied, sample.presentation)
          && stream.dispatchTimes[appliedIndex] <= sample.presentation.completedAtMs
        ) >= index
      && sample.presentation.completedAtMs >= stream.dispatchTimes[index]
    );
    const endMs = frame ? frame.presentation.completedAtMs : fallbackEndMs;
    return Math.max(0, endMs - stream.dispatchTimes[index]);
  });
}

/**
 * The sampled frames that completed one of the drag's inputs, one per completed serial, in
 * completion order.
 * @param {DragStream} stream The drag's stream.
 * @param {number} baselineSerial Completed serial before the drag started.
 * @returns {DragFrame[]}
 */
export function completedDragFrames(stream, baselineSerial) {
  const completions = new Map();
  for (const frame of stream.frames) {
    if (
      completesThisDrag(frame, stream, baselineSerial)
      && ((frame.presentation.mouseDown
          && stream.pressDispatchedAtMs <= frame.presentation.completedAtMs
          && matchesDispatchedPoint(stream.start, frame.presentation))
        || stream.dispatchPoints.some((point, index) =>
          matchesDispatchedPoint(point, frame.presentation)
            && stream.dispatchTimes[index] <= frame.presentation.completedAtMs
        ))
    ) {
      completions.set(frame.presentation.completedSerial, frame);
    }
  }
  return [...completions.values()];
}

/**
 * How many distinct pointer positions the completed frames represent while the button is held.
 * @param {DragFrame[]} completedFrames Frames from `completedDragFrames`.
 * @returns {number}
 */
export function heldDragPositionCount(completedFrames) {
  return new Set(
    completedFrames.filter((frame) => frame.presentation.mouseDown)
      .map((frame) => `${frame.presentation.pointerX},${frame.presentation.pointerY}`),
  ).size;
}

/**
 * Count distinct represented input positions that completed during the physical hold.
 * A represented press counts once. Passing still requires a dispatched, materially moved position.
 * The page records both dispatch and completion in its performance clock.
 * @param {DragStream} stream The measured drag.
 * @param {DragFrame[]} completedFrames Frames from `completedDragFrames`.
 * @returns {number}
 */
export function physicallyHeldDragPositionCount(stream, completedFrames) {
  const positions = new Set();
  for (const { presentation } of completedFrames) {
    if (!presentation.mouseDown || presentation.completedAtMs < stream.pressDispatchedAtMs
      || presentation.completedAtMs >= stream.releasedAtMs) {
      continue;
    }
    if (matchesDispatchedPoint(stream.start, presentation)) {
      positions.add(`${stream.start.x},${stream.start.y}`);
      continue;
    }
    const index = stream.dispatchPoints.findLastIndex((point, index) =>
      matchesDispatchedPoint(point, presentation)
      && stream.dispatchTimes[index] <= presentation.completedAtMs
    );
    if (index >= 0) {
      const { x, y } = stream.dispatchPoints[index];
      positions.add(`${x},${y}`);
    }
  }
  return positions.size;
}
