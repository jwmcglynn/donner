// SVG feTurbulence implementation matching resvg's interpretation of the
// Filter Effects Level 1 specification.
// Reference: https://www.w3.org/TR/filter-effects/#feTurbulenceElement

#include "tiny_skia/filter/Turbulence.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

#include "tiny_skia/filter/TurbulenceKernel.h"

namespace tiny_skia::filter {

namespace {

constexpr int kBLen = 0x100;           // 256: base permutation table length.
constexpr int kBLenPlus2 = kBLen + 2;  // 258: gradient table needs extra entries for wrapping.
constexpr int kPerlinN = 0x1000;       // 4096: offset added to coordinates to keep them positive.

// Park-Miller LCG constants (Schrage's method to avoid overflow).
constexpr long kRandM = 2147483647;  // 2^31 - 1  // NOLINT
constexpr long kRandA = 16807;       // NOLINT
constexpr long kRandQ = 127773;      // kRandM / kRandA  // NOLINT
constexpr long kRandR = 2836;        // kRandM % kRandA  // NOLINT
constexpr double kMaximumBaseFrequency = 1024.0;
constexpr double kMaximumTransformCoefficient = 1.0e6;

template <typename T>
struct SplitNoiseCoordinate {
  int base = 0;
  T fraction = 0;
};

template <typename T>
SplitNoiseCoordinate<T> splitNoiseCoordinate(T value) {
  if (!std::isfinite(value)) {
    value = 0;
  }
  const T floored = std::floor(value);
  int base = 0;
  if (floored >= static_cast<T>(std::numeric_limits<int>::min()) &&
      floored <= static_cast<T>(std::numeric_limits<int>::max() - 1)) {
    base = static_cast<int>(floored);
  } else {
    // Only the low eight bits select the permutation-table entry. Reduce huge coordinates before
    // converting instead of invoking undefined behavior in a floating-point-to-integer cast.
    base = static_cast<int>(std::fmod(floored, static_cast<T>(kBLen)));
  }
  return SplitNoiseCoordinate<T>{base, value - floored};
}

template <typename T>
T boundedFinite(T value, T magnitude) {
  if (std::isnan(value)) {
    return 0;
  }
  return std::clamp(value, -magnitude, magnitude);
}

struct StitchInfo {
  int64_t width = 0;
  int64_t height = 0;
  int64_t wrapX = 0;
  int64_t wrapY = 0;

