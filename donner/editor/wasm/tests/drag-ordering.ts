import {
  type CompositedSample,
  contentExtentCenter,
  type DragRegression,
  dragRegressions,
  type DrawnDragPosition,
  type SecondRead,
} from "./composited-probe";

interface Rect {
  x: number;
  y: number;
  width: number;
  height: number;
}

/** Limits of the ordering check; every use of `dragRegressions` in the drag test shares them. */
export const kDragTolerancePx = 1.0;
export const kMinimumPointerDeltaCssPx = 2.0;

/**
 * How many editor frames after the last sampled one the record must also cover. The canvas can
 * show a submitted frame before the editor sees its completion, so the pixels of a sample can
 * belong to a frame that the record lists later.
 */
export const kFramesAheadOfCompletion = 4;

export const kOrderingDrag = {
  dx: -140,
  dy: -70,
  reversals: 3,
  reversalAmplitudePx: 90,
} as const;

export const kOldOrderingCssPerSample = { x: 320 / 96, y: 250 / 96 };

export function orderingTrajectoryRegion(
  initial: Rect,
): Rect & { sampleWidth: number; sampleHeight: number } {
  let minDx = 0;
  let maxDx = 0;
  let minDy = 0;
  let maxDy = 0;
  // Bound the exact continuous path used by dragStream. 4096 subdivisions put the largest
  // unsampled gap below 0.25 CSS px; the 4px AA/selection margin dominates that gap.
  for (let step = 0; step <= 4096; ++step) {
    const fraction = step / 4096;
    const swing = Math.sin(fraction * Math.PI * kOrderingDrag.reversals);
    const dx = kOrderingDrag.dx * fraction + kOrderingDrag.reversalAmplitudePx * swing;
    const dy = kOrderingDrag.dy * fraction + kOrderingDrag.reversalAmplitudePx * 0.5 * swing;
    minDx = Math.min(minDx, dx);
    maxDx = Math.max(maxDx, dx);
    minDy = Math.min(minDy, dy);
    maxDy = Math.max(maxDy, dy);
  }
  const margin = 4;
  const region = {
    x: initial.x + minDx - margin,
    y: initial.y + minDy - margin,
    width: initial.width + maxDx - minDx + margin * 2,
    height: initial.height + maxDy - minDy + margin * 2,
  };
  return {
    ...region,
    sampleWidth: Math.ceil(region.width / kOldOrderingCssPerSample.x),
    sampleHeight: Math.ceil(region.height / kOldOrderingCssPerSample.y),
  };
}

/**
 * Confirm a centroid-based ordering candidate using the filled body below the position chip.
 * The chip can cover the blue rectangle's top edge as it enters the artboard corner. Its first
 * appearance changes both the full blue centroid and the quantized top extent, even when the
 * unoccluded body holds its position. A genuine older frame moves the body's side and bottom
 * edges too. Missing or insufficient retained pixels keep the original violation fail-closed.
 */
export function confirmBlueBodyRegressions(
  candidates: readonly DragRegression[],
  bodies: ReadonlyArray<readonly [CompositedSample, CompositedSample] | null>,
  trace: ReadonlyArray<readonly [number, number, number]>,
  maxLatencyMs: number,
): DragRegression[] {
  return candidates.filter((_, index) => {
    const pair = bodies[index];
    return pair === null
      || dragRegressions(
          pair,
          trace,
          kDragTolerancePx,
          kMinimumPointerDeltaCssPx,
          maxLatencyMs,
        ).length > 0;
  });
}

/** What the page recorded around a drag, for `judgeStaleReadbacks`. */
export interface StaleReadbackEvidence {
  /** Playwright's browser name. */
  engine: string;
  samples: readonly CompositedSample[];
  secondReads: readonly SecondRead[];
  drawnDragPositions: readonly DrawnDragPosition[] | null;
  trace: ReadonlyArray<readonly [number, number, number]>;
  /** Read-back px per CSS px. */
  readbackScale: { x: number; y: number };
  maxLatencyMs: number;
}

export interface StaleReadbackVerdict {
  /** Violations that stand. */
  violations: DragRegression[];
  /** The one violation shown to be a stale read-back, with its data, or null. */
  excused: Record<string, unknown> | null;
  /** Every reason why the violations that stand were not excused. */
  reasons: string[];
}

/** Whether two samples show the same picture: matching pixels, centroid and bounding box. */
function samePicture(a: CompositedSample, b: CompositedSample): boolean {
  return a.drawOk && b.drawOk
    && a.coloredPixels === b.coloredPixels
    && a.coloredCentroidX === b.coloredCentroidX
    && a.coloredCentroidY === b.coloredCentroidY
    && a.coloredMinX === b.coloredMinX
    && a.coloredMinY === b.coloredMinY
    && a.coloredWidth === b.coloredWidth
    && a.coloredHeight === b.coloredHeight;
}

