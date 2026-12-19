const kZoomMatchTolerance = 1e-4;

/**
 * Read one pinch endpoint with the sequencing used by the composited parity case.
 *
 * The injected reads keep the ordering testable without a browser. Pixels are read only after a
 * later completed presentation seals the requested zoom, and are accepted only when the capture
 * reports the same completion, capture identity and camera as the state that admitted it.
 *
 * @param {{
 *   priorCompletedSerial: number,
 *   expectedZoom: number,
 *   readState: () => Promise<{
 *     viewportZoom?: number,
 *     captureId?: number,
 *     completedSerial?: number,
 *     presentedZoom?: number,
 *   }>,
 *   readPixels: (state: {
 *     viewportZoom: number,
 *     captureId: number,
 *     completedSerial: number,
 *     presentedZoom: number,
 *   }) => Promise<{
 *     width: number,
 *     viewportZoom?: number,
 *     captureId?: number,
 *     completedSerial?: number,
 *     presentedZoom?: number,
 *   }>,
 * }} options
 * @returns {Promise<null | {
 *   width: number,
 *   captureId: number,
 *   completedSerial: number,
 *   presentedZoom: number,
 *   viewportZoom: number,
 * }>}
 */
export async function capturePinchEndpoint(options) {
  const state = await options.readState();
  if (
    typeof state.viewportZoom !== "number"
    || typeof state.captureId !== "number"
    || state.captureId <= 0
    || typeof state.completedSerial !== "number"
    || state.completedSerial <= options.priorCompletedSerial
    || typeof state.presentedZoom !== "number"
    || Math.abs(state.viewportZoom - options.expectedZoom) > kZoomMatchTolerance
    || Math.abs(state.presentedZoom - options.expectedZoom) > kZoomMatchTolerance
  ) {
    return null;
  }
  const pixels = await options.readPixels({
    viewportZoom: state.viewportZoom,
    captureId: state.captureId,
    completedSerial: state.completedSerial,
    presentedZoom: state.presentedZoom,
  });
  if (
    !(pixels.width > 0)
    || pixels.captureId !== state.captureId
    || pixels.completedSerial !== state.completedSerial
    || pixels.viewportZoom !== state.viewportZoom
    || pixels.presentedZoom !== state.presentedZoom
  ) {
    return null;
  }
  return {
    width: pixels.width,
    captureId: state.captureId,
    completedSerial: state.completedSerial,
    presentedZoom: state.presentedZoom,
    viewportZoom: state.viewportZoom,
  };
}
