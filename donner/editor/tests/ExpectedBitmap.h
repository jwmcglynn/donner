#pragma once
/// @file
/// Builds expected bitmaps for exact comparisons with \ref CompareBitmapToBitmap. This is
/// expectation construction only: it applies no tolerance and decides nothing; pair it with
/// `PixelmatchIdentityParams()`.

#include "donner/base/Vector2.h"
#include "donner/svg/renderer/RendererImage.h"

namespace donner::editor::tests {

/**
 * \p backdrop with the pixels of \p frame written in verbatim, each scaled to a \p scale block of
 * whole pixels, with the frame's top-left corner at \p offset. Frame pixels with zero alpha leave
 * the backdrop as it is, and pixels that fall outside the backdrop are dropped. No pixel is
 * blended, so the frame's other pixels should be opaque.
 *
 * Use it to state what a renderer draws for content placed at integer device offsets and integer
 * scales, such as a frame bound to a `<foreignObject>` at 1:1 or with nearest-neighbor sampling.
 *
 * @param backdrop What the renderer draws without the frame.
 * @param frame Pixels to place, RGBA with `frame.rowBytes` between rows.
 * @param offset Device position of the frame's top-left pixel.
 * @param scale Whole-pixel block each frame pixel covers; both components must be positive.
 */
svg::RendererBitmap ComposeExpectedFrame(svg::RendererBitmap backdrop,
                                         const svg::RendererBitmap& frame, Vector2i offset,
                                         Vector2i scale = Vector2i(1, 1));

}  // namespace donner::editor::tests
