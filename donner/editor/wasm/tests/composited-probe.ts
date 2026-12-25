import type { Page } from "@playwright/test";
import { installCompositedPixelClassifier } from "./composited-pixel-classifier.mjs";

export { installCompositedPixelClassifier } from "./composited-pixel-classifier.mjs";
export {
  attachCompositedReadbacks,
  presentedFrameOrdering,
  stopCompositedProbe,
} from "./composited-probe-evidence.mjs";

/**
 * Per-frame probe over the editor's COMPOSITED output.
 *
 * WHY THIS FILE EXISTS
 *
 * Every presentation regression that escaped the board this week was invisible
 * to the assertions we had, for the same structural reason: the suites
 * observed *end state*. They opened a document, ran a gesture, waited for the
 * worker to settle, and then checked geometry or a screenshot. A flicker is by
 * construction not an end state. A black frame that is gone 16 ms later, a
 * frame presented at the previous epoch's scale, a backing store cleared
 * mid-gesture: all of them settle correctly, so all of them pass.
 *
 * This probe samples the composited result on EVERY animation frame inside a
 * window the test controls, and records enough per sample to tell which of
 * those defects produced it:
 *
 *  - the pixels actually on screen (mean alpha, mean luma, colored pixel
 *    count, and the centroid of the chromatic ones) taken from `#canvas`,
 *  - the canvas backing store size, which is what a resize clears,
 *  - `window.__donnerWorkerStats.completedResults`, which orders the samples
 *    against the render worker's own progress,
 *  - the presented document width from `window.__donnerViewportStats`, which
 *    is how a gesture proves it was applied at all,
 *  - the editor's last completed presentation frame from
 *    `window.__donnerPresentationQueueStats`, which separates a readback that
 *    shows an older frame than the editor completed from an editor that
 *    completed the older frame.

 *
 * Pixels plus centroid plus backing size, per frame, is what makes the
 * invariants in `composited-invariants.spec.ts` decidable. Either alone is
 * ambiguous: geometry cannot see a cleared backing store, pixels cannot tell a
 * legitimately empty region from a dropped frame, and a settled check sees
 * neither.
 *
 * SINGLE CANVAS (single-canvas presenter architecture)
 *
 * There is one canvas and no CSS between document space and the screen, so the
 * per-sample observables that used to describe the seam are gone: the presented
 * epoch token (`data-direct-surface-frame`), the accepted-epoch token, which of
 * two DOM canvases was visible, and the clip-path insets that placed the
 * visible region. Motion and scale are now observable only INSIDE the canvas,
 * through `coloredCentroid*` and the content statistics, because the element
 * itself never moves.
 *
 * WHY drawImage AND NOT A SCREENSHOT
 *
 * `page.screenshot()` does not capture the transferred WebGPU canvas in
 * headless Chromium: every pixel of it reads back as the page background, so a
 * screenshot cannot distinguish "document missing" from "document present".
 * Drawing the canvas element into a small 2d canvas inside the page reads the
 * committed frame through the same path the compositor uses, and it is cheap
 * enough to run every rAF. The sample canvas is deliberately tiny; the
 * invariants here are about whether a frame is present and at what scale, not
 * about per-pixel fidelity, which the screenshot-based suites already cover.
 *
 * The probe reports `drawFailures` and per-sample `drawOk` so a run where the
 * read-back path itself is unavailable fails loudly instead of reporting a
 * comfortable stream of transparent frames.
 */

/**
 * The editor's last completed presentation frame when a sample was taken, from
 * `window.__donnerPresentationQueueStats` (republished by `EditorWindow.cc` on
 * every presentation completion observation; the frame fields are those of the
 * last frame that completed).
 *
 * The frame id comes from a monotonically increasing counter and the pointer
 * is the position that frame represents, so a pair of samples says whether the
 * editor's own completed frame went backwards. When it did not and the
 * readback did, the older image came from the read-back path, not the editor.
 */
export interface PresentedFrameRecord {
  frameId: number;
  captureId: number;
  pointerX: number;
  pointerY: number;
  inputRepresented: boolean;
  /** Presentation submission serial of the completed frame. */
  completedSerial: number;
  /** Last submission serial the device accepted. */
  submittedSerial: number;
  /** Last submission serial the device reported complete. */
  deviceCompletedSerial: number;
  /** `performance.now()` when the editor first published this completion. */
  completedAtMs: number;
}

/**
 * Where the editor drew the dragged layer in one completed frame, from
 * `window.__donnerDrawnDragPositions`.
 *
 * The editor appends one entry per completed frame, in order, and only when the page was opened
 * with `?testControl=drawn-positions`. The position is what the editor meant to draw; only the
 * pixels say what reached the canvas.
 */
export interface DrawnDragPosition {
  frameId: number;
  /** Whether the whole frame, document and UI, reached the surface. */
  presented: boolean;
  /** Layer origin in document units, or null outside a drag. */
  x: number | null;
  y: number | null;
  /** CSS px per document unit in this frame. */
  zoom: number;
  /** `performance.now()` when the completion was published. */
  completedAtMs: number;
  /** Counts the submitted frames, so a gap means that an entry is missing. */
  admissionSequence: number;
}

/** A second read-back of the canvas in the same task as `samples[sampleIndex]`. */
export interface SecondRead {
  sampleIndex: number;
  sample: CompositedSample;
}

