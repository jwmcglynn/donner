#pragma once
/// @file
#include <array>
#include <cstdint>

#include "donner/gpu/shader/CompiledShader.h"
namespace donner::gpu::shader::programs {
/// \ref GaussianBlurParams::kernelType for a sampled Gaussian, the shader's default path.
inline constexpr uint32_t kGaussianBlurKernelGaussian = 0;
/// \ref GaussianBlurParams::kernelType for one box pass; mirrored as `kKernelBox`.
inline constexpr uint32_t kGaussianBlurKernelBox = 1;
/// \ref GaussianBlurParams::kernelType for all three box passes of the window in
/// \ref GaussianBlurParams::boxLeft at once, with transparent edges; mirrored as
/// `kKernelBoxCascade`.
inline constexpr uint32_t kGaussianBlurKernelBoxCascade = 2;
/// Largest box width admitted by the shared filter pixel-radius limit.
inline constexpr uint32_t kGaussianBlurMaximumBoxWindow = 481;
/// Smallest box window routed to the line shader; smaller kernels keep full pixel parallelism.
inline constexpr uint32_t kGaussianBlurRunningSumMinimumWindow = 15;
/// \ref GaussianBlurParams::edgeMode reading transparent black outside the input; mirrored as
/// `kEdgeTransparent`.
inline constexpr uint32_t kGaussianBlurEdgeTransparent = 0;
/// \ref GaussianBlurParams::edgeMode clamping to the nearest edge pixel; mirrored as
/// `kEdgeDuplicate`.
inline constexpr uint32_t kGaussianBlurEdgeDuplicate = 1;
/// \ref GaussianBlurParams::edgeMode wrapping around the input, the shader's default path.
inline constexpr uint32_t kGaussianBlurEdgeWrap = 2;

/**
 * Host layout for the `params` uniform resource of the Gaussian blur program.
 */
struct alignas(8) GaussianBlurParams {
  float stdDeviation = 0.0f;         //!< Gaussian standard deviation in pixels.
  uint32_t axis = 0;                 //!< Zero for horizontal and one for vertical sampling.
  uint32_t edgeMode = 0;             //!< Transparent, duplicate, or wrap edge behavior.
  uint32_t kernelType = 0;           //!< Gaussian, box, or three-box cascade kernel selection.
  int32_t boxLeft = 0;               //!< Inclusive box-kernel extent below zero, or cascade window.
  int32_t boxRight = 0;              //!< Inclusive box-kernel extent above zero.
  std::array<int32_t, 2> clipMin{};  //!< Inclusive output clip origin.
  std::array<int32_t, 2> clipMax{};  //!< Exclusive output clip limit.
  uint32_t clipActive = 0;           //!< Enables output clipping when one.
  uint32_t pad = 0;                  //!< Explicit trailing uniform word.
};

/**
 * Returns the WGSL projection and reflected interface used by the Geode backend.
 * The filter admission path bounds finite sigma to [0,256], box extents to [0,240], cascade
 * windows to [2,481], and supplies equally sized nonempty source and destination textures. The
 * sampled Gaussian shader caps support at 127 pixels and applies its optional output clip before
 * the [0,1] output clamp. The separate line shader streams box passes while retaining transparent
 * intermediate halos outside the texture.
 *
 * @return Stable view into a process-lifetime compiled artifact.
 */
const CompiledShaderView& GaussianBlurShader();

/**
 * Returns the native projection and reflected interface used by Metal or Vulkan.
 *
 * @return Stable view into a process-lifetime compiled artifact.
 */
const CompiledShaderView& GaussianBlurNativeShader();

/// Returns the one-thread-per-line running-sum WGSL projection used by Geode.
/// @return Stable view into a process-lifetime compiled artifact.
const CompiledShaderView& GaussianBlurLineShader();

/// Returns the native projection of the one-thread-per-line running-sum blur.
/// @return Stable view into a process-lifetime compiled artifact.
const CompiledShaderView& GaussianBlurLineNativeShader();
}  // namespace donner::gpu::shader::programs