  void advanceOctave() {
    constexpr int64_t kLimit = static_cast<int64_t>(std::numeric_limits<int>::max() / 2);
    if (width <= kLimit) {
      width *= 2;
    }
    if (height <= kLimit) {
      height *= 2;
    }
    if (wrapX >= -kLimit && wrapX <= kLimit) {
      wrapX = 2 * wrapX - kPerlinN;
    }
    if (wrapY >= -kLimit && wrapY <= kLimit) {
      wrapY = 2 * wrapY - kPerlinN;
    }
  }
};

int64_t boundedStitchDimension(double value) {
  constexpr int64_t kMaximumExtent =
      static_cast<int64_t>(std::numeric_limits<int>::max() - kPerlinN);
  if (!std::isfinite(value) || value <= 0.0) {
    return 0;
  }
  const double rounded = std::floor(value + 0.5);
  if (rounded >= static_cast<double>(kMaximumExtent)) {
    return kMaximumExtent;
  }
  return static_cast<int64_t>(rounded);
}

int64_t boundedStitchOrigin(double value) {
  constexpr int64_t kLimit = static_cast<int64_t>(std::numeric_limits<int>::max() / 4);
  if (!std::isfinite(value)) {
    return 0;
  }
  const double floored = std::floor(value);
  if (floored <= static_cast<double>(-kLimit)) {
    return -kLimit;
  }
  if (floored >= static_cast<double>(kLimit)) {
    return kLimit;
  }
  return static_cast<int64_t>(floored);
}

struct StitchSetup {
  double freqX = 0.0;
  double freqY = 0.0;
  bool active = false;
  StitchInfo initial;
};

double adjustStitchFrequency(double freq, double extent) {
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

int64_t boundedStitchWrap(double originCoord, int64_t stitchDim) {
  const int64_t wrap = boundedStitchOrigin(originCoord) + kPerlinN + stitchDim;
  const int64_t minI32 = std::numeric_limits<int32_t>::min();
  const int64_t maxI32 = std::numeric_limits<int32_t>::max();
  return std::clamp(wrap, minI32, maxI32);
}

StitchSetup computeStitchSetup(const TurbulenceParams& params) {
  StitchSetup setup;
  setup.freqX = boundedFinite(params.baseFrequencyX, kMaximumBaseFrequency);
  setup.freqY = boundedFinite(params.baseFrequencyY, kMaximumBaseFrequency);
  if (!params.stitchTiles) {
    return setup;
  }
  // Filter Effects Level 1 section 9.21: adjust base frequencies so an integer number of lattice
  // cells span the tile rectangle.
  setup.freqX = adjustStitchFrequency(setup.freqX, params.tileWidth);
  setup.freqY = adjustStitchFrequency(setup.freqY, params.tileHeight);
  setup.active = true;
  setup.initial.width = boundedStitchDimension(params.tileWidth * setup.freqX);
  setup.initial.wrapX = boundedStitchWrap(params.tileX * setup.freqX, setup.initial.width);
  setup.initial.height = boundedStitchDimension(params.tileHeight * setup.freqY);
  setup.initial.wrapY = boundedStitchWrap(params.tileY * setup.freqY, setup.initial.height);
  return setup;
}

class TurbulenceGenerator {
 public:
  explicit TurbulenceGenerator(double seedVal) { init(seedVal); }

  // Compute noise at (x, y) for a given color channel (0=R, 1=G, 2=B, 3=A).
  double noise2(int channel, double x, double y, const StitchInfo* stitch) const {
    const auto splitX = splitNoiseCoordinate(x + static_cast<double>(kPerlinN));
    int64_t bx0 = splitX.base;
    int64_t bx1 = bx0 + 1;
    double rx0 = splitX.fraction;
    double rx1 = rx0 - 1.0;

    const auto splitY = splitNoiseCoordinate(y + static_cast<double>(kPerlinN));
    int64_t by0 = splitY.base;
    int64_t by1 = by0 + 1;
    double ry0 = splitY.fraction;
    double ry1 = ry0 - 1.0;

    // Apply stitching before masking.
    if (stitch) {
      if (bx0 >= stitch->wrapX) {
        bx0 -= stitch->width;
      }
      if (bx1 >= stitch->wrapX) {
        bx1 -= stitch->width;
      }
      if (by0 >= stitch->wrapY) {
        by0 -= stitch->height;
      }
      if (by1 >= stitch->wrapY) {
        by1 -= stitch->height;
      }
    }

    // Mask to table range AFTER stitching.
    const int bx0Idx = static_cast<int>(bx0 & 0xFF);
    const int bx1Idx = static_cast<int>(bx1 & 0xFF);
    const int by0Idx = static_cast<int>(by0 & 0xFF);
    const int by1Idx = static_cast<int>(by1 & 0xFF);

    // Two-level permutation lookup (shared table, per-channel gradients).
    const int i = latticeSelector_[bx0Idx];
    const int j = latticeSelector_[bx1Idx];

    const int b00 = latticeSelector_[i + by0Idx];
    const int b10 = latticeSelector_[j + by0Idx];
    const int b01 = latticeSelector_[i + by1Idx];
    const int b11 = latticeSelector_[j + by1Idx];

    const double sx = sCurve(rx0);
    const double sy = sCurve(ry0);

    double u = dot(gradient_[channel][b00], rx0, ry0);
    double v = dot(gradient_[channel][b10], rx1, ry0);
    const double a = lerp(sx, u, v);

    u = dot(gradient_[channel][b01], rx0, ry1);
    v = dot(gradient_[channel][b11], rx1, ry1);
    const double b = lerp(sx, u, v);

    return lerp(sy, a, b);
  }

  // Compute noise at (x, y) for all 4 channels simultaneously.
  // Shares lattice lookups and s-curve computation across channels.
  void noise2_4ch(double x, double y, const StitchInfo* stitch, double out[4]) const {
    const auto splitX = splitNoiseCoordinate(x + static_cast<double>(kPerlinN));
    int64_t bx0 = splitX.base;
    int64_t bx1 = bx0 + 1;
    double rx0 = splitX.fraction;
    double rx1 = rx0 - 1.0;

    const auto splitY = splitNoiseCoordinate(y + static_cast<double>(kPerlinN));
    int64_t by0 = splitY.base;
    int64_t by1 = by0 + 1;
    double ry0 = splitY.fraction;
    double ry1 = ry0 - 1.0;

    // Apply stitching before masking.
    if (stitch) {
      if (bx0 >= stitch->wrapX) bx0 -= stitch->width;
      if (bx1 >= stitch->wrapX) bx1 -= stitch->width;
      if (by0 >= stitch->wrapY) by0 -= stitch->height;
      if (by1 >= stitch->wrapY) by1 -= stitch->height;
    }

    // Mask to table range AFTER stitching.
    const int bx0Idx = static_cast<int>(bx0 & 0xFF);
    const int bx1Idx = static_cast<int>(bx1 & 0xFF);
    const int by0Idx = static_cast<int>(by0 & 0xFF);
    const int by1Idx = static_cast<int>(by1 & 0xFF);

    // Two-level permutation lookup (shared across all channels).
    const int i = latticeSelector_[bx0Idx];
    const int j = latticeSelector_[bx1Idx];
    const int b00 = latticeSelector_[i + by0Idx];
    const int b10 = latticeSelector_[j + by0Idx];
    const int b01 = latticeSelector_[i + by1Idx];
    const int b11 = latticeSelector_[j + by1Idx];

    // Shared s-curve values.
    const double sx = sCurve(rx0);
    const double sy = sCurve(ry0);

    // Compute all 4 channels using shared lattice indices.
    for (int ch = 0; ch < 4; ++ch) {
      double u = dot(gradient_[ch][b00], rx0, ry0);
      double v = dot(gradient_[ch][b10], rx1, ry0);
      const double a = lerp(sx, u, v);

      u = dot(gradient_[ch][b01], rx0, ry1);
      v = dot(gradient_[ch][b11], rx1, ry1);
      const double b = lerp(sx, u, v);

      out[ch] = lerp(sy, a, b);
    }
  }

  // Float-precision 4-channel noise, vectorized by `turbulenceBlend4`.
  // Uses SOA gradient tables for cache-friendly 4-channel SIMD loads.
  void noise2_4ch_f(float x, float y, const StitchInfo* stitch, float out[4]) const {
    const auto splitX = splitNoiseCoordinate(x + static_cast<float>(kPerlinN));
    int64_t bx0 = splitX.base;
    int64_t bx1 = bx0 + 1;
    float rx0 = splitX.fraction;
    float rx1 = rx0 - 1.0f;

    const auto splitY = splitNoiseCoordinate(y + static_cast<float>(kPerlinN));
    int64_t by0 = splitY.base;
    int64_t by1 = by0 + 1;
    float ry0 = splitY.fraction;
    float ry1 = ry0 - 1.0f;

    if (stitch) {
      if (bx0 >= stitch->wrapX) bx0 -= stitch->width;
      if (bx1 >= stitch->wrapX) bx1 -= stitch->width;
      if (by0 >= stitch->wrapY) by0 -= stitch->height;
      if (by1 >= stitch->wrapY) by1 -= stitch->height;
    }

    const int bx0Idx = static_cast<int>(bx0 & 0xFF);
    const int bx1Idx = static_cast<int>(bx1 & 0xFF);
    const int by0Idx = static_cast<int>(by0 & 0xFF);
    const int by1Idx = static_cast<int>(by1 & 0xFF);

    const int i = latticeSelector_[bx0Idx];
    const int j = latticeSelector_[bx1Idx];
    const int b00 = latticeSelector_[i + by0Idx];
    const int b10 = latticeSelector_[j + by0Idx];
    const int b01 = latticeSelector_[i + by1Idx];
    const int b11 = latticeSelector_[j + by1Idx];

    const float sx = sCurveF(rx0);
    const float sy = sCurveF(ry0);

    // Load 4-channel gradient vectors from SOA tables (contiguous float[4]).
    const TurbulenceCorners corners{gradX4_[b00], gradY4_[b00], gradX4_[b10], gradY4_[b10],
                                    gradX4_[b01], gradY4_[b01], gradX4_[b11], gradY4_[b11]};
    const TurbulenceWeights weights{rx0, rx1, ry0, ry1, sx, sy};
    turbulenceBlend4(corners, weights, out);
  }

 private:
  void init(double seedVal) {
    // Seed clamping matching resvg.
    seedVal = boundedFinite(seedVal, static_cast<double>(kRandM - 1));
    long seed;  // NOLINT
    if (seedVal <= 0) {
      seed = static_cast<long>(-seedVal) % (kRandM - 1) + 1;  // NOLINT
    } else {
      seed = static_cast<long>(seedVal);  // NOLINT
    }

    // Generate gradient tables for all 4 channels (R, G, B, A).
    // Each channel gets 256 2D gradient vectors from the sequential RNG stream.
    for (int ch = 0; ch < 4; ch++) {
      for (int k = 0; k < kBLen; k++) {
        // lattice selector filled only on first channel pass.
        if (ch == 0) {
          latticeSelector_[k] = k;
        }

        // Two random calls per gradient vector.
        seed = random(seed);
        gradient_[ch][k][0] = static_cast<double>((seed % (kBLen + kBLen)) - kBLen) / kBLen;
        seed = random(seed);
        gradient_[ch][k][1] = static_cast<double>((seed % (kBLen + kBLen)) - kBLen) / kBLen;

        // Normalize to unit length.
        const double mag = std::sqrt(gradient_[ch][k][0] * gradient_[ch][k][0] +
                                     gradient_[ch][k][1] * gradient_[ch][k][1]);
        if (mag > 1e-10) {
          gradient_[ch][k][0] /= mag;
          gradient_[ch][k][1] /= mag;
        }
      }
    }

    // Fisher-Yates shuffle of the lattice selector (shared across all channels).
    for (int i = kBLen - 1; i > 0; i--) {
      seed = random(seed);
      const int target = static_cast<int>(seed % kBLen);
      std::swap(latticeSelector_[i], latticeSelector_[target]);
    }

    // Duplicate entries for wrapping: indices kBLen..kBLen+kBLenPlus2-1 mirror 0..kBLenPlus2-1.
    for (int i = 0; i < kBLenPlus2; i++) {
      latticeSelector_[kBLen + i] = latticeSelector_[i];
      for (int ch = 0; ch < 4; ch++) {
        gradient_[ch][kBLen + i][0] = gradient_[ch][i][0];
        gradient_[ch][kBLen + i][1] = gradient_[ch][i][1];
      }
    }

    // Build SOA float gradient tables for vectorized 4-channel access.
    // gradX4_[idx] = {ch0_x, ch1_x, ch2_x, ch3_x} as float.
    constexpr int kTableSize = kBLen + kBLenPlus2;
    for (int idx = 0; idx < kTableSize; ++idx) {
      for (int ch = 0; ch < 4; ++ch) {
        gradX4_[idx][ch] = static_cast<float>(gradient_[ch][idx][0]);
        gradY4_[idx][ch] = static_cast<float>(gradient_[ch][idx][1]);
      }
    }
  }

  static long random(long seed) {  // NOLINT
    // Park-Miller LCG using Schrage's method to avoid overflow.
    long result = kRandA * (seed % kRandQ) - kRandR * (seed / kRandQ);  // NOLINT
    if (result <= 0) {
      result += kRandM;
    }
    return result;
  }

  static double sCurve(double t) { return t * t * (3.0 - 2.0 * t); }
  static float sCurveF(float t) { return t * t * (3.0f - 2.0f * t); }

  static double lerp(double t, double a, double b) { return a + t * (b - a); }

  static double dot(const double g[2], double x, double y) { return g[0] * x + g[1] * y; }

  int latticeSelector_[kBLen + kBLenPlus2] = {};
  double gradient_[4][kBLen + kBLenPlus2][2] = {};
  // SOA float gradient tables: gradX4_[idx][ch], gradY4_[idx][ch] for 4-channel loads.
  alignas(16) float gradX4_[kBLen + kBLenPlus2][4] = {};
  alignas(16) float gradY4_[kBLen + kBLenPlus2][4] = {};
};

}  // namespace

void turbulence(Pixmap& dst, const TurbulenceParams& params) {
  const int w = dst.width();
  const int h = dst.height();
  if (w <= 0 || h <= 0) {
    return;
  }

  // Negative baseFrequency produces transparent black output (resvg behavior).
  if (params.baseFrequencyX < 0.0 || params.baseFrequencyY < 0.0) {
    std::memset(dst.data().data(), 0, dst.data().size());
    return;
  }

  // numOctaves <= 0: output is transparent black for turbulence,
  // gray (128) for fractalNoise per resvg behavior.
  if (params.numOctaves <= 0) {
    if (params.type == TurbulenceType::FractalNoise) {
      // (0 * 255 + 255) / 2 = 127.5 -> rounds to 128 per channel (unpremultiplied).
      auto data = dst.data();
      for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
          const int off = (y * w + x) * 4;
          data[off + 0] = 128;
          data[off + 1] = 128;
          data[off + 2] = 128;
          data[off + 3] = 128;
        }
      }
    } else {
      std::memset(dst.data().data(), 0, dst.data().size());
    }
    return;
  }