/** One composited sample, taken inside a single animation frame. */
export interface CompositedSample {
  /** `performance.now()` at sample time. */
  t: number;
  /** True when `#canvas` was present and readable for this sample. */
  canvasPresent: boolean;
  /** Canvas element box origin in CSS px. */
  visibleX: number;
  visibleY: number;
  /** Canvas element box size in CSS px. */
  cssWidth: number;
  cssHeight: number;
  /** Canvas backing store size in device px. */
  backingWidth: number;
  backingHeight: number;
  /** `window.__donnerWorkerStats.completedResults`. */
  completedResults: number;
  /**
   * Presented width of the document on screen, CSS px, from
   * `window.__donnerViewportStats`.
   *
   * The PRECONDITION observable, not an invariant one. Some gestures have to
   * prove they were applied at all before their per-frame pixel invariant says
   * anything, and a symmetric gesture (a zoom storm that ends where it began)
   * cannot be caught by comparing pixels before and after it. Sampling the
   * editor's own presented geometry every frame catches it; the invariants
   * themselves stay on the pixels.
   */
  presentedDocumentWidth: number;
  /**
   * The editor's last completed presentation frame at sample time, or null
   * before the first one. Diagnostic only: no invariant reads it.
   */
  presentedFrame?: PresentedFrameRecord | null;
  /** Mean alpha over the sampled region, 0-255. */
  meanAlpha: number;
  /** Mean luma over the sampled region, 0-255, premultiplied by nothing. */
  meanLuma: number;
  /** Pixels that are opaque enough and chromatic enough to be content. */
  coloredPixels: number;
  /**
   * Centroid of those pixels, in read-back pixels, or -1 when there were none.
   *
   * With one canvas this is the observable for ALL document motion: the canvas
   * fills the window and never moves, so `visibleX`/`visibleY` are constant and
   * can say nothing about whether a pan, a zoom, or a dragged object moved,
   * stalled, or jumped backward. The centroid of the document's chromatic
   * pixels can, without knowing anything about how those pixels reached the
   * screen.
   */
  coloredCentroidX: number;
  coloredCentroidY: number;
  /**
   * Top-left corner of the chromatic content's bounding box, in read-back
   * pixels, or -1 when there was none.
   *
   * The EXTENT observable, and the one that separates a shape that MOVED from
   * a shape that is partly HIDDEN. A color-masked centroid shifts whenever the
   * matching population changes, and the editor draws its own chrome over the
   * document: the selection position chip lands on the dragged shape once the
   * gesture carries the selection past the artboard's top-left corner, so the
   * chip appearing or disappearing moves the centroid while the shape stays
   * exactly where it was. The bounding box does not move unless the shape
   * does.
   */
  coloredMinX: number;
  coloredMinY: number;
  /**
   * Width of the chromatic content's bounding box, in read-back pixels, or 0
   * when there was none.
   *
   * This is the SCALE observable. With one canvas the element box is the
   * window and never changes with zoom, so the only place a zoom is visible is
   * in how far apart the document's own pixels are. It saturates once the
   * content fills the sampled region, so it is only meaningful for gestures
   * that keep the document inside the pane.
   */
  coloredWidth: number;
  coloredHeight: number;
  /** Total pixels read back for this sample. */
  sampledPixels: number;
  /** False when the composited read-back did not produce pixels. */
  drawOk: boolean;
}

export interface CompositedProbeResult {
  samples: CompositedSample[];
  /** Samples whose composited read-back threw or produced no pixels. */
  drawFailures: number;
  /** Animation frames observed while the probe was running. */
  frames: number;
  /** Bytes retained for exact post-sampling frame diagnostics. */
  rawReadbackBytes: number;
  /** True when exact frame retention exhausted its memory budget. */
  rawReadbackOverflow: boolean;
  /** Second read-backs, when `secondReadThresholdPx` asked for them. */
  secondReads: SecondRead[];
  /** The editor's drawn drag positions, or null when the page did not record them. */
  drawnDragPositions: DrawnDragPosition[] | null;
}

export interface CompositedProbeOptions {
  /** Retain exact readback bytes for post-sampling diagnostics, capped at 64 MiB. */
  captureReadbacks?: boolean;
  /**
   * Read the canvas a second time in the same task whenever the centroid moved further than this
   * since the previous usable sample, read-back px. The sample itself stays the first read.
   */
  secondReadThresholdPx?: number;
  /** Read-back width in pixels. Small on purpose; see the file comment. */
  sampleWidth?: number;
  /** Read-back height in pixels. */
  sampleHeight?: number;
  /** Alpha at or above which a pixel counts toward `coloredPixels`. */
  minColorAlpha?: number;
  /** Channel spread at or above which a pixel counts as chromatic. */
  minColorSpread?: number;
  /** Optional fixture-specific content mask applied after the default alpha/chroma gates. */
  colorMask?: "yellow-content" | "basic-blue";
  /**
   * Restrict the read-back to this viewport-CSS rectangle, intersected with
   * the visible surface region. Defaults to the whole visible region.
   *
   * Needed whenever the observable is one object rather than the document.
   * `coloredCentroid*` over a whole artboard is dominated by everything that
   * is NOT moving: a letter travelling 160 CSS px across the Donner Splash
   * shifts the full-document centroid by well under a read-back pixel, so a
   * perfectly working drag measures as zero motion. Sampling a window around
   * the object makes its motion the dominant term, which is the only way this
   * observable says anything about a single dragged shape.
   */
  sampleRegionCss?: { x: number; y: number; width: number; height: number };
}