/** Whether `sample` is older than `before` along the violation's drag direction, same limits. */
function isBehind(
  before: CompositedSample,
  sample: CompositedSample,
  { pointerDx, pointerDy }: DragRegression,
): boolean {
  const length = Math.hypot(pointerDx, pointerDy);
  const along = (dx: number, dy: number): number => (dx * pointerDx + dy * pointerDy) / length;
  const from = contentExtentCenter(before);
  const to = contentExtentCenter(sample);
  return along(
        sample.coloredCentroidX - before.coloredCentroidX,
        sample.coloredCentroidY - before.coloredCentroidY,
      ) < -kDragTolerancePx
    && along(to.x - from.x, to.y - from.y) < 0;
}

/** The editor's drawn positions as samples, so that the pixel check applies to them unchanged. */
function drawnPositionSamples(
  positions: readonly DrawnDragPosition[],
  scale: { x: number; y: number },
): CompositedSample[] {
  return positions.flatMap(({ x, y, zoom, completedAtMs }) => {
    if (x === null || y === null) return [];
    const centroid = { x: x * zoom * scale.x, y: y * zoom * scale.y };
    // Positions left of the read-back region are valid here; the check drops negative centroids.
    const offset = 1_000_000;
    return [{
      t: completedAtMs,
      drawOk: true,
      coloredPixels: 1,
      coloredCentroidX: centroid.x + offset,
      coloredCentroidY: centroid.y + offset,
      coloredMinX: centroid.x + offset,
      coloredMinY: centroid.y + offset,
      coloredWidth: 1,
      coloredHeight: 1,
    } as unknown as CompositedSample];
  });
}

/** Every reason why the editor's own record does not clear it between two samples. */
function editorRecordProblems(
  evidence: StaleReadbackEvidence,
  violation: DragRegression,
  firstIndex: number,
  lastIndex: number,
): string[] {
  const positions = evidence.drawnDragPositions;
  if (positions === null || positions.length === 0) return ["the editor recorded no positions"];
  const problems: string[] = [];
  if (
    positions.some((position, index) =>
      index > 0 && position.frameId < positions[index - 1].frameId
    )
  ) problems.push("the editor completed an older frame after a newer one");
  const frameIds: number[] = [];
  for (let index = firstIndex; index <= lastIndex; ++index) {
    const frameId = evidence.samples[index]?.presentedFrame?.frameId;
    if (
      frameId === undefined || !positions.some((position) => position.frameId === frameId)
    ) {
      problems.push(`sample ${index} has no recorded editor frame`);
    } else {
      frameIds.push(frameId);
    }
  }
  if (frameIds.length === 0) return problems;
  const first = Math.min(...frameIds);
  const lastSampled = Math.max(...frameIds);
  const ahead = [
    ...new Set(positions.map(({ frameId }) => frameId).filter((id) => id > lastSampled)),
  ].slice(0, kFramesAheadOfCompletion);
  if (ahead.length < kFramesAheadOfCompletion) problems.push("the editor record ends too early");
  const last = ahead.at(-1) ?? lastSampled;
  const window = positions.filter(({ frameId }) => frameId >= first && frameId <= last);
  const incomplete = window.find((position) =>
    !(position.presented && position.x !== null && position.y !== null
      && Number.isFinite(position.x) && Number.isFinite(position.y) && position.zoom > 0)
  );
  if (incomplete !== undefined) {
    problems.push(`editor frame ${incomplete.frameId} has no complete position`);
  }
  const gap = window.find(({ admissionSequence }, index) =>
    index > 0 && admissionSequence !== window[index - 1].admissionSequence + 1
  );
  if (gap !== undefined) problems.push(`the editor record misses frames before ${gap.frameId}`);
  // Compare every editor frame around the violation directly. The check below skips frame pairs
  // between which the pointer hardly moved, and frames that no sample saw are in here too.
  const beforeId = evidence.samples[violation.predecessorIndex].presentedFrame?.frameId ?? first;
  const around = drawnPositionSamples(
    window.filter(({ frameId }) => frameId >= beforeId),
    evidence.readbackScale,
  );
  const stepsBack =
    around.some((position, index) =>
      around.slice(0, index).some((earlier) => isBehind(earlier, position, violation))
    )
    || dragRegressions(
        drawnPositionSamples(positions, evidence.readbackScale),
        evidence.trace,
        kDragTolerancePx,
        kMinimumPointerDeltaCssPx,
        evidence.maxLatencyMs,
      ).length > 0;
  if (stepsBack) problems.push("the editor drew a position the drag had already left");
  return problems;
}

