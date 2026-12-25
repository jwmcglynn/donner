#include "ConvolveMatrix.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "tiny_skia/filter/SimdVec.h"

namespace tiny_skia::filter {

namespace {

/// Normalizes without an overflowing reciprocal turning zero channels into NaN.
class ConvolveNormalization {
 public:
  /// @param divisor Nonzero divisor applied to each accumulated channel.
  explicit ConvolveNormalization(double divisor)
      : divisor_(divisor), inverse_(1.0 / divisor), useInverse_(std::isfinite(inverse_)) {}

  /// @param value Accumulated channel before normalization.
  double apply(double value) const { return useInverse_ ? value * inverse_ : value / divisor_; }

 private:
  double divisor_;
  double inverse_;
  bool useInverse_;
};

/// Fetch a premultiplied pixel from the source with edge mode handling.
/// Returns premultiplied RGBA as doubles in [0, 1].
void fetchPixel(const std::span<const std::uint8_t>& srcData, int w, int h, int x, int y,
                ConvolveEdgeMode edgeMode, double& r, double& g, double& b, double& a) {
  if (x < 0 || x >= w || y < 0 || y >= h) {
    switch (edgeMode) {
      case ConvolveEdgeMode::Duplicate:
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        break;
      case ConvolveEdgeMode::Wrap:
        x = ((x % w) + w) % w;
        y = ((y % h) + h) % h;
        break;
      case ConvolveEdgeMode::None:
        r = g = b = a = 0.0;
        return;
    }
  }

  const int idx = (y * w + x) * 4;
  r = srcData[idx + 0] / 255.0;
  g = srcData[idx + 1] / 255.0;
  b = srcData[idx + 2] / 255.0;
  a = srcData[idx + 3] / 255.0;
}

}  // namespace

void convolveMatrix(const Pixmap& src, Pixmap& dst, const ConvolveParams& params) {
  const int w = static_cast<int>(src.width());
  const int h = static_cast<int>(src.height());

  if (w <= 0 || h <= 0 || params.orderX <= 0 || params.orderY <= 0) {
    return;
  }

  if (static_cast<int>(params.kernel.size()) < params.orderX * params.orderY) {
    return;
  }

  auto srcData = src.data();
  auto dstData = dst.data();

  const ConvolveNormalization normalization(params.divisor);

  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumA = 0.0;

      for (int ky = 0; ky < params.orderY; ++ky) {
        for (int kx = 0; kx < params.orderX; ++kx) {
          const int srcX = x - params.targetX + kx;
          const int srcY = y - params.targetY + ky;

          // SVG spec note: "the kernel matrix is rotated 180 degrees relative to the
          // source and destination images in order to match convolution theory."  Read
          // the kernel in reversed order (180° rotation) so that the mathematical
          // convolution convention is followed while keeping the window position
          // unchanged.
          const double weight =
              params.kernel[(params.orderY - 1 - ky) * params.orderX + (params.orderX - 1 - kx)];

          double pr, pg, pb, pa;
          fetchPixel(srcData, w, h, srcX, srcY, params.edgeMode, pr, pg, pb, pa);

          if (params.preserveAlpha && pa > 0.0) {
            // Per SVG spec: when preserveAlpha=true, convolve unpremultiplied color values.
            const double invA = 1.0 / pa;
            pr *= invA;
            pg *= invA;
            pb *= invA;
          }

          sumR += weight * pr;
          sumG += weight * pg;
          sumB += weight * pb;
          sumA += weight * pa;
        }
      }

      const int centerIdx = (y * w + x) * 4;
      const double srcAlpha = srcData[centerIdx + 3] / 255.0;

      double outR, outG, outB, outA;
      if (params.preserveAlpha) {
        // preserveAlpha: convolution on unpremultiplied RGB, bias is unscaled, then re-premultiply.
        outR = std::clamp(normalization.apply(sumR) + params.bias, 0.0, 1.0) * srcAlpha;
        outG = std::clamp(normalization.apply(sumG) + params.bias, 0.0, 1.0) * srcAlpha;
        outB = std::clamp(normalization.apply(sumB) + params.bias, 0.0, 1.0) * srcAlpha;
        outA = srcAlpha;
      } else {
        // SVG color bias uses raw convolved alpha, before output clamping.
        const double rawAlpha = normalization.apply(sumA) + params.bias;
        outA = std::clamp(rawAlpha, 0.0, 1.0);
        outR = normalization.apply(sumR) + params.bias * rawAlpha;
        outG = normalization.apply(sumG) + params.bias * rawAlpha;
        outB = normalization.apply(sumB) + params.bias * rawAlpha;
        outR = std::clamp(outR, 0.0, outA);
        outG = std::clamp(outG, 0.0, outA);
        outB = std::clamp(outB, 0.0, outA);
      }

      // Write premultiplied output.
      const int dstIdx = (y * w + x) * 4;
      dstData[dstIdx + 0] = static_cast<std::uint8_t>(std::round(outR * 255.0));
      dstData[dstIdx + 1] = static_cast<std::uint8_t>(std::round(outG * 255.0));
      dstData[dstIdx + 2] = static_cast<std::uint8_t>(std::round(outB * 255.0));
      dstData[dstIdx + 3] = static_cast<std::uint8_t>(std::round(outA * 255.0));
    }
  }
}

