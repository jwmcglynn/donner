#pragma once
/// @file
/// Image-blit uniform layout and precompiled shader projections.
#include <cstdint>

#include "donner/gpu/shader/CompiledShader.h"
namespace donner::gpu::shader::programs {
/// Host layout for quad geometry, sampling, masking and compositing.
struct alignas(16) ImageBlitParams {
  float mvp[16];             //!< Column-major clip-from-target transform.
  float destRect[4];         //!< Target-pixel rectangle.
  float srcRect[4];          //!< Normalized source UV rectangle.
  float targetSize[2];       //!< Target dimensions in pixels.
  float opacity;             //!< Overall opacity multiplier.
  uint32_t sourceIsPremult;  //!< Nonzero for premultiplied source texels.
  uint32_t
      maskMode;  //!< Zero disables masks, one sRGB luminance, two alpha, three linear luminance.
  uint32_t applyMaskBounds;             //!< Nonzero enables the target-pixel bounds check.
  uint32_t paddingBeforeMaskBounds[2];  //!< Aligns the following vector to 16 bytes.
  float maskBounds[4];                  //!< Half-open target-pixel mask rectangle.
  uint32_t blendMode;                   //!< Zero source-over, one through sixteen CSS blend modes.
  uint32_t hasClipMask;                 //!< Nonzero enables the path-clip texture.
  uint32_t samplingMode;  //!< Zero linear, one nearest, two pixelated, three cubic, four anchored.
  uint32_t hasFractionalClip;  //!< Nonzero scales by the pixel area inside `clipRect`.
  float pixelatedScale[2];     //!< Device pixels per source texel.
  int32_t texelWholeX;         //!< Anchored sampling: whole texel x of the anchor pixel.
  int32_t texelWholeY;         //!< Anchored sampling: whole texel y of the anchor pixel.
  /// Linear, nearest, and cubic sampling: x, y and constant terms of the texel x. Anchored
  /// sampling: x and y terms and the anchor's fractional texel x.
  float texelFromTargetX[4];
  /// The same terms for the texel y.
  float texelFromTargetY[4];
  int32_t anchorX;              //!< Anchored sampling: the anchor pixel's x.
  int32_t anchorY;              //!< Anchored sampling: the anchor pixel's y.
  uint32_t hasClipPolygon;      //!< Nonzero enables the four convex clip half-planes.
  uint32_t dilateQuad;          //!< Nonzero expands the rasterized quad by half a pixel.
  float clipRect[4];            //!< Exact edges of a clip between pixels, in target pixels.
  float clipPolygonPlanes[16];  //!< Four inward-facing clip half-planes in target pixels.
};
static_assert(sizeof(ImageBlitParams) == 304);
/// Returns authored WGSL and reflected image-blit interfaces.
/// @return Stable view into a process-lifetime artifact.
const CompiledShaderView& ImageBlitShader();
/// Returns only the platform-native MSL or SPIR-V projection and reflection.
/// @return Stable view into a process-lifetime artifact.
const CompiledShaderView& ImageBlitNativeShader();
}  // namespace donner::gpu::shader::programs