/** A rectangle in viewport CSS pixels. */
export interface ScreenRect {
  x: number;
  y: number;
  width: number;
  height: number;
}

/**
 * The editor's render-pane and presented-document geometry, in viewport CSS px.
 *
 * Published every frame by `PublishViewportStats` in `EditorShell.cc`. The
 * single canvas is the whole window, so its DOM box describes the editor and
 * nothing else: it cannot say where the pane is, where the document landed
 * inside it, or how big the document is presenting. Every observable in this
 * file that has to separate document pixels from editor chrome starts here.
 */
export interface ViewportStats {
  paneX: number;
  paneY: number;
  paneWidth: number;
  paneHeight: number;
  documentX: number;
  documentY: number;
  documentWidth: number;
  documentHeight: number;
  /** Screen pixels per document unit; 1.0 is 100%. */
  zoom: number;
}

/** Read the published viewport geometry, or null before the first frame. */
export async function readViewportStats(page: Page): Promise<ViewportStats | null> {
  return page.evaluate(() =>
    (window as unknown as { __donnerViewportStats?: ViewportStats }).__donnerViewportStats ?? null
  );
}

/**
 * The part of the presented document that is inside the pane.
 *
 * Sampling this rather than the pane keeps every piece of editor chrome out of
 * the read-back: the floating tool palette and the zoom badge live inside the
 * pane but outside the document, and the panels live outside the pane.
 */
export function visibleDocumentRegion(stats: ViewportStats): ScreenRect {
  const left = Math.max(stats.paneX, stats.documentX);
  const top = Math.max(stats.paneY, stats.documentY);
  const right = Math.min(stats.paneX + stats.paneWidth, stats.documentX + stats.documentWidth);
  const bottom = Math.min(stats.paneY + stats.paneHeight, stats.documentY + stats.documentHeight);
  return {
    x: left,
    y: top,
    width: Math.max(0, right - left),
    height: Math.max(0, bottom - top),
  };
}

declare global {
  interface Window {
    __donnerCompositedProbe?: {
      running: boolean;
      samples: CompositedSample[];
      drawFailures: number;
      frames: number;
      start: () => void;
      stop: () => void;
    };
  }
}

/**
 * Install the probe. Idempotent: re-installing replaces the configuration and
 * clears any previously collected samples.
 *
 * Installation does not start sampling; `startCompositedProbe` does. Keeping
 * them separate lets a test install before the gesture setup (document load,
 * pointer parking) and sample only the window it means to assert about,
 * instead of drowning the interesting frames in load-time ones.
 */