namespace {

/// The full raster or a logical subrectangle used by wrapping samples.
struct FloatSampleBounds {
  int left;
  int top;
  int right;
  int bottom;
};

FloatSampleBounds floatSampleBounds(int w, int h, ConvolveEdgeMode mode,
                                    std::optional<ScreenIntRect> wrapRegion) {
  if (mode != ConvolveEdgeMode::Wrap || !wrapRegion) {
    return {0, 0, w, h};
  }
  return {static_cast<int>(std::min(wrapRegion->left(), static_cast<std::uint32_t>(w))),
          static_cast<int>(std::min(wrapRegion->top(), static_cast<std::uint32_t>(h))),
          static_cast<int>(std::min(wrapRegion->right(), static_cast<std::uint32_t>(w))),
          static_cast<int>(std::min(wrapRegion->bottom(), static_cast<std::uint32_t>(h)))};
}

int wrapCoordinate(int value, int first, int length) {
  const int relative = (value - first) % length;
  return first + (relative < 0 ? relative + length : relative);
}

/// Fetch a premultiplied pixel from a float source with edge mode handling.
void fetchPixelFloat(const std::span<const float>& srcData, int stride, int x, int y,
                     ConvolveEdgeMode edgeMode, const FloatSampleBounds& bounds, double& r,
                     double& g, double& b, double& a) {
  if (x < bounds.left || x >= bounds.right || y < bounds.top || y >= bounds.bottom) {
    switch (edgeMode) {
      case ConvolveEdgeMode::Duplicate:
        x = std::clamp(x, bounds.left, bounds.right - 1);
        y = std::clamp(y, bounds.top, bounds.bottom - 1);
        break;
      case ConvolveEdgeMode::Wrap:
        if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
          r = g = b = a = 0.0;
          return;
        }
        x = wrapCoordinate(x, bounds.left, bounds.right - bounds.left);
        y = wrapCoordinate(y, bounds.top, bounds.bottom - bounds.top);
        break;
      case ConvolveEdgeMode::None:
        r = g = b = a = 0.0;
        return;
    }
  }

  const int idx = (y * stride + x) * 4;
  r = srcData[idx + 0];
  g = srcData[idx + 1];
  b = srcData[idx + 2];
  a = srcData[idx + 3];
}

/// Fetch a premultiplied pixel from a float source with bilinear interpolation and edge handling.
void fetchPixelFloatBilinear(const std::span<const float>& srcData, int stride, double x, double y,
                             ConvolveEdgeMode edgeMode, const FloatSampleBounds& bounds, double& r,
                             double& g, double& b, double& a) {
  if (!std::isfinite(x) || !std::isfinite(y) || bounds.right <= bounds.left ||
      bounds.bottom <= bounds.top) {
    r = g = b = a = 0.0;
    return;
  }

  const double minX = static_cast<double>(bounds.left);
  const double minY = static_cast<double>(bounds.top);
  const double maxX = static_cast<double>(bounds.right);
  const double maxY = static_cast<double>(bounds.bottom);

  switch (edgeMode) {
    case ConvolveEdgeMode::None:
      if (x <= minX - 1.0 || x >= maxX || y <= minY - 1.0 || y >= maxY) {
        r = g = b = a = 0.0;
        return;
      }
      break;
    case ConvolveEdgeMode::Duplicate:
      x = std::clamp(x, minX, static_cast<double>(bounds.right - 1));
      y = std::clamp(y, minY, static_cast<double>(bounds.bottom - 1));
      break;
    case ConvolveEdgeMode::Wrap: {
      const double width = maxX - minX;
      const double height = maxY - minY;
      double relX = std::fmod(x - minX, width);
      if (relX < 0.0) {
        relX += width;
      }
      if (relX >= width) {
        relX = 0.0;
      }
      double relY = std::fmod(y - minY, height);
      if (relY < 0.0) {
        relY += height;
      }
      if (relY >= height) {
        relY = 0.0;
      }
      x = minX + relX;
      y = minY + relY;
      break;
    }
  }

  const double floorX = std::floor(x);
  const double floorY = std::floor(y);
  const int ix = static_cast<int>(floorX);
  const int iy = static_cast<int>(floorY);
  const double wx = x - floorX;
  const double wy = y - floorY;

  double r00, g00, b00, a00;
  fetchPixelFloat(srcData, stride, ix, iy, edgeMode, bounds, r00, g00, b00, a00);
  if (wx == 0.0 && wy == 0.0) {
    r = r00;
    g = g00;
    b = b00;
    a = a00;
    return;
  }

  double r10, g10, b10, a10;
  double r01, g01, b01, a01;
  double r11, g11, b11, a11;
  fetchPixelFloat(srcData, stride, ix + 1, iy, edgeMode, bounds, r10, g10, b10, a10);
  fetchPixelFloat(srcData, stride, ix, iy + 1, edgeMode, bounds, r01, g01, b01, a01);
  fetchPixelFloat(srcData, stride, ix + 1, iy + 1, edgeMode, bounds, r11, g11, b11, a11);

  const double topR = r00 + wx * (r10 - r00);
  const double topG = g00 + wx * (g10 - g00);
  const double topB = b00 + wx * (b10 - b00);
  const double topA = a00 + wx * (a10 - a00);

  const double botR = r01 + wx * (r11 - r01);
  const double botG = g01 + wx * (g11 - g01);
  const double botB = b01 + wx * (b11 - b01);
  const double botA = a01 + wx * (a11 - a01);

  r = topR + wy * (botR - topR);
  g = topG + wy * (botG - topG);
  b = topB + wy * (botB - topB);
  a = topA + wy * (botA - topA);
}

