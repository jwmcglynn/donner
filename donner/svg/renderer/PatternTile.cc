#include "donner/svg/renderer/PatternTile.h"

#include <algorithm>
#include <cmath>

namespace donner::svg {
namespace {

bool IsFinite(const Transform2d& transform) {
  for (double value : transform.data) {
    if (!std::isfinite(value)) {
      return false;
    }
  }
  return true;
}

/// Raster size of one tile axis, before rounding up to whole pixels.
///
/// @param tileSize Tile size in pattern units.
/// @param deviceScale Device pixels per pattern unit.
double RequestedRasterSize(double tileSize, double deviceScale) {
  constexpr double kPatternSupersampleScale = 2.0;
  const double deviceSize = tileSize * deviceScale * kPatternSupersampleScale;
  // A tile that is drawn small keeps the resolution of its own units while that fits.
  const double size = std::max(deviceSize, tileSize * kPatternSupersampleScale);
  return size <= kMaxPatternTileRasterDimension ? size : deviceSize;
}

/// Raster size of \p tileRect in whole pixels, or nullopt for a tile that cannot be drawn.
std::optional<Vector2d> RequestedRasterPixels(const Box2d& tileRect,
                                              const Transform2d& deviceFromPattern) {
  const Vector2d tileSize = tileRect.size();
  const double determinant = deviceFromPattern.determinant();
  if (!(tileSize.x > 0.0) || !(tileSize.y > 0.0) || !IsFinite(deviceFromPattern) ||
      determinant == 0.0 || !std::isfinite(determinant) || !std::isfinite(1.0 / determinant)) {
    return std::nullopt;
  }

  const double scaleX = deviceFromPattern.transformVector(Vector2d(1.0, 0.0)).length();
  const double scaleY = deviceFromPattern.transformVector(Vector2d(0.0, 1.0)).length();
  const Vector2d pixels(std::max(1.0, std::ceil(RequestedRasterSize(tileSize.x, scaleX))),
                        std::max(1.0, std::ceil(RequestedRasterSize(tileSize.y, scaleY))));
  if (!std::isfinite(pixels.x) || !std::isfinite(pixels.y)) {
    return std::nullopt;
  }
  return pixels;
}

bool FitsRasterLimit(const Vector2d& pixels) {
  return std::isfinite(pixels.x) && std::isfinite(pixels.y) && pixels.x >= 1.0 && pixels.y >= 1.0 &&
         std::max(pixels.x, pixels.y) <= kMaxPatternTileRasterDimension;
}

/// Whole raster pixels and tiles of the window on one axis, counted from the pattern origin.
struct AxisWindow {
  double tileSize = 0.0;    ///< Tile size in pattern units.
  double tilePixels = 0.0;  ///< Raster pixels of one tile.
  double first = 0.0;       ///< First raster pixel of the window.
  double last = 0.0;        ///< Raster pixel after the window.

