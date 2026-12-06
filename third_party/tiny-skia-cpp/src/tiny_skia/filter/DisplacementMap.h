#pragma once

#include <cstdint>

#include "tiny_skia/Pixmap.h"
#include "tiny_skia/filter/FloatPixmap.h"

namespace tiny_skia::filter {

/// Channel selector for feDisplacementMap.
enum class DisplacementChannel : std::uint8_t { R, G, B, A };

/**
 * Apply displacement mapping: displaces pixels from \p src using channel values from \p map.
 *
 * For each pixel (x, y):
 *   dst[x, y] = src[x + scale * (map[x,y].xCh/255.0 - 0.5),
 *                    y + scale * (map[x,y].yCh/255.0 - 0.5)]
 *
 * Source sampling uses bilinear interpolation on premultiplied RGBA.
 * Out-of-bounds samples produce transparent black.
 *
 * @param src Source pixmap (the image to displace).
 * @param map Displacement map pixmap (same size as src).
 * @param dst Destination pixmap (same size as src).
 * @param scale Displacement scale factor.
 * @param xCh Channel from map to use for X displacement.
 * @param yCh Channel from map to use for Y displacement.
 */
/// 2x2 linear mapping from normalized channel deltas `(xCh - 0.5, yCh - 0.5)` to pixel offsets.
struct DisplacementScaleMatrix {
  double xx = 0.0;  ///< Output x pixel offset per unit x-channel delta.
  double xy = 0.0;  ///< Output x pixel offset per unit y-channel delta.
  double yx = 0.0;  ///< Output y pixel offset per unit x-channel delta.
  double yy = 0.0;  ///< Output y pixel offset per unit y-channel delta.
};

void displacementMap(const Pixmap& src, const Pixmap& map, Pixmap& dst, double scale,
                     DisplacementChannel xCh, DisplacementChannel yCh);

/// Matrix-scaled version of displacementMap for anisotropic scale, rotation, or skew.
void displacementMap(const Pixmap& src, const Pixmap& map, Pixmap& dst,
                     const DisplacementScaleMatrix& scale, DisplacementChannel xCh,
                     DisplacementChannel yCh);

/// Float-precision version of displacementMap.
void displacementMap(const FloatPixmap& src, const FloatPixmap& map, FloatPixmap& dst, double scale,
                     DisplacementChannel xCh, DisplacementChannel yCh);

/// Matrix-scaled float-precision version of displacementMap.
void displacementMap(const FloatPixmap& src, const FloatPixmap& map, FloatPixmap& dst,
                     const DisplacementScaleMatrix& scale, DisplacementChannel xCh,
                     DisplacementChannel yCh);

}  // namespace tiny_skia::filter