  TurbulenceGenerator gen(params.seed);

  const int numOctaves = std::min(params.numOctaves, 24);
  const StitchSetup stitchSetup = computeStitchSetup(params);

  auto data = dst.data();

  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      double pixel[4] = {0, 0, 0, 0};

      // Convert pixel coordinates to user-space coordinates using the full
      // inverse transform (handles skew/rotation, not just scale).
      const double px = static_cast<double>(x);
      const double py = static_cast<double>(y);
      const double ux = boundedFinite(params.filterFromDeviceA, kMaximumTransformCoefficient) * px +
                        boundedFinite(params.filterFromDeviceB, kMaximumTransformCoefficient) * py +
                        boundedFinite(params.filterFromDeviceE, kMaximumTransformCoefficient);
      const double uy = boundedFinite(params.filterFromDeviceC, kMaximumTransformCoefficient) * px +
                        boundedFinite(params.filterFromDeviceD, kMaximumTransformCoefficient) * py +
                        boundedFinite(params.filterFromDeviceF, kMaximumTransformCoefficient);

      double freqX = stitchSetup.freqX;
      double freqY = stitchSetup.freqY;
      double ratio = 1.0;
      StitchInfo stitch = stitchSetup.initial;
      const StitchInfo* stitchPtr = stitchSetup.active ? &stitch : nullptr;

