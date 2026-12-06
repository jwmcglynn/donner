#pragma once
/// @file
/// Shared turbulence storage layouts and precompiled shader projections.
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

#include "donner/gpu/shader/CompiledShader.h"
#include "donner/gpu/shader/programs/TurbulenceBindings.h"
namespace donner::gpu::shader::programs {
/// Noise admission and device-to-filter coordinate parameters.
struct TurbulenceParams {
  float baseFreqX;       //!< Base x frequency in filter space.
  float baseFreqY;       //!< Base y frequency in filter space.
  int32_t numOctaves;    //!< Admitted octave count.
  int32_t seed;          //!< Rounded deterministic noise seed.
  uint32_t stitchTiles;  //!< Nonzero wraps noise at the tile edges.
  uint32_t typeFlag;     //!< One for turbulence, zero for fractal noise.
  int32_t stitchWidth;   //!< Initial octave-0 stitch lattice width (Filter Effects 1 section 9.21).
  int32_t
      stitchHeight;  //!< Initial octave-0 stitch lattice height (Filter Effects 1 section 9.21).
  float filterFromDeviceA;  //!< Device-x coefficient of filter x.
  float filterFromDeviceB;  //!< Device-y coefficient of filter x.
  float filterFromDeviceC;  //!< Device-x coefficient of filter y.
  float filterFromDeviceD;  //!< Device-y coefficient of filter y.
  float filterFromDeviceE;  //!< Translation offset of filter x.
  float filterFromDeviceF;  //!< Translation offset of filter y.
  int32_t deviceOriginX;    //!< Raster x of the output texture's pixel (0, 0): a tile's origin.
  int32_t deviceOriginY;    //!< Raster y of the output texture's pixel (0, 0): a tile's origin.
  int32_t stitchWrapX;      //!< Initial octave-0 stitch wrap X threshold.
  int32_t stitchWrapY;      //!< Initial octave-0 stitch wrap Y threshold.
};
/// Filter Effects 1 section 9.21 stitch frequency adjustment and initial lattice bounds.
struct TurbulenceStitchSetup {
  double freqX = 0.0;        //!< Stitch-adjusted base X frequency.
  double freqY = 0.0;        //!< Stitch-adjusted base Y frequency.
  int32_t stitchWidth = 0;   //!< Octave-0 stitch lattice width.
  int32_t stitchHeight = 0;  //!< Octave-0 stitch lattice height.
  int32_t stitchWrapX = 0;   //!< Octave-0 stitch wrap X threshold.
  int32_t stitchWrapY = 0;   //!< Octave-0 stitch wrap Y threshold.
};
namespace detail {
inline double AdjustTurbulenceStitchFrequency(double freq, double extent) {
  if (!(freq > 0.0) || !std::isfinite(extent) || !(extent > 0.0)) {
    return freq;
  }
  const double product = extent * freq;
  if (!std::isfinite(product)) {
    return freq;
  }
  const double loFreq = std::floor(product) / extent;
  const double hiFreq = std::ceil(product) / extent;
  if (!std::isfinite(hiFreq)) {
    return freq;
  }
  return (std::isfinite(loFreq) && loFreq > 0.0 && freq / loFreq < hiFreq / freq) ? loFreq : hiFreq;
}
inline int32_t BoundedTurbulenceStitchDimension(double value) {
  constexpr int32_t kMaxExtent = std::numeric_limits<int32_t>::max() - 0x1000;
  if (!std::isfinite(value) || value <= 0.0) {
    return 0;
  }
  const double rounded = std::floor(value + 0.5);
  return rounded >= static_cast<double>(kMaxExtent) ? kMaxExtent : static_cast<int32_t>(rounded);
}
inline int32_t BoundedTurbulenceStitchWrap(double originCoord, int32_t stitchDim) {
  constexpr int32_t kPerlinN = 0x1000;
  constexpr int32_t kOriginLimit = std::numeric_limits<int32_t>::max() / 4;
  int32_t origin = 0;
  if (std::isfinite(originCoord)) {
    const double floored = std::floor(originCoord);
    const double clamped = std::fmax(static_cast<double>(-kOriginLimit),
                                     std::fmin(static_cast<double>(kOriginLimit), floored));
    origin = static_cast<int32_t>(clamped);
  }
  const int64_t wrap = static_cast<int64_t>(origin) + kPerlinN + stitchDim;
  const int64_t minI32 = std::numeric_limits<int32_t>::min();
  const int64_t maxI32 = std::numeric_limits<int32_t>::max();
  return static_cast<int32_t>(wrap < minI32 ? minI32 : (wrap > maxI32 ? maxI32 : wrap));
}
}  // namespace detail
/// Computes Filter Effects 1 section 9.21 stitch parameters in double precision.
inline TurbulenceStitchSetup ComputeTurbulenceStitchSetup(double baseFreqX, double baseFreqY,
                                                          bool stitchTiles, double tileX,
                                                          double tileY, double tileWidth,
                                                          double tileHeight) {
  TurbulenceStitchSetup setup;
  setup.freqX = baseFreqX;
  setup.freqY = baseFreqY;
  if (!stitchTiles) {
    return setup;
  }
  setup.freqX = detail::AdjustTurbulenceStitchFrequency(setup.freqX, tileWidth);
  setup.freqY = detail::AdjustTurbulenceStitchFrequency(setup.freqY, tileHeight);
  setup.stitchWidth = detail::BoundedTurbulenceStitchDimension(tileWidth * setup.freqX);
  setup.stitchHeight = detail::BoundedTurbulenceStitchDimension(tileHeight * setup.freqY);
  setup.stitchWrapX = detail::BoundedTurbulenceStitchWrap(tileX * setup.freqX, setup.stitchWidth);
  setup.stitchWrapY = detail::BoundedTurbulenceStitchWrap(tileY * setup.freqY, setup.stitchHeight);
  return setup;
}
/// Deterministic permutation and per-channel gradient tables.
struct TurbulenceTables {
  std::array<int32_t, kTurbulenceTableSize> lattice{};      //!< Permutation entries.
  std::array<float, kTurbulenceGradientTableSize> gradX{};  //!< Per-channel x gradients.
  std::array<float, kTurbulenceGradientTableSize> gradY{};  //!< Per-channel y gradients.
};
static_assert(sizeof(TurbulenceParams) == 72);
static_assert(sizeof(TurbulenceTables) == 18504);
/// Returns authored WGSL and reflection for bounded SVG turbulence or fractal noise.
/// The host supplies deterministic tables and admitted noise parameters; output is premultiplied.
/// @return Stable view into a process-lifetime artifact.
const CompiledShaderView& TurbulenceShader();
/// Returns only the platform-native MSL or SPIR-V projection and reflection.
/// @return Stable view into a process-lifetime artifact.
const CompiledShaderView& TurbulenceNativeShader();
}  // namespace donner::gpu::shader::programs
