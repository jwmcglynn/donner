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
 *   completedAtMs: number, pointerX: number, pointerY: number, viewportZoom: number,
 *   framesInFlight: number, oldestSerial: number, frameId: number, captureId: number,
 *   producerGeneration: number, admissionSequence: number, currentProducer: boolean,
 *   inputSealedAtMs: number, documentGeneration: number, frameVersion: number }} DragPresentation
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
 *   releaseFrameTimeoutMs: number, presentationSamplePollMs: number,
 *   historicalBaseline?: boolean }} options Where the drag
 *   starts, the signed fraction of its
 *   120 by 72 pixel travel, and `kReleaseFrameTimeoutMs`.
 * @returns {Promise<DragStream>}
 */
export async function streamDragInputs({
  start, direction, releaseFrameTimeoutMs, presentationSamplePollMs, historicalBaseline = false,
}) {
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
    // A frame sealed before mouseup can be missing from the latest completed snapshot.
    // Require both a new admission and input sealed after dispatch on the page clock.
    const lastCompleted = state.__donnerPresentationQueueStats?.admissionSequence;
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
            && (historicalBaseline || (
              frame.currentProducer === true && Number.isSafeInteger(lastCompleted)
              && frame.admissionSequence > lastCompleted && frame.completedAtMs >= releasedAtMs
              && Number.isFinite(frame.inputSealedAtMs) && frame.inputSealedAtMs >= releasedAtMs
            ))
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

const kZoomMatchTolerance = 1e-4;

/**
 * Whether all admitted presentations and the worker result accepted for display have retired.
 * A queue can empty between adoption and the first submission carrying that result. Overview
 * infill changes coverage but retains the active capture. Match the actual active frame that an
 * accepted worker result requires, without crediting infill as a displayed worker capture.
 * @param {{ presentation?: DragPresentation, worker?: { acceptedForPresentation?: boolean,
 *   activeCaptureId?: number, presentationAdmissionSequence?: number,
 *   presentationProducerGeneration?: number, documentGeneration?: number, frameVersion?: number,
 *   captureId?: number } }} current Same-turn queue and worker samples.
 * @returns {boolean}
 */
export function presentationWorkComplete(current) {
  const frame = current.presentation;
  if (!frame || frame.framesInFlight !== 0 || frame.oldestSerial !== 0) return false;
  const worker = current.worker;
  if (worker?.acceptedForPresentation !== true) return true;
  return Number.isSafeInteger(worker.activeCaptureId) && worker.activeCaptureId > 0
    && frame.currentProducer === true && frame.producerGeneration === worker.presentationProducerGeneration
    && frame.admissionSequence > worker.presentationAdmissionSequence
    && frame.documentGeneration === worker.documentGeneration
    && frame.frameVersion === worker.frameVersion && frame.captureId === worker.activeCaptureId;
}

/**
 * Whether editor work is idle and, when input is owed, the latest completed full frame represents
 * it. A newer current producer may replace the obligated capture, but only a represented frame at
 * or after the window-owned admission boundary can satisfy it.
 * @param {{ interaction?: { pendingClick?: boolean, workerBusy?: boolean,
 *   renderRequestPending?: boolean, viewportSettlePending?: boolean, dragging?: boolean,
 *   pointerX?: number, pointerY?: number }, presentation?: DragPresentation }} current Snapshot.
 * @param {DragPresentation | null | undefined} obligation Paired input frame already observed, or
 * no obligation for non-interactive idle.
 * @returns {boolean}
 */
export function representedPresentationIdle(current, obligation) {
  const interaction = current?.interaction;
  if (!interaction || interaction.pendingClick !== false || interaction.workerBusy !== false
      || interaction.renderRequestPending !== false
      || interaction.viewportSettlePending !== false) {
    return false;
  }
  if (!obligation) return true;
  const point = { x: obligation.pointerX, y: obligation.pointerY };
  const completion = current?.presentation;
  if (!completion || !presentationWorkComplete(current)
      || completion.currentProducer !== true || completion.inputRepresented !== true
      || completion.mouseDown !== false || interaction.dragging !== false
      || !matchesDispatchedPoint(point, completion)
      || !matchesDispatchedPoint(point, interaction)
      || !Number.isFinite(completion.viewportZoom) || !Number.isFinite(obligation.viewportZoom)
      || Math.abs(completion.viewportZoom - obligation.viewportZoom) > kZoomMatchTolerance
      || completion.admissionSequence < obligation.admissionSequence
      || completion.documentGeneration !== obligation.documentGeneration
      || completion.frameVersion < obligation.frameVersion) {
    return false;
  }
  for (const frame of [completion, obligation]) {
    if (![frame.admissionSequence, frame.documentGeneration, frame.frameVersion,
      frame.producerGeneration, frame.frameId, frame.captureId].every(Number.isSafeInteger)) {
      return false;
    }
  }
  if (completion.producerGeneration === obligation.producerGeneration) {
    return completion.frameId >= obligation.frameId && completion.captureId >= obligation.captureId;
  }
  return true;
}

/**
 * Return the legacy zoom observation for a diagnostic comparison with an earlier bundle.
 * This samples the frame loop. It cannot establish that the GPU presented the zoom.
 * @param {{viewport?: {zoom?: number}, frameLoop?: {renderedFrames?: number}}} prior
 * @param {{viewport?: {zoom?: number}, frameLoop?: {renderedFrames?: number,
 *   lastFrameAtMs?: number}, input?: {atMs?: number}}} current
 */
export function observedZoomFrameMs(prior, current) {
  const zoom = current?.viewport?.zoom;
  const at = current?.input?.atMs;
  const frame = current?.frameLoop?.lastFrameAtMs;
  if (!Number.isFinite(zoom) || zoom === prior?.viewport?.zoom
    || (current?.frameLoop?.renderedFrames ?? 0) <= (prior?.frameLoop?.renderedFrames ?? 0)
    || !Number.isFinite(at) || !Number.isFinite(frame) || frame < at) {
    return undefined;
  }
  return frame - at;
}

/**
 * Whether a zoom step has been applied and presented without comparing unrelated thread clocks
 * (#1675). Requires the viewport zoom to change, at least one new rendered frame, and (when
 * candidate presentation telemetry is present) a completed presentation strictly after the prior
 * submitted serial whose viewport zoom matches the new zoom. Falls back to the legacy clock check
 * only for historical baseline bundles that publish no presentation queue stats.
 * @param {{ viewport?: { zoom?: number }, frameLoop?: { renderedFrames?: number },
 *   presentation?: { submittedSerial?: number } }} prior Snapshot before dispatching the wheel.
 * @param {{ viewport?: { zoom?: number }, frameLoop?: { renderedFrames?: number,
 *   lastFrameAtMs?: number }, input?: { atMs?: number },
 *   presentation?: { completedSerial?: number, viewportZoom?: number } }} current Current snapshot.
 * @returns {boolean}
 */
export function zoomStepPresented(prior, current) {
  const priorZoom = prior?.viewport?.zoom;
  const currentZoom = current?.viewport?.zoom;
  if (typeof currentZoom !== "number" || currentZoom === priorZoom) return false;
  if ((current?.frameLoop?.renderedFrames ?? 0) <= (prior?.frameLoop?.renderedFrames ?? 0)) {
    return false;
  }
  if (current?.presentation) {
    const priorSubmittedSerial = prior?.presentation?.submittedSerial ?? 0;
    return (current.presentation.completedSerial ?? 0) > priorSubmittedSerial
      && typeof current.presentation.viewportZoom === "number"
      && Math.abs(current.presentation.viewportZoom - currentZoom) <= kZoomMatchTolerance;
  }
  return (current?.frameLoop?.lastFrameAtMs ?? 0) >= (current?.input?.atMs ?? Infinity);
}

/**
 * Whether a settled click has landed and been presented (#1683). Requires selection to be active
 * with no pending click, and (for candidate bundles) a released-button presentation completed
 * strictly after the pre-click frameId, submittedSerial, and completedSerial at the clicked point.
 * Accepts either a paired frame (`inputRepresented === true`) or an idle follow-up frame that
 * cleared `inputRepresented` while keeping selection and pointer position intact.
 * @param {{ presentation?: { frameId?: number, submittedSerial?: number,
 *   completedSerial?: number } }} beforeClick Snapshot before dispatching the click.
 * @param {{ interaction?: { selectedCount?: number, pendingClick?: boolean,
 *   pointerX?: number, pointerY?: number }, presentation?: { frameId?: number,
 *   completedSerial?: number, pointerX?: number, pointerY?: number, mouseDown?: boolean,
 *   inputRepresented?: boolean } }} current Current snapshot.
 * @param {{ x: number, y: number }} point Clicked canvas point.
 * @param {{ candidate?: boolean }} [options] Whether candidate presentation telemetry is required.
 * @returns {boolean}
 */
export function settledClickPresented(beforeClick, current, point, { candidate = true } = {}) {
  if (current?.interaction?.selectedCount !== 1) return false;
  if (current?.interaction?.pendingClick === true) return false;
  if (!candidate) return true;
  const completion = current?.presentation;
  if (!completion) return false;
  const priorFrameId = beforeClick?.presentation?.frameId ?? 0;
  const priorSubmittedSerial = beforeClick?.presentation?.submittedSerial ?? 0;
  const priorCompletedSerial = beforeClick?.presentation?.completedSerial ?? 0;
  if ((completion.frameId ?? 0) <= priorFrameId) return false;
  if (completion.mouseDown !== false) return false;
  if ((completion.completedSerial ?? 0) <= priorSubmittedSerial) return false;
  if ((completion.completedSerial ?? 0) <= priorCompletedSerial) return false;
  if (!matchesDispatchedPoint(point, completion)) return false;
  if (completion.inputRepresented === true) return true;
  return typeof current.interaction.pointerX === "number"
    && typeof current.interaction.pointerY === "number"
    && matchesDispatchedPoint(point, {
      pointerX: current.interaction.pointerX,
      pointerY: current.interaction.pointerY,
    });
}

/**
 * Summarize interaction-layer promotion outcomes and compositor frame paths from worker results
 * captured around a drag (#2615).
 * @param {Array<{ interactionPromotion?: { requested?: boolean, result?: string | null } | null,
 *   fastPathFrames?: number, slowPathFramesWithDirty?: number,
 *   nothingToPresent?: boolean }>} workerResults
 * @returns {{
 *   promotions: Array<{ requested?: boolean, result?: string | null }>,
 *   admittedPromotions: Array<{ requested?: boolean, result?: string | null }>,
 *   owningTilesPromotions: Array<{ requested?: boolean, result?: string | null }>,
 *   refusedPromotions: Array<{ requested?: boolean, result?: string | null }>,
 *   fastPathFrames: number,
 *   slowPathFramesWithDirty: number,
 *   nothingToPresentCount: number,
 * }}
 */
export function summarizeDragPromotion(workerResults) {
  const promotions = workerResults
    .map((result) => result.interactionPromotion)
    .filter((promotion) => Boolean(promotion?.requested));
  const admittedPromotions = promotions.filter((promotion) => promotion.result === "PromotedLayer");
  const owningTilesPromotions = promotions.filter(
    (promotion) => promotion.result === "OwningTilesRequired",
  );
  const refusedPromotions = promotions.filter(
    (promotion) => promotion.result !== "PromotedLayer"
      && promotion.result !== "OwningTilesRequired",
  );
  const fastPathFrames = workerResults.reduce(
    (sum, result) => sum + (Number.isFinite(result.fastPathFrames) ? result.fastPathFrames : 0),
    0,
  );
  const slowPathFramesWithDirty = workerResults.reduce(
    (sum, result) =>
      sum + (Number.isFinite(result.slowPathFramesWithDirty) ? result.slowPathFramesWithDirty : 0),
    0,
  );
  const nothingToPresentCount = workerResults.filter(
    (result) => result.nothingToPresent === true,
  ).length;
  return {
    promotions,
    admittedPromotions,
    owningTilesPromotions,
    refusedPromotions,
    fastPathFrames,
    slowPathFramesWithDirty,
    nothingToPresentCount,
  };
}

/**
 * Evaluate the drag contract from observed promotion outcomes and drag invariants (#2615).
 *
 * - Always checks the runner-speed-independent drag invariants: drag mode entered,
 *   `nothingToPresentCount === 0`, release frame present, and settled at release.
 * - Accepts `PromotedLayer` for normal fast-path drags and `OwningTilesRequired` when
 *   `allowOwningTiles` is true (e.g., masked-child drags such as `geode-crown`), keeping
 *   `checkHeldPositions: true` for both fast-path modes.
 * - Rejects unexpected `OwningTilesRequired` when `allowOwningTiles` is false.
 * - When promotion was refused (`MemoryLimit`, `LayerLimit`, etc.), classifies the drag as
 *   `refused-slow-path`, reports the refusal reason(s), and sets `checkHeldPositions: false` so a
 *   refused drag does not also fail with a host-speed-dependent held-position count.
 * @param {{
 *   allowOwningTiles?: boolean,
 *   promotionSummary: ReturnType<typeof summarizeDragPromotion>,
 *   enteredDragMode: boolean,
 *   nothingToPresentCount: number,
 *   releaseFramePresent: boolean,
 *   settledAtRelease: boolean,
 * }} input
 * @returns {{ mode: "fast-path" | "owning-tiles-fast-path" | "refused-slow-path",
 *   checkHeldPositions: boolean, failures: string[] }}
 */
export function evaluateDragContract({
  allowOwningTiles = false,
  promotionSummary,
  enteredDragMode,
  nothingToPresentCount,
  releaseFramePresent,
  settledAtRelease,
}) {
  const failures = [];
  if (!enteredDragMode) {
    failures.push("drag must enter drag mode");
  }
  if (nothingToPresentCount !== 0) {
    failures.push(
      `drag must not report nothingToPresent frames (got ${nothingToPresentCount})`,
    );
  }
  if (!releaseFramePresent) {
    failures.push("drag release must reach a current paired frame at the requested camera");
  }
  if (!settledAtRelease) {
    failures.push("drag presented frame after idle must represent the final pointer and camera");
  }
  if (promotionSummary.refusedPromotions.length > 0) {
    const reasons = promotionSummary.refusedPromotions
      .map((promotion) => promotion.result ?? "unknown")
      .join(", ");
    failures.push(
      `expected fast-path drag, but ${promotionSummary.refusedPromotions.length} `
        + `promotion request(s) were refused: ${reasons}`,
    );
    return { mode: "refused-slow-path", checkHeldPositions: false, failures };
  }
  if (promotionSummary.owningTilesPromotions.length > 0) {
    if (!allowOwningTiles) {
      failures.push(
        `expected PromotedLayer fast-path drag, but ${promotionSummary.owningTilesPromotions.length} `
          + "promotion request(s) returned OwningTilesRequired",
      );
      return { mode: "fast-path", checkHeldPositions: true, failures };
    }
    return { mode: "owning-tiles-fast-path", checkHeldPositions: true, failures };
  }
  return { mode: "fast-path", checkHeldPositions: true, failures };
}