  double firstTile() const { return std::floor(first / tilePixels); }
  double tileCount() const { return std::ceil(last / tilePixels) - firstTile(); }
  double patternFromPixel(double pixel) const { return pixel / tilePixels * tileSize; }
};

/// Extent on one axis, in pattern units.
struct AxisExtent {
  double min;
  double max;
};

/// The window on one axis. A tile that fits the raster limit stays whole.
///
/// @param tileSize Tile size in pattern units.
/// @param tilePixels Wanted raster pixels of one tile.
/// @param painted Extent the paint can reach in a full draw.
/// @param maxPixels Limit for the window.
AxisWindow MakeAxisWindow(double tileSize, double tilePixels, const AxisExtent& painted,
                          int maxPixels) {
  if (tilePixels <= kMaxPatternTileRasterDimension) {
    return AxisWindow{tileSize, tilePixels, 0.0, tilePixels};
  }

  // One pixel on each side for the sampling filter, and one for each edge that is rounded outwards.
  constexpr double kMargin = 1.0;
  const double usablePixels = std::max(1.0, maxPixels - 2.0 * kMargin - 2.0);
  const double paintedTiles = (painted.max - painted.min) / tileSize;
  if (paintedTiles * tilePixels > usablePixels) {
    tilePixels = std::max(1.0, std::floor(usablePixels / paintedTiles));
  }
  return AxisWindow{tileSize, tilePixels, std::floor(painted.min / tileSize * tilePixels) - kMargin,
                    std::ceil(painted.max / tileSize * tilePixels) + kMargin};
}

/// Whether \p axis can be rasterized with exact pixel positions.
bool IsUsable(const AxisWindow& axis) {
  constexpr double kMaxExactPixel = 1e15;
  return std::abs(axis.first) < kMaxExactPixel && std::abs(axis.last) < kMaxExactPixel &&
         axis.last - axis.first >= 1.0 && axis.last - axis.first <= kMaxPatternTileRasterDimension;
}

/// The box around \p deviceBounds in pattern units, with a pixel for soft edges.
Box2d PatternBounds(const Transform2d& patternFromDevice, const Box2d& deviceBounds) {
  return patternFromDevice.transformBox(deviceBounds.inflatedBy(1.0));
}

}  // namespace

std::optional<PatternTileRasterMetrics> ComputePatternTileRasterMetrics(
    const Box2d& tileRect, const Transform2d& deviceFromPattern,
    const std::optional<Vector2i>& rasterSize) {
  std::optional<Vector2d> pixels = RequestedRasterPixels(tileRect, deviceFromPattern);
  if (pixels.has_value() && rasterSize.has_value()) {
    pixels = Vector2d(rasterSize->x, rasterSize->y);
  }
  if (!pixels.has_value() || !FitsRasterLimit(*pixels)) {
    return std::nullopt;
  }
  return PatternTileRasterMetrics{
      .pixelWidth = static_cast<int>(pixels->x),
      .pixelHeight = static_cast<int>(pixels->y),
      .rasterFromPatternScale = *pixels / tileRect.size(),
  };
}

bool PatternTileNeedsWindow(const Box2d& tileRect, const Transform2d& deviceFromPattern) {
  const std::optional<Vector2d> pixels = RequestedRasterPixels(tileRect, deviceFromPattern);
  return pixels.has_value() && !FitsRasterLimit(*pixels);
}

std::optional<PatternTileWindow> ComputePatternTileWindow(const PatternTileWindowParams& params) {
  const std::optional<Vector2d> pixels =
      RequestedRasterPixels(params.tileRect, params.deviceFromPattern);
  if (!pixels.has_value()) {
    return std::nullopt;
  }

  const Transform2d patternFromDevice = params.deviceFromPattern.inverse();
  const Box2d painted = PatternBounds(patternFromDevice, params.paintedBounds);
  const AxisWindow x =
      MakeAxisWindow(params.tileRect.width(), pixels->x, {painted.topLeft.x, painted.bottomRight.x},
                     params.maxRasterSize);
  const AxisWindow y =
      MakeAxisWindow(params.tileRect.height(), pixels->y,
                     {painted.topLeft.y, painted.bottomRight.y}, params.maxRasterSize);

  constexpr double kMaxTiles = 16.0;
  if (!IsUsable(x) || !IsUsable(y) || !(x.tileCount() * y.tileCount() <= kMaxTiles)) {
    return std::nullopt;
  }

  PatternTileWindow window{
      .rect = Box2d(Vector2d(x.patternFromPixel(x.first), y.patternFromPixel(y.first)),
                    Vector2d(x.patternFromPixel(x.last), y.patternFromPixel(y.last))),
      .rasterSize =
          Vector2i(static_cast<int>(x.last - x.first), static_cast<int>(y.last - y.first)),
      .tileOrigins = {},
  };
  for (double row = 0.0; row < y.tileCount(); ++row) {
    for (double column = 0.0; column < x.tileCount(); ++column) {
      window.tileOrigins.emplace_back((x.firstTile() + column) * x.tileSize,
                                      (y.firstTile() + row) * y.tileSize);
    }
  }
  return window;
}

Transform2d TargetFromPatternRaster(const Transform2d& targetFromPattern,
                                    const Vector2d& rasterFromPatternScale) {
  return Transform2d::Scale(1.0 / rasterFromPatternScale.x, 1.0 / rasterFromPatternScale.y) *
         targetFromPattern;
}

}  // namespace donner::svg
