#pragma once
/// @file

#include <optional>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"

namespace donner::svg {

/// Maximum raster dimension for one pattern-tile axis. A larger tile is drawn through a window.
inline constexpr int kMaxPatternTileRasterDimension = 4096;

/**
 * Validated dimensions and scale for a rasterized pattern tile.
 */
struct PatternTileRasterMetrics {
  int pixelWidth;
  int pixelHeight;
  Vector2d rasterFromPatternScale;
};

/**
 * Computes raster dimensions for a logical pattern tile, at twice the resolution of the device.
 *
 * @param tileRect Logical pattern tile rectangle.
 * @param deviceFromPattern Transform from logical pattern coordinates to device pixels.
 * @param rasterSize Raster size to use instead, as chosen by \ref ComputePatternTileWindow.
 * @return Raster metrics, or nullopt when an input is non-finite, non-positive or singular, or a
 *   dimension exceeds \ref kMaxPatternTileRasterDimension.
 */
std::optional<PatternTileRasterMetrics> ComputePatternTileRasterMetrics(
    const Box2d& tileRect, const Transform2d& deviceFromPattern,
    const std::optional<Vector2i>& rasterSize = std::nullopt);

/// Whether \ref ComputePatternTileRasterMetrics refuses a valid tile because of its size.
bool PatternTileNeedsWindow(const Box2d& tileRect, const Transform2d& deviceFromPattern);

/// Input of \ref ComputePatternTileWindow.
struct PatternTileWindowParams {
  Box2d tileRect;                 ///< Logical pattern tile rectangle, at the origin.
  Transform2d deviceFromPattern;  ///< Transform from pattern coordinates to device pixels.
  Box2d paintedBounds;            ///< Device bounds the paint can reach in a full draw.
  int maxRasterSize = kMaxPatternTileRasterDimension;  ///< Limit for each window dimension.
};

/// The part of a repeating pattern that one paint can show.
struct PatternTileWindow {
  Box2d rect;                         ///< Window in pattern coordinates.
  Vector2i rasterSize;                ///< Raster size of the window.
  std::vector<Vector2d> tileOrigins;  ///< Origins of the tiles that touch the window.
};

/**
 * Computes the window to rasterize in place of a tile that is too large.
 *
 * Tile edges and window edges fall on whole raster pixels. The window covers everything that a full
 * draw can show, so a partial draw makes the same pixels.
 * An axis on which the tile is small enough keeps the whole tile, which then repeats there.
 *
 * @return The window, or nullopt when an input is not usable or too many tiles are visible.
 */
std::optional<PatternTileWindow> ComputePatternTileWindow(const PatternTileWindowParams& params);

/**
 * Converts a logical pattern-to-target transform into a raster-tile-to-target transform.
 *
 * @param targetFromPattern Transform from logical pattern coordinates to target coordinates.
 * @param rasterFromPatternScale Raster pixels per logical pattern unit.
 * @return Transform from raster-tile pixel coordinates to target coordinates.
 */
Transform2d TargetFromPatternRaster(const Transform2d& targetFromPattern,
                                    const Vector2d& rasterFromPatternScale);

}  // namespace donner::svg
