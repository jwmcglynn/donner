#pragma once

#include "tiny_skia/Pixmap.h"
#include "tiny_skia/filter/FloatPixmap.h"

namespace tiny_skia::filter {

/// Noise type for feTurbulence.
enum class TurbulenceType {
  FractalNoise,  ///< Fractal Brownian motion (signed noise summed).
  Turbulence,    ///< Turbulence (absolute value of noise summed).
};

/// Parameters for the SVG feTurbulence filter primitive.
struct TurbulenceParams {
  TurbulenceType type = TurbulenceType::Turbulence;
  double baseFrequencyX = 0.0;
  double baseFrequencyY = 0.0;
  int numOctaves = 1;
  double seed = 0.0;
  bool stitchTiles = false;
  double tileX = 0.0;       ///< Tile origin x for stitching (in filter user space).
  double tileY = 0.0;       ///< Tile origin y for stitching (in filter user space).
  double tileWidth = 0.0;   ///< Tile width for stitching (in filter user space).
  double tileHeight = 0.0;  ///< Tile height for stitching (in filter user space).

  // Inverse affine transform from pixel (device) space to filter (user) space.
  // User-space coordinate = filterFromDevice * pixel_coordinate:
  //   ux = a * px + b * py + e
  //   uy = c * px + d * py + f
  double filterFromDeviceA = 1.0;  ///< [0,0] element
  double filterFromDeviceB = 0.0;  ///< [0,1] element
  double filterFromDeviceC = 0.0;  ///< [1,0] element
  double filterFromDeviceD = 1.0;  ///< [1,1] element
  double filterFromDeviceE = 0.0;  ///< x translation
  double filterFromDeviceF = 0.0;  ///< y translation
};

/**
 * Generate Perlin turbulence noise into \p dst.
 *
 * Implements the SVG feTurbulence algorithm as defined in the Filter Effects spec.
 * The noise is generated in the coordinate space of the destination pixmap.
 *
 * @param dst Destination pixmap to fill with noise.
 * @param params Turbulence parameters.
 */
void turbulence(Pixmap& dst, const TurbulenceParams& params);

/// Float-precision version of turbulence.
void turbulence(FloatPixmap& dst, const TurbulenceParams& params);

}  // namespace tiny_skia::filter