double resolveKernelStepAxis(double step) {
  return (std::isfinite(step) && step > 0.0) ? step : 1.0;
}

void convolvePixelFloat(const std::span<const float>& srcData, const std::span<float>& dstData,
                        int w, int x, int y, const ConvolveParams& params,
                        const ConvolveNormalization& normalization, const FloatSampleBounds& bounds,
                        double stepX, double stepY, bool defaultStep) {
  double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumA = 0.0;

  for (int ky = 0; ky < params.orderY; ++ky) {
    for (int kx = 0; kx < params.orderX; ++kx) {
      // SVG spec note: "the kernel matrix is rotated 180 degrees relative to the
      // source and destination images in order to match convolution theory."  Read
      // the kernel in reversed order (180° rotation) so that the mathematical
      // convolution convention is followed while keeping the window position
      // unchanged.
      const double weight =
          params.kernel[(params.orderY - 1 - ky) * params.orderX + (params.orderX - 1 - kx)];

      double pr, pg, pb, pa;
      if (defaultStep) {
        fetchPixelFloat(srcData, w, x - params.targetX + kx, y - params.targetY + ky,
                        params.edgeMode, bounds, pr, pg, pb, pa);
      } else {
        const double srcX =
            static_cast<double>(x) + static_cast<double>(kx - params.targetX) * stepX;
        const double srcY =
            static_cast<double>(y) + static_cast<double>(ky - params.targetY) * stepY;
        fetchPixelFloatBilinear(srcData, w, srcX, srcY, params.edgeMode, bounds, pr, pg, pb, pa);
      }

      if (params.preserveAlpha && pa > 0.0) {
        const double invA = 1.0 / pa;
        pr *= invA;
        pg *= invA;
        pb *= invA;
      }

      sumR += weight * pr;
      sumG += weight * pg;
      sumB += weight * pb;
      sumA += weight * pa;
    }
  }

  const int centerIdx = (y * w + x) * 4;
  const double srcAlpha = srcData[centerIdx + 3];

  double outR, outG, outB, outA;
  if (params.preserveAlpha) {
    outR = std::clamp(normalization.apply(sumR) + params.bias, 0.0, 1.0) * srcAlpha;
    outG = std::clamp(normalization.apply(sumG) + params.bias, 0.0, 1.0) * srcAlpha;
    outB = std::clamp(normalization.apply(sumB) + params.bias, 0.0, 1.0) * srcAlpha;
    outA = srcAlpha;
  } else {
    const double rawAlpha = normalization.apply(sumA) + params.bias;
    outA = std::clamp(rawAlpha, 0.0, 1.0);
    outR = std::clamp(normalization.apply(sumR) + params.bias * rawAlpha, 0.0, outA);
    outG = std::clamp(normalization.apply(sumG) + params.bias * rawAlpha, 0.0, outA);
    outB = std::clamp(normalization.apply(sumB) + params.bias * rawAlpha, 0.0, outA);
  }

  dstData[centerIdx + 0] = static_cast<float>(outR);
  dstData[centerIdx + 1] = static_cast<float>(outG);
  dstData[centerIdx + 2] = static_cast<float>(outB);
  dstData[centerIdx + 3] = static_cast<float>(outA);
}

}  // namespace

void convolveMatrix(const FloatPixmap& src, FloatPixmap& dst, const ConvolveParams& params,
                    std::optional<ScreenIntRect> wrapRegion) {
  const int w = static_cast<int>(src.width());
  const int h = static_cast<int>(src.height());

  if (w <= 0 || h <= 0 || params.orderX <= 0 || params.orderY <= 0) {
    return;
  }

  if (static_cast<int>(params.kernel.size()) < params.orderX * params.orderY) {
    return;
  }

  const auto srcData = src.data();
  auto dstData = dst.data();

  const ConvolveNormalization normalization(params.divisor);
  const FloatSampleBounds bounds = floatSampleBounds(w, h, params.edgeMode, wrapRegion);
  const double stepX = resolveKernelStepAxis(params.kernelUnitLengthX);
  const double stepY = resolveKernelStepAxis(params.kernelUnitLengthY);
  const bool defaultStep = (stepX == 1.0 && stepY == 1.0);

  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      convolvePixelFloat(srcData, dstData, w, x, y, params, normalization, bounds, stepX, stepY,
                         defaultStep);
    }
  }
}

}  // namespace tiny_skia::filter
