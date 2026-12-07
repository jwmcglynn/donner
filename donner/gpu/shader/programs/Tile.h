#pragma once
/// @file
/// feTile parameters and precompiled shader projections.
#include <cstdint>

#include "donner/gpu/shader/CompiledShader.h"
namespace donner::gpu::shader::programs {
/// Uniform parameters for feTile: either an axis-aligned pixel rectangle (`transformed == 0`)
/// or a filter-space subregion tiled via the inverse filter-to-device transform (`transformed !=
/// 0`).
struct TileParams {
  int32_t srcX = 0;          //!< Axis-aligned source rectangle left edge in pixels.
  int32_t srcY = 0;          //!< Axis-aligned source rectangle top edge in pixels.
  int32_t srcW = 0;          //!< Axis-aligned source rectangle width in pixels.
  int32_t srcH = 0;          //!< Axis-aligned source rectangle height in pixels.
  float invA = 1.0f;         //!< filterFromDevice[0] (device x -> filter x).
  float invB = 0.0f;         //!< filterFromDevice[1] (device x -> filter y).
  float invC = 0.0f;         //!< filterFromDevice[2] (device y -> filter x).
  float invD = 1.0f;         //!< filterFromDevice[3] (device y -> filter y).
  float invE = 0.0f;         //!< filterFromDevice[4] (translation x).
  float invF = 0.0f;         //!< filterFromDevice[5] (translation y).
  float stepXX = 0.0f;       //!< Device-space x delta for one filter-space tile width.
  float stepXY = 0.0f;       //!< Device-space y delta for one filter-space tile width.
  float stepYX = 0.0f;       //!< Device-space x delta for one filter-space tile height.
  float stepYY = 0.0f;       //!< Device-space y delta for one filter-space tile height.
  float userX0 = 0.0f;       //!< Filter-space tile subregion left edge.
  float userY0 = 0.0f;       //!< Filter-space tile subregion top edge.
  float userW = 0.0f;        //!< Filter-space tile subregion width.
  float userH = 0.0f;        //!< Filter-space tile subregion height.
  uint32_t transformed = 0;  //!< Nonzero when tiling a rotated or skewed filter-space subregion.
  uint32_t pad0 = 0;         //!< Explicit padding to 16-byte uniform alignment.
};
static_assert(sizeof(TileParams) == 80);
/// Returns the WGSL tile artifact: wraparound sampling of a signed source rectangle.
/// @return Stable view into process-lifetime data.
const CompiledShaderView& TileShader();
/// Returns only the platform-native Tile projection.
/// @return Stable view into process-lifetime data.
const CompiledShaderView& TileNativeShader();
}  // namespace donner::gpu::shader::programs