      for (int octave = 0; octave < numOctaves; octave++) {
        const double nx = ux * freqX;
        const double ny = uy * freqY;

        double noise[4];
        gen.noise2_4ch(nx, ny, stitchPtr, noise);

        const double invRatio = 1.0 / ratio;
        if (params.type == TurbulenceType::FractalNoise) {
          for (int c = 0; c < 4; ++c) {
            pixel[c] += noise[c] * invRatio;
          }
        } else {
          for (int c = 0; c < 4; ++c) {
            pixel[c] += std::abs(noise[c]) * invRatio;
          }
        }

        freqX *= 2.0;
        freqY *= 2.0;
        ratio *= 2.0;
        if (stitchSetup.active) {
          stitch.advanceOctave();
        }
      }

      // Map noise to pixel values matching resvg:
      // fractalNoise: (sum * 255 + 255) / 2
      // turbulence: sum * 255
      uint8_t rgba[4];
      for (int c = 0; c < 4; c++) {
        double val;
        if (params.type == TurbulenceType::FractalNoise) {
          val = (pixel[c] * 255.0 + 255.0) / 2.0;
        } else {
          val = pixel[c] * 255.0;
        }
        val = std::clamp(val, 0.0, 255.0);
        rgba[c] = static_cast<uint8_t>(val + 0.5);
      }