export async function installCompositedProbe(
  page: Page,
  options: CompositedProbeOptions = {},
): Promise<void> {
  const config = {
    sampleWidth: options.sampleWidth ?? 64,
    sampleHeight: options.sampleHeight ?? 48,
    minColorAlpha: options.minColorAlpha ?? 16,
    minColorSpread: options.minColorSpread ?? 12,
    colorMask: options.colorMask ?? null,
    sampleRegionCss: options.sampleRegionCss ?? null,
    captureReadbacks: options.captureReadbacks ?? false,
    secondReadThresholdPx: options.secondReadThresholdPx ?? null,
  };

  await page.evaluate(installCompositedPixelClassifier, config);

  await page.evaluate((config) => {
    const readback = document.createElement("canvas");
    readback.width = config.sampleWidth;
    readback.height = config.sampleHeight;
    const context = readback.getContext("2d", { willReadFrequently: true });
    if (context === null) {
      throw new Error("composited probe: no 2d context for read-back");
    }

    // The editor's other diagnostics are declared as `Window` members by the
    // specs that own them. Read them through a local view instead, so this file
    // stays independent of whichever spec happens to declare them today.
    const diagnostics = window as unknown as {
      __donnerWorkerStats?: { completedResults?: number };
      __donnerViewportStats?: { documentWidth?: number };
      __donnerPresentationQueueStats?: Partial<Record<keyof PresentedFrameRecord, unknown>>;
    };
    // A copy of the published fields: the editor replaces the object on every completion
    // observation, and the sample must keep the frame that was current when it was taken.
    const readPresentedFrame = (): PresentedFrameRecord | null => {
      const queue = diagnostics.__donnerPresentationQueueStats;
      if (queue === undefined || queue === null) return null;
      return {
        frameId: Number(queue.frameId),
        captureId: Number(queue.captureId),
        pointerX: Number(queue.pointerX),
        pointerY: Number(queue.pointerY),
        inputRepresented: queue.inputRepresented === true,
        completedSerial: Number(queue.completedSerial),
        submittedSerial: Number(queue.submittedSerial),
        deviceCompletedSerial: Number(queue.deviceCompletedSerial),
        completedAtMs: Number(queue.completedAtMs),
      };
    };
    const matchesContentPixel = (window as unknown as {
      __donnerMatchesCompositedContentPixel?: (
        red: number,
        green: number,
        blue: number,
        alpha: number,
      ) => boolean;
    }).__donnerMatchesCompositedContentPixel;
    if (matchesContentPixel === undefined) {
      throw new Error("composited probe: pixel classifier was not installed");
    }

    type CapturedSample = CompositedSample & {
      attempts: number;
      rawReadback?: Uint8ClampedArray;
    };
    const failedSample = (
      base: Pick<
        CapturedSample,
        | "t"
        | "canvasPresent"
        | "visibleX"
        | "visibleY"
        | "cssWidth"
        | "cssHeight"
        | "backingWidth"
        | "backingHeight"
        | "completedResults"
        | "presentedDocumentWidth"
        | "presentedFrame"
      >,
    ): CapturedSample => ({
      ...base,
      meanAlpha: 0,
      meanLuma: 0,
      coloredPixels: 0,
      coloredCentroidX: -1,
      coloredCentroidY: -1,
      coloredMinX: -1,
      coloredMinY: -1,
      coloredWidth: 0,
      coloredHeight: 0,
      sampledPixels: 0,
      drawOk: false,
      attempts: 1,
    });
    const resolveBounds = (
      elementBox: DOMRect,
    ): {
      x: number;
      y: number;
      width: number;
      height: number;
      insetLeft: number;
      insetTop: number;
    } => {
      const full = {
        x: elementBox.left,
        y: elementBox.top,
        width: elementBox.width,
        height: elementBox.height,
        insetLeft: 0,
        insetTop: 0,
      };
      if (config.sampleRegionCss === null) return full;
      const wanted = config.sampleRegionCss;
      const left = Math.max(full.x, wanted.x);
      const top = Math.max(full.y, wanted.y);
      const right = Math.min(full.x + full.width, wanted.x + wanted.width);
      const bottom = Math.min(full.y + full.height, wanted.y + wanted.height);
      return {
        x: left,
        y: top,
        width: Math.max(0, right - left),
        height: Math.max(0, bottom - top),
        insetLeft: full.insetLeft + (left - full.x),
        insetTop: full.insetTop + (top - full.y),
      };
    };
    const measurePixels = (pixels: Uint8ClampedArray): {
      meanAlpha: number;
      meanLuma: number;
      coloredPixels: number;
      coloredCentroidX: number;
      coloredCentroidY: number;
      coloredMinX: number;
      coloredMinY: number;
      coloredWidth: number;
      coloredHeight: number;
      sampledPixels: number;
    } => {
      const count = pixels.length / 4;
      let alphaSum = 0, lumaSum = 0, colored = 0, coloredX = 0, coloredY = 0;
      let minX = Number.POSITIVE_INFINITY, maxX = Number.NEGATIVE_INFINITY;
      let minY = Number.POSITIVE_INFINITY, maxY = Number.NEGATIVE_INFINITY;
      for (let index = 0; index < pixels.length; index += 4) {
        const r = pixels[index],
          g = pixels[index + 1],
          b = pixels[index + 2],
          a = pixels[index + 3];
        alphaSum += a;
        lumaSum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
        if (!matchesContentPixel(r, g, b, a)) continue;
        colored += 1;
        const pixel = index / 4;
        const x = pixel % readback.width;
        const y = Math.floor(pixel / readback.width);
        coloredX += x;
        coloredY += y;
        minX = Math.min(minX, x);
        maxX = Math.max(maxX, x);
        minY = Math.min(minY, y);
        maxY = Math.max(maxY, y);
      }
      return {
        meanAlpha: alphaSum / count,
        meanLuma: lumaSum / count,
        coloredPixels: colored,
        coloredCentroidX: colored === 0 ? -1 : coloredX / colored,
        coloredCentroidY: colored === 0 ? -1 : coloredY / colored,
        coloredMinX: colored === 0 ? -1 : minX,
        coloredMinY: colored === 0 ? -1 : minY,
        coloredWidth: colored === 0 ? 0 : maxX - minX + 1,
        coloredHeight: colored === 0 ? 0 : maxY - minY + 1,
        sampledPixels: count,
      };
    };
    const sampleOnce = (): CapturedSample => {
      const surface = document.querySelector<HTMLCanvasElement>("canvas#canvas");
      const completedResults = diagnostics.__donnerWorkerStats?.completedResults || 0;
      const presentedDocumentWidth = diagnostics.__donnerViewportStats?.documentWidth || 0;
      const presentedFrame = readPresentedFrame();
      if (surface === null) {
        return failedSample({
          t: performance.now(),
          canvasPresent: false,
          visibleX: 0,
          visibleY: 0,
          cssWidth: 0,
          cssHeight: 0,
          backingWidth: 0,
          backingHeight: 0,
          completedResults,
          presentedDocumentWidth,
          presentedFrame,
        });
      }

      const elementBox = surface.getBoundingClientRect();
      const bounds = resolveBounds(elementBox);
      const elementRect = surface.getBoundingClientRect();
      // Backing pixels per CSS pixel of the ELEMENT box. The visible region is
      // a sub-rectangle of that box, so its source rect scales the same way.
      const scaleX = elementRect.width > 0 ? surface.width / elementRect.width : 0;
      const scaleY = elementRect.height > 0 ? surface.height / elementRect.height : 0;
      const sourceX = bounds.insetLeft * scaleX;
      const sourceY = bounds.insetTop * scaleY;
      const sourceWidth = bounds.width * scaleX;
      const sourceHeight = bounds.height * scaleY;

      const base = {
        t: performance.now(),
        canvasPresent: true,
        visibleX: bounds.x,
        visibleY: bounds.y,
        cssWidth: bounds.width,
        cssHeight: bounds.height,
        backingWidth: surface.width,
        backingHeight: surface.height,
        completedResults,
        presentedDocumentWidth,
        presentedFrame,
      };

      if (!(sourceWidth >= 1) || !(sourceHeight >= 1)) {
        return failedSample(base);
      }

      context.clearRect(0, 0, readback.width, readback.height);
      try {
        context.drawImage(
          surface,
          sourceX,
          sourceY,
          sourceWidth,
          sourceHeight,
          0,
          0,
          readback.width,
          readback.height,
        );
      } catch {
        return failedSample(base);
      }

      const pixels = context.getImageData(0, 0, readback.width, readback.height).data;
      const sample: CapturedSample = {
        ...base,
        ...measurePixels(pixels),
        drawOk: true,
        attempts: 1,
      };
      if (config.captureReadbacks) sample.rawReadback = pixels;
      return sample;
    };

    const probe = {
      running: false,
      samples: [] as CompositedSample[],
      captureReadbacks: config.captureReadbacks,
      rawReadbacks: [] as Array<Uint8ClampedArray | null>,
      rawReadbackWidth: readback.width,
      rawReadbackHeight: readback.height,
      rawReadbackBytes: 0,
      rawReadbackOverflow: false,
      drawFailures: 0,
      frames: 0,
      readbackRetries: 0,
      readbackRescues: 0,
      seenContent: false,
      secondReads: [] as SecondRead[],
      lastUsable: null as CompositedSample | null,
      start(): void {
        probe.samples.length = 0;
        probe.rawReadbacks.length = 0;
        probe.rawReadbackBytes = 0;
        probe.rawReadbackOverflow = false;
        probe.drawFailures = 0;
        probe.frames = 0;
        probe.readbackRetries = 0;
        probe.readbackRescues = 0;
        probe.seenContent = false;
        probe.secondReads.length = 0;
        probe.lastUsable = null;
        probe.running = true;
        const tick = (): void => {
          if (!probe.running) {
            return;
          }
          probe.frames += 1;
          let sample = sampleOnce();
          let attempts = 1;
          // Same-task retry for Gecko's empty first read of a just-presented
          // WebGPU canvas. Only after the window has seen content: a blank
          // boot must stay observable, and a genuinely cleared canvas answers
          // empty on every attempt.
          if (probe.seenContent && sample.drawOk && sample.meanAlpha < 40) {
            probe.readbackRetries += 1;
            while (attempts < 4) {
              const again = sampleOnce();
              attempts += 1;
              if (again.drawOk && again.meanAlpha >= 40) {
                sample = again;
                probe.readbackRescues += 1;
                break;
              }
            }
          }
          sample.attempts = attempts;
          if (config.secondReadThresholdPx !== null && sample.drawOk && sample.coloredPixels > 0) {
            const last = probe.lastUsable;
            if (
              last !== null
              && Math.hypot(
                  sample.coloredCentroidX - last.coloredCentroidX,
                  sample.coloredCentroidY - last.coloredCentroidY,
                ) > config.secondReadThresholdPx
            ) {
              const second = sampleOnce();
              delete second.rawReadback;
              probe.secondReads.push({ sampleIndex: probe.samples.length, sample: second });
            }
            probe.lastUsable = sample;
          }
          if (!sample.drawOk) {
            probe.drawFailures += 1;
          }
          if (sample.drawOk && sample.coloredPixels > 0) {
            probe.seenContent = true;
          }
          if (config.captureReadbacks) {
            const pixels = sample.rawReadback;
            if (pixels === undefined) {
              probe.rawReadbacks.push(null);
            } else if (pixels.byteLength > 64 * 1024 * 1024 - probe.rawReadbackBytes) {
              probe.rawReadbacks.push(null);
              probe.rawReadbackOverflow = true;
            } else {
              probe.rawReadbacks.push(pixels.slice());
              probe.rawReadbackBytes += pixels.byteLength;
            }
            delete sample.rawReadback;
          }
          probe.samples.push(sample);
          requestAnimationFrame(tick);
        };
        requestAnimationFrame(tick);
      },
      stop(): void {
        probe.running = false;
      },
    };
    window.__donnerCompositedProbe = probe;
  }, config);
}

