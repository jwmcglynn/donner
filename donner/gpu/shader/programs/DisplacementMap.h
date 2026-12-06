#pragma once
/// @file
/// feDisplacementMap parameters and precompiled shader projections.
#include <cstdint>

#include "donner/gpu/shader/CompiledShader.h"
namespace donner::gpu::shader::programs {
/// Uniform 2x2 displacement matrix and channel selectors.
struct DisplacementMapParams {
  float scaleXX;          //!< Device x displacement per unit x-channel delta.
  float scaleXY;          //!< Device x displacement per unit y-channel delta.
  uint32_t xChannel;      //!< Map channel driving x: zero red, one green, two blue, three alpha.
  uint32_t yChannel;      //!< Map channel driving y, with the same encoding.
  int32_t deviceOriginX;  //!< Raster x of the output texture's pixel (0, 0): a tile's origin.
  int32_t deviceOriginY;  //!< Raster y of the output texture's pixel (0, 0): a tile's origin.
  float scaleYX;          //!< Device y displacement per unit x-channel delta.
  float scaleYY;          //!< Device y displacement per unit y-channel delta.
};
static_assert(sizeof(DisplacementMapParams) == 32);
/// Returns the WGSL displacement artifact: bilinear source lookups displaced by two map channels.
/// @return Stable view into process-lifetime data.
const CompiledShaderView& DisplacementMapShader();
/// Returns only the platform-native DisplacementMap projection.
/// @return Stable view into process-lifetime data.
const CompiledShaderView& DisplacementMapNativeShader();
}  // namespace donner::gpu::shader::programs