      // Output is unpremultiplied in resvg, but our pixmaps are premultiplied.
      const uint8_t a = rgba[3];
      const uint8_t r = static_cast<uint8_t>((static_cast<int>(rgba[0]) * a + 127) / 255);
      const uint8_t g = static_cast<uint8_t>((static_cast<int>(rgba[1]) * a + 127) / 255);
      const uint8_t b = static_cast<uint8_t>((static_cast<int>(rgba[2]) * a + 127) / 255);

      const int off = (y * w + x) * 4;
      data[off + 0] = r;
      data[off + 1] = g;
      data[off + 2] = b;
      data[off + 3] = a;
    }
  }
}

void turbulence(FloatPixmap& dst, const TurbulenceParams& params) {
  const int w = dst.width();
  const int h = dst.height();
  if (w <= 0 || h <= 0) {
    return;
  }

  // Negative baseFrequency produces transparent black output (resvg behavior).
  if (params.baseFrequencyX < 0.0 || params.baseFrequencyY < 0.0) {
    dst.clear();
    return;
  }

  // numOctaves <= 0: output is transparent black for turbulence,
  // gray (0.5) for fractalNoise per resvg behavior.
  if (params.numOctaves <= 0) {
    if (params.type == TurbulenceType::FractalNoise) {
      auto data = dst.data();
      const float gray = 128.0f / 255.0f;  // ~0.502, matching uint8 rounding.
      for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
          const int off = (y * w + x) * 4;
          data[off + 0] = gray;
          data[off + 1] = gray;
          data[off + 2] = gray;
          data[off + 3] = gray;
        }
      }
    } else {
      dst.clear();
    }
    return;
  }

  TurbulenceGenerator gen(params.seed);

  const int numOctaves = std::min(params.numOctaves, 24);
  const bool isFractal = (params.type == TurbulenceType::FractalNoise);

  // Pre-convert transform coefficients to float.
  const float fA =
      static_cast<float>(boundedFinite(params.filterFromDeviceA, kMaximumTransformCoefficient));
  const float fB =
      static_cast<float>(boundedFinite(params.filterFromDeviceB, kMaximumTransformCoefficient));
  const float fC =
      static_cast<float>(boundedFinite(params.filterFromDeviceC, kMaximumTransformCoefficient));
  const float fD =
      static_cast<float>(boundedFinite(params.filterFromDeviceD, kMaximumTransformCoefficient));
  const float fE =
      static_cast<float>(boundedFinite(params.filterFromDeviceE, kMaximumTransformCoefficient));
  const float fF =
      static_cast<float>(boundedFinite(params.filterFromDeviceF, kMaximumTransformCoefficient));
  const StitchSetup stitchSetup = computeStitchSetup(params);
  const float baseFreqXf = static_cast<float>(stitchSetup.freqX);
  const float baseFreqYf = static_cast<float>(stitchSetup.freqY);

  auto data = dst.data();

  for (int y = 0; y < h; y++) {
    const float py = static_cast<float>(y);
    for (int x = 0; x < w; x++) {
      float pixel[4] = {0, 0, 0, 0};

      const float px = static_cast<float>(x);
      const float ux = fA * px + fB * py + fE;
      const float uy = fC * px + fD * py + fF;

      float freqX = baseFreqXf;
      float freqY = baseFreqYf;
      float invRatio = 1.0f;
      StitchInfo stitch = stitchSetup.initial;
      const StitchInfo* stitchPtr = stitchSetup.active ? &stitch : nullptr;

      for (int octave = 0; octave < numOctaves; octave++) {
        const float nx = ux * freqX;
        const float ny = uy * freqY;

        float noise[4];
        gen.noise2_4ch_f(nx, ny, stitchPtr, noise);

        if (isFractal) {
          for (int c = 0; c < 4; ++c) {
            pixel[c] += noise[c] * invRatio;
          }
        } else {
          for (int c = 0; c < 4; ++c) {
            pixel[c] += std::abs(noise[c]) * invRatio;
          }
        }

        freqX *= 2.0f;
        freqY *= 2.0f;
        invRatio *= 0.5f;
        if (stitchSetup.active) {
          stitch.advanceOctave();
        }
      }

      // Map noise to [0,1] values:
      // fractalNoise: (sum + 1) / 2
      // turbulence: sum (already [0, 1])
      float rgba[4];
      if (isFractal) {
        for (int c = 0; c < 4; c++) {
          rgba[c] = std::clamp((pixel[c] + 1.0f) * 0.5f, 0.0f, 1.0f);
        }
      } else {
        for (int c = 0; c < 4; c++) {
          rgba[c] = std::clamp(pixel[c], 0.0f, 1.0f);
        }
      }

      // Output is unpremultiplied in resvg, but our pixmaps are premultiplied.
      const float a = rgba[3];
      const int off = (y * w + x) * 4;
      data[off + 0] = rgba[0] * a;
      data[off + 1] = rgba[1] * a;
      data[off + 2] = rgba[2] * a;
      data[off + 3] = a;
    }
  }
}

}  // namespace tiny_skia::filter