/** Begin sampling. Clears any samples from a previous window. */
export async function startCompositedProbe(page: Page): Promise<void> {
  await page.evaluate(() => {
    const probe = window.__donnerCompositedProbe;
    if (probe === undefined) {
      throw new Error("composited probe: install before start");
    }
    probe.start();
  });
}

/** Black-frame accounting over a sampled window. */
export interface BlackFrameStats {
  /** Samples whose visible region was effectively empty. */
  blackSamples: number;
  /** Samples considered (those with a usable read-back). */
  consideredSamples: number;
  /** `blackSamples / consideredSamples`, or 0 when nothing was considered. */
  fraction: number;
  /** Longest consecutive run of black samples. */
  longestRun: number;
  /** Index of the first sample in the longest run, or -1. */
  longestRunStart: number;
  /**
   * The black samples themselves, so a failure names the frames it is talking
   * about. A bare fraction is not diagnosable: whether the empty frames sit on
   * an epoch boundary, on a backing-store resize, or in the middle of a stable
   * epoch is the whole difference between a read-back race and a real clear.
   */
  blackSampleIndices: number[];
}

/**
 * A frame is "black" here when the visible region carries almost no coverage.
 *
 * Mean alpha is the discriminator rather than luma because the defect this
 * guards is a CLEARED backing store, which reads back fully transparent, not
 * dark. A dark-but-present document (the Splash artboard has large dark
 * regions) keeps a high mean alpha and is correctly not counted.
 */