function judgeViolation(
  violation: DragRegression,
  evidence: StaleReadbackEvidence,
): { reasons: string[] } | { excused: Record<string, unknown> } {
  const { samples } = evidence;
  const before = samples[violation.predecessorIndex];
  const sample = samples[violation.sampleIndex];
  const next: CompositedSample | undefined = samples[violation.sampleIndex + 1];
  const second = evidence.secondReads.find((read) => read.sampleIndex === violation.sampleIndex)
    ?.sample;
  const isUsable = (picture: CompositedSample | undefined): picture is CompositedSample =>
    picture !== undefined && picture.drawOk && picture.coloredPixels > 0;
  const reasons: string[] = [];

  let earlierIndex = violation.predecessorIndex - 1;
  while (earlierIndex >= 0 && !samePicture(samples[earlierIndex], sample)) --earlierIndex;
  if (earlierIndex < 0) reasons.push("the picture matches no earlier picture of this drag");

  if (!isUsable(second)) {
    reasons.push("there is no usable second read");
  } else {
    if (
      sample.presentedFrame == null
      || second.presentedFrame?.frameId !== sample.presentedFrame.frameId
    ) reasons.push("the two reads do not both have the same completed frame");
    if (isBehind(before, second, violation)) reasons.push("the second read is old as well");
  }

  if (!isUsable(next)) {
    reasons.push("there is no usable next sample");
  } else if (isBehind(before, next, violation)) {
    reasons.push("the next sample is still old");
  }

  reasons.push(...editorRecordProblems(
    evidence,
    violation,
    earlierIndex < 0 ? violation.predecessorIndex : earlierIndex,
    next === undefined ? violation.sampleIndex : violation.sampleIndex + 1,
  ));
  if (reasons.length > 0 || second === undefined) return { reasons };

  const summary = (picture: CompositedSample) => ({
    t: picture.t,
    frameId: picture.presentedFrame?.frameId ?? null,
    centroid: [picture.coloredCentroidX, picture.coloredCentroidY],
    pixels: picture.coloredPixels,
  });
  return {
    excused: {
      sampleIndex: violation.sampleIndex,
      earlierIndex,
      earlierPictureAgeMs: sample.t - samples[earlierIndex].t,
      secondReadAfterMs: second.t - sample.t,
      before: summary(before),
      sample: summary(sample),
      second: summary(second),
      next: summary(next),
      editorPositions: evidence.drawnDragPositions?.filter((position) =>
        position.frameId >= (before.presentedFrame?.frameId ?? 0)
        && position.frameId <= (next.presentedFrame?.frameId ?? 0)
      ),
    },
  };
}

/**
 * Separate a stale read-back from an older frame.
 *
 * `drawImage` from the editor's canvas in Firefox sometimes returns a picture from a few hundred
 * milliseconds earlier for one read, although the editor drew newer frames. One violation per drag
 * is excused, in Firefox only, when ALL of this holds:
 *
 *  1. the editor's record has every submitted frame from the earlier picture to a few frames past
 *     the next sample, and the positions it drew during the drag pass this same check;
 *  2. the picture is exactly one that an earlier sample of this drag showed;
 *  3. a second read in the same task is not older than the sample before. Both reads must have a
 *     completed editor frame; it cannot change within a task, so that only guards against missing
 *     data;
 *  4. the next sample is not older than the sample before.
 *
 * Anything missing leaves the violation in place, and so does a second violation in the same drag.
 *
 * A right second read alone does not prove that the canvas was right. The editor draws from a
 * worker, so a new frame can reach the canvas between the two reads, and in recorded drags it often
 * did. One case therefore remains that this excuses wrongly: the editor records the right position,
 * presents old pixels for one sample, and replaces them between the reads. Such a fault would still
 * fail most runs, and every excuse is printed. `secondReadAfterMs` in it is the time between the
 * two reads.
 */
export function judgeStaleReadbacks(
  violations: readonly DragRegression[],
  evidence: StaleReadbackEvidence,
): StaleReadbackVerdict {
  const stands = (...reasons: string[]): StaleReadbackVerdict => ({
    violations: [...violations],
    excused: null,
    reasons,
  });
  if (violations.length === 0) return stands();
  if (evidence.engine !== "firefox") return stands("only Firefox returns stale read-backs");
  if (violations.length > 1) return stands("at most one stale read-back is excused per drag");
  const verdict = judgeViolation(violations[0], evidence);
  if ("reasons" in verdict) return stands(...verdict.reasons);
  return { violations: [], excused: verdict.excused, reasons: [] };
}