export function blackFrameStats(
  samples: readonly CompositedSample[],
  meanAlphaThreshold = 40,
): BlackFrameStats {
  let blackSamples = 0;
  let considered = 0;
  let longestRun = 0;
  let longestRunStart = -1;
  let run = 0;
  let runStart = -1;
  const blackSampleIndices: number[] = [];
  samples.forEach((sample, index) => {
    if (!sample.drawOk) {
      run = 0;
      runStart = -1;
      return;
    }
    considered += 1;
    if (sample.meanAlpha < meanAlphaThreshold) {
      blackSamples += 1;
      blackSampleIndices.push(index);
      if (run === 0) {
        runStart = index;
      }
      run += 1;
      if (run > longestRun) {
        longestRun = run;
        longestRunStart = runStart;
      }
    } else {
      run = 0;
      runStart = -1;
    }
  });
  return {
    blackSamples,
    consideredSamples: considered,
    fraction: considered === 0 ? 0 : blackSamples / considered,
    longestRun,
    longestRunStart,
    blackSampleIndices,
  };
}

/** Distinct backing-store sizes observed, in order of first appearance. */
export function backingSizeTransitions(
  samples: readonly CompositedSample[],
): Array<{ sampleIndex: number; width: number; height: number }> {
  const transitions: Array<{ sampleIndex: number; width: number; height: number }> = [];
  for (let index = 0; index < samples.length; ++index) {
    const sample = samples[index];
    if (sample.backingWidth === 0 && sample.backingHeight === 0) {
      continue;
    }
    const last = transitions[transitions.length - 1];
    if (
      last === undefined || last.width !== sample.backingWidth
      || last.height !== sample.backingHeight
    ) {
      transitions.push({
        sampleIndex: index,
        width: sample.backingWidth,
        height: sample.backingHeight,
      });
    }
  }
  return transitions;
}

/** One frame in which the presented content moved against the gesture. */
export interface DragRegression {
  /** Index of the sample whose content position regressed. */
  sampleIndex: number;
  /** Actual preceding usable sample, which need not be adjacent. */
  predecessorIndex: number;
  /** Presented centroid movement between the two samples, read-back px. */
  presentedDx: number;
  presentedDy: number;
  /** Presented bounding-box movement over the same interval, read-back px. */
  extentDx: number;
  extentDy: number;
  /**
   * Masked pixel count in each sample.
   *
   * A shape that translated keeps its population; a shape something was drawn
   * over loses the pixels that were covered. Printing both is what lets a
   * reader tell the two apart from the failure message alone, without
   * downloading the retained images.
   */
  previousColoredPixels: number;
  coloredPixels: number;
  /** Pointer movement over the same interval, CSS px. */
  pointerDx: number;
  pointerDy: number;
}

/** Center of a sample's masked bounding box, in read-back px. */
export function contentExtentCenter(sample: CompositedSample): { x: number; y: number } {
  return {
    x: sample.coloredMinX + (sample.coloredWidth - 1) / 2,
    y: sample.coloredMinY + (sample.coloredHeight - 1) / 2,
  };
}

/**
 * Find frames in which the presented content moved AGAINST the drag.
 *
 * A pop-back cannot be tested as "the centroid decreased", because a real drag
 * reverses direction and the content is supposed to follow it. It also cannot
 * be tested as "the centroid did not move", because a stall is a throughput
 * problem, not a correctness one. What is never correct is the presented
 * position moving opposite to where the pointer went over the same interval:
 * that is an older drag position reaching the screen after a newer one.
 *
 * The pointer trace supplies the direction. For each consecutive sample pair,
 * the pointer displacement over `[previous.t, current.t]` gives the gesture's
 * instantaneous direction; a presented displacement whose projection onto that
 * direction is negative by more than `toleranceReadbackPx` is a regression.
 * Intervals in which the pointer barely moved are skipped, because a direction
 * derived from sub-pixel motion is noise.
 *
 * Note the units differ on purpose: the presented displacement is in read-back
 * pixels and the pointer displacement is in CSS pixels. Only the SIGN of the
 * projection is used, so the scale factor between them cannot change the
 * verdict; the tolerance is applied to the presented magnitude alone.
 *
 * MOVED, not merely CHANGED. A centroid is a property of the matching pixel
 * POPULATION, and the population changes for reasons that have nothing to do
 * with where the shape is: the editor draws its own chrome over the document,
 * and a chip that covers part of the shape takes those pixels out of the
 * population and drags the centroid toward whatever is left. A frame that
 * presents a position the drag already left shows the shape TRANSLATED back,
 * so its bounding box moves back with it; a frame that merely hides part of
 * the shape leaves the bounding box exactly where it was. The candidate is
 * therefore required to move the extent against the pointer as well, which is
 * the object-identity evidence a centroid alone cannot supply. The bound on
 * the extent is only its sign: quantising the box to whole read-back pixels
 * costs it precision the centroid does not have, so the magnitude test stays
 * on the centroid.
 *
 * What that quantising costs, swept over a rigid 25x34 shape at 625 sub-pixel
 * phases per direction and every direction in 3 degree steps: once a rigid
 * pop-back's centroid projection reaches 1.4 read-back px it opposes the
 * pointer in the quantised box at EVERY phase, so nothing above that is lost.
 * Between the 1.0 tolerance and 1.2 about 0.45% of phases do not, because
 * rounding each box edge can move the projection by up to half a pixel per
 * axis. All three of the frame pairs this rule was built from projected past
 * 1.5, so the carve-out costs nothing at the magnitude that produced them.
 *
 * It does not make a candidate proof on its own. Chrome that reaches a masked
 * EDGE, rather than sitting inside the shape, moves the box too; the masked
 * pixel counts reported alongside separate that case from a real move, and the
 * retained images settle it.
 *
 * Latency carve-out: presentation legitimately lags the pointer, and no
 * pointer-relative observer can distinguish lag from an out-of-order frame
 * near a direction change. A candidate regression is therefore excused when
 * the presented motion is consistent with the pointer stream at SOME latency
 * in [0, maxLatencyMs]: the sweep projects the presented delta onto the
 * pointer's displacement over the same-length interval shifted back by each
 * lag hypothesis, and any above-noise-floor positive projection explains the
 * motion as latency-l tracking. A genuine pop-back during sustained motion
 * opposes the pointer at EVERY lag in the window and is still reported.
 *
 * Two earlier formulations failed on CI evidence before this one: a fixed
 * single-lag "reversal horizon" (its net-displacement window straddles the
 * reversal apex, cancels below the noise floor, and the excuse aborts exactly
 * where it is needed - every observed false positive had pointer speed just
 * above the noise gate, the signature of an apex), and the same horizon
 * CI-scaled (same geometry, wider window, same cancellation). The sweep uses
 * short per-lag windows, so nothing cancels.
 */
export function dragRegressions(
  samples: readonly CompositedSample[],
  pointerTrace: ReadonlyArray<readonly [number, number, number]>,
  toleranceReadbackPx = 1.0,
  minPointerDeltaCssPx = 2.0,
  maxLatencyMs = 150,
): DragRegression[] {
  const pointerAt = (t: number): { x: number; y: number } | null => {
    let best: readonly [number, number, number] | null = null;
    for (const point of pointerTrace) {
      if (point[0] > t) {
        break;
      }
      best = point;
    }
    return best === null ? null : { x: best[1], y: best[2] };
  };

  const regressions: DragRegression[] = [];
  let previous: CompositedSample | undefined;
  let previousIndex = -1;
  for (const [index, sample] of samples.entries()) {
    if (sample.coloredCentroidX < 0 || !sample.drawOk) {
      continue;
    }
    if (previous !== undefined) {
      const before = pointerAt(previous.t);
      const after = pointerAt(sample.t);
      if (before !== null && after !== null) {
        const pointerDx = after.x - before.x;
        const pointerDy = after.y - before.y;
        const pointerLength = Math.hypot(pointerDx, pointerDy);
        if (pointerLength >= minPointerDeltaCssPx) {
          const presentedDx = sample.coloredCentroidX - previous.coloredCentroidX;
          const presentedDy = sample.coloredCentroidY - previous.coloredCentroidY;
          const projection = (presentedDx * pointerDx + presentedDy * pointerDy) / pointerLength;
          const previousExtent = contentExtentCenter(previous);
          const extent = contentExtentCenter(sample);
          const extentDx = extent.x - previousExtent.x;
          const extentDy = extent.y - previousExtent.y;
          const extentProjection = (extentDx * pointerDx + extentDy * pointerDy) / pointerLength;
          if (projection < -toleranceReadbackPx && extentProjection < 0) {
            const lagStepMs = 25;
            let excusedByLatency = false;
            for (let lag = lagStepMs; lag <= maxLatencyMs && !excusedByLatency; lag += lagStepMs) {
              const lagBefore = pointerAt(previous.t - lag);
              const lagAfter = pointerAt(sample.t - lag);
              if (lagBefore === null || lagAfter === null) {
                continue;
              }
              const lagDx = lagAfter.x - lagBefore.x;
              const lagDy = lagAfter.y - lagBefore.y;
              excusedByLatency = Math.hypot(lagDx, lagDy) >= minPointerDeltaCssPx
                && presentedDx * lagDx + presentedDy * lagDy > 0;
            }
            if (!excusedByLatency) {
              regressions.push({
                sampleIndex: index,
                predecessorIndex: previousIndex,
                presentedDx,
                presentedDy,
                extentDx,
                extentDy,
                previousColoredPixels: previous.coloredPixels,
                coloredPixels: sample.coloredPixels,
                pointerDx,
                pointerDy,
              });
            }
          }
        }
      }
    }
    previous = sample;
    previousIndex = index;
  }
  return regressions;
}

/**
 * Fraction of sampled frames in which the presented content's centroid moved.
 *
 * With one canvas this is the motion observable for every gesture, pan and
 * zoom included: the canvas element fills the window and never moves, so the
 * only place motion is visible is in the pixels.
 */
export function contentMotionFraction(
  samples: readonly CompositedSample[],
  minDeltaReadbackPx = 0.25,
): { movedSamples: number; comparedSamples: number; fraction: number } {
  let moved = 0;
  let compared = 0;
  let previous: CompositedSample | undefined;
  for (const sample of samples) {
    if (sample.coloredCentroidX < 0 || !sample.drawOk) {
      continue;
    }
    if (previous !== undefined) {
      compared += 1;
      if (
        Math.abs(sample.coloredCentroidX - previous.coloredCentroidX) > minDeltaReadbackPx
        || Math.abs(sample.coloredCentroidY - previous.coloredCentroidY) > minDeltaReadbackPx
      ) {
        moved += 1;
      }
    }
    previous = sample;
  }
  return {
    movedSamples: moved,
    comparedSamples: compared,
    fraction: compared === 0 ? 0 : moved / compared,
  };
}

/**
 * Read how far apart the document's own strongly chromatic pixels are, in
 * read-back pixels of the WHOLE canvas, without the probe running.
 *
 * This is the single-canvas SCALE observable: no element box tracks the zoom
 * any more, so a zoom is measured as how far apart the document's pixels sit on
 * screen.
 *
 * Two things about it are load-bearing, and getting either wrong makes the
 * measurement mean nothing:
 *
 *  - THE REGION IS THE DOCUMENT, not the canvas. The canvas is the whole
 *    editor. Its chromatic extent runs from the teal accent in the menu bar to
 *    the icons in the layers panel, neither of which a zoom touches, and both
 *    of which paint on their own schedule during load. A whole-canvas version
 *    of this measured the editor's LAYOUT: it reported a 1.62x "zoom" for a
 *    gesture the editor had ignored, because the before sample caught a
 *    half-painted sample carousel and the after sample caught the full editor.
 *    Pass `visibleDocumentRegion(await readViewportStats(page))`.
 *  - THE THRESHOLD EXCLUDES THE ARTBOARD BACKGROUND. The Splash artboard's own
 *    background is #10131e, channel spread 14, so the probe's default
 *    chromatic threshold counts it and the measurement degenerates into the
 *    artboard's extent - which is the region itself, making the ratio 1 by
 *    construction, and which clips against the pane the moment the document
 *    grows past it. The defaults here keep only strongly chromatic pixels,
 *    which on this artboard means the art.
 *
 * The read-back covers the whole canvas and only the SCAN is restricted to the
 * region, so the result stays in a unit the zoom does not move under it and a
 * before/after ratio is the scale the gesture applied. Scanning a region that
 * tracks the document would normalize that ratio to 1.
 */
export async function readDocumentArtWidth(
  page: Page,
  region: ScreenRect,
  options: {
    sampleWidth?: number;
    sampleHeight?: number;
    minColorAlpha?: number;
    minColorSpread?: number;
  } = {},
): Promise<number> {
  const config = {
    region,
    sampleWidth: options.sampleWidth ?? 320,
    sampleHeight: options.sampleHeight ?? 180,
    minColorAlpha: options.minColorAlpha ?? 64,
    minColorSpread: options.minColorSpread ?? 60,
  };
  return page.evaluate((config) => {
    const surface = document.querySelector<HTMLCanvasElement>("canvas#canvas");
    if (surface === null) {
      return 0;
    }
    const readback = document.createElement("canvas");
    readback.width = config.sampleWidth;
    readback.height = config.sampleHeight;
    const context = readback.getContext("2d", { willReadFrequently: true });
    if (context === null) {
      return 0;
    }
    context.clearRect(0, 0, readback.width, readback.height);
    try {
      context.drawImage(surface, 0, 0, readback.width, readback.height);
    } catch {
      return 0;
    }

    const box = surface.getBoundingClientRect();
    if (!(box.width > 0) || !(box.height > 0)) {
      return 0;
    }
    const scaleX = readback.width / box.width;
    const scaleY = readback.height / box.height;
    const minColumn = Math.max(0, Math.floor((config.region.x - box.left) * scaleX));
    const maxColumn = Math.min(
      readback.width - 1,
      Math.ceil((config.region.x + config.region.width - box.left) * scaleX),
    );
    const minRow = Math.max(0, Math.floor((config.region.y - box.top) * scaleY));
    const maxRow = Math.min(
      readback.height - 1,
      Math.ceil((config.region.y + config.region.height - box.top) * scaleY),
    );

    const pixels = context.getImageData(0, 0, readback.width, readback.height).data;
    let minX = Number.POSITIVE_INFINITY;
    let maxX = Number.NEGATIVE_INFINITY;
    for (let y = minRow; y <= maxRow; ++y) {
      for (let x = minColumn; x <= maxColumn; ++x) {
        const index = (y * readback.width + x) * 4;
        if (pixels[index + 3] < config.minColorAlpha) {
          continue;
        }
        const r = pixels[index];
        const g = pixels[index + 1];
        const b = pixels[index + 2];
        if (Math.max(r, g, b) - Math.min(r, g, b) < config.minColorSpread) {
          continue;
        }
        minX = Math.min(minX, x);
        maxX = Math.max(maxX, x);
      }
    }
    return maxX < minX ? 0 : maxX - minX + 1;
  }, config);
}
