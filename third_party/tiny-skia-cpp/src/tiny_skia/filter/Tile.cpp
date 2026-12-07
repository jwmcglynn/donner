#include "Tile.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace tiny_skia::filter {

void tile(const Pixmap& src, Pixmap& dst, int tileX, int tileY, int tileW, int tileH) {
  const int w = static_cast<int>(dst.width());
  const int h = static_cast<int>(dst.height());
  const int srcW = static_cast<int>(src.width());
  const int srcH = static_cast<int>(src.height());

  if (tileW <= 0 || tileH <= 0 || w <= 0 || h <= 0) {
    return;
  }

  auto srcData = src.data();
  auto dstData = dst.data();

  // Build one full-width tile row, then memcpy it for repeated Y tiles.
  // This avoids per-pixel modulo arithmetic.
  for (int y = 0; y < h; ++y) {
    int ty = ((y - tileY) % tileH);
    if (ty < 0) {
      ty += tileH;
    }
    ty += tileY;

    auto* dstRow = dstData.data() + static_cast<std::size_t>(y) * w * 4;

    if (ty < 0 || ty >= srcH) {
      std::memset(dstRow, 0, static_cast<std::size_t>(w) * 4);
      continue;
    }

    const auto* srcRow = srcData.data() + static_cast<std::size_t>(ty) * srcW * 4;

    // Build the row by copying tile-width chunks.
    // First, determine the tile source range clamped to src bounds.
    const int clampedTileX = std::max(0, tileX);
    const int clampedTileR = std::min(srcW, tileX + tileW);
    const int clampedW = clampedTileR - clampedTileX;

    if (clampedW <= 0) {
      std::memset(dstRow, 0, static_cast<std::size_t>(w) * 4);
      continue;
    }

    // Compute the starting x offset within the tile for x=0.
    int startTx = ((-tileX) % tileW);
    if (startTx < 0) {
      startTx += tileW;
    }
    // startTx is now the offset into the tile for dst x=0.
    // Map that back to src coordinates.
    int x = 0;

    // Handle initial partial tile.
    int offsetInTile = startTx;
    if (offsetInTile >= clampedW) {
      // Initial offset lands in the transparent region before tile wraps.
      int skip = tileW - offsetInTile;
      if (skip > 0 && x < w) {
        int clearLen = std::min(skip, w - x);
        std::memset(dstRow + x * 4, 0, static_cast<std::size_t>(clearLen) * 4);
        x += clearLen;
      }
      offsetInTile = 0;
    }

    // Copy the remainder of the first partial tile.
    if (offsetInTile > 0 && x < w) {
      int copyLen = std::min(clampedW - offsetInTile, w - x);
      if (copyLen > 0) {
        std::memcpy(dstRow + x * 4, srcRow + (clampedTileX + offsetInTile) * 4,
                    static_cast<std::size_t>(copyLen) * 4);
        x += copyLen;
      }
      // Clear any transparent gap at end of tile.
      int gap = tileW - clampedW;
      if (gap > 0 && x < w) {
        int clearLen = std::min(gap, w - x);
        std::memset(dstRow + x * 4, 0, static_cast<std::size_t>(clearLen) * 4);
        x += clearLen;
      }
    }

    // Copy full tile repeats.
    const auto* tileSrc = srcRow + clampedTileX * 4;
    const int tileGap = tileW - clampedW;
    while (x + tileW <= w) {
      std::memcpy(dstRow + x * 4, tileSrc, static_cast<std::size_t>(clampedW) * 4);
      x += clampedW;
      if (tileGap > 0) {
        std::memset(dstRow + x * 4, 0, static_cast<std::size_t>(tileGap) * 4);
        x += tileGap;
      }
    }

    // Copy final partial tile.
    if (x < w) {
      int remain = w - x;
      int copyLen = std::min(clampedW, remain);
      std::memcpy(dstRow + x * 4, tileSrc, static_cast<std::size_t>(copyLen) * 4);
      x += copyLen;
      if (x < w) {
        std::memset(dstRow + x * 4, 0, static_cast<std::size_t>(w - x) * 4);
      }
    }
  }
}

void tile(const FloatPixmap& src, FloatPixmap& dst, int tileX, int tileY, int tileW, int tileH) {
  const int w = static_cast<int>(dst.width());
  const int h = static_cast<int>(dst.height());

  if (tileW <= 0 || tileH <= 0 || w <= 0 || h <= 0) {
    return;
  }

  auto srcData = src.data();
  auto dstData = dst.data();

  for (int y = 0; y < h; ++y) {
    // Compute which row of the tile this maps to.
    int ty = ((y - tileY) % tileH);
    if (ty < 0) {
      ty += tileH;
    }
    ty += tileY;
    // Clamp to pixmap bounds.
    if (ty < 0 || ty >= static_cast<int>(src.height())) {
      // This tile row is outside src -- leave dst row transparent.
      std::fill_n(dstData.data() + y * w * 4, w * 4, 0.0f);
      continue;
    }

    for (int x = 0; x < w; ++x) {
      int tx = ((x - tileX) % tileW);
      if (tx < 0) {
        tx += tileW;
      }
      tx += tileX;
      // Clamp to pixmap bounds.
      if (tx < 0 || tx >= static_cast<int>(src.width())) {
        const int dstIdx = (y * w + x) * 4;
        dstData[dstIdx + 0] = 0.0f;
        dstData[dstIdx + 1] = 0.0f;
        dstData[dstIdx + 2] = 0.0f;
        dstData[dstIdx + 3] = 0.0f;
        continue;
      }

      const int srcIdx = (ty * static_cast<int>(src.width()) + tx) * 4;
      const int dstIdx = (y * w + x) * 4;
      dstData[dstIdx + 0] = srcData[srcIdx + 0];
      dstData[dstIdx + 1] = srcData[srcIdx + 1];
      dstData[dstIdx + 2] = srcData[srcIdx + 2];
      dstData[dstIdx + 3] = srcData[srcIdx + 3];
    }
  }
}

namespace {

bool HasFiniteTransformedTileParams(const TransformedTileParams& params) {
  return std::isfinite(params.invA) && std::isfinite(params.invB) && std::isfinite(params.invC) &&
         std::isfinite(params.invD) && std::isfinite(params.invE) && std::isfinite(params.invF) &&
         std::isfinite(params.stepXX) && std::isfinite(params.stepXY) &&
         std::isfinite(params.stepYX) && std::isfinite(params.stepYY) &&
         std::isfinite(params.userX0) && std::isfinite(params.userY0) &&
         std::isfinite(params.userW) && std::isfinite(params.userH) && params.userW > 0.0 &&
         params.userH > 0.0 && std::isfinite(params.userX0 + params.userW) &&
         std::isfinite(params.userY0 + params.userH);
}

}  // namespace

void tileTransformed(const FloatPixmap& src, FloatPixmap& dst,
                     const TransformedTileParams& params) {
  const int w = static_cast<int>(dst.width());
  const int h = static_cast<int>(dst.height());
  const int srcW = static_cast<int>(src.width());
  const int srcH = static_cast<int>(src.height());

  if (!HasFiniteTransformedTileParams(params) || w <= 0 || h <= 0 || srcW <= 0 || srcH <= 0) {
    return;
  }

  const auto srcData = src.data();
  auto dstData = dst.data();
  const double userX1 = params.userX0 + params.userW;
  const double userY1 = params.userY0 + params.userH;
  const double maxBaseX = static_cast<double>(srcW);
  const double maxBaseY = static_cast<double>(srcH);

  auto isInsideUserSubregion = [&](int px, int py) -> bool {
    const double cx = static_cast<double>(px) + 0.5;
    const double cy = static_cast<double>(py) + 0.5;
    const double ux = params.invA * cx + params.invC * cy + params.invE;
    const double uy = params.invB * cx + params.invD * cy + params.invF;
    return ux >= params.userX0 && ux < userX1 && uy >= params.userY0 && uy < userY1;
  };

  auto accumulateNeighbor = [&](int px, int py, double weight, double accum[4],
                                double& totalWeight) {
    if (!isInsideUserSubregion(px, py)) {
      return;
    }
    totalWeight += weight;
    if (px < 0 || py < 0 || px >= srcW || py >= srcH) {
      return;
    }
    const std::size_t srcIdx =
        (static_cast<std::size_t>(py) * static_cast<std::size_t>(srcW) + px) * 4;
    accum[0] += static_cast<double>(srcData[srcIdx + 0]) * weight;
    accum[1] += static_cast<double>(srcData[srcIdx + 1]) * weight;
    accum[2] += static_cast<double>(srcData[srcIdx + 2]) * weight;
    accum[3] += static_cast<double>(srcData[srcIdx + 3]) * weight;
  };

  for (int y = 0; y < h; ++y) {
    const double centerY = static_cast<double>(y) + 0.5;
    for (int x = 0; x < w; ++x) {
      const double centerX = static_cast<double>(x) + 0.5;
      const double userX = params.invA * centerX + params.invC * centerY + params.invE;
      const double userY = params.invB * centerX + params.invD * centerY + params.invF;
      const double tileCol = std::floor((userX - params.userX0) / params.userW);
      const double tileRow = std::floor((userY - params.userY0) / params.userH);
      const double sampleX = centerX - tileCol * params.stepXX - tileRow * params.stepYX;
      const double sampleY = centerY - tileCol * params.stepXY - tileRow * params.stepYY;

      const std::size_t dstIdx =
          (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + x) * 4;
      const double baseX = std::floor(sampleX - 0.5);
      const double baseY = std::floor(sampleY - 0.5);
      if (!std::isfinite(sampleX) || !std::isfinite(sampleY) || !std::isfinite(baseX) ||
          !std::isfinite(baseY) || baseX < -1.0 || baseX > maxBaseX || baseY < -1.0 ||
          baseY > maxBaseY) {
        dstData[dstIdx + 0] = 0.0f;
        dstData[dstIdx + 1] = 0.0f;
        dstData[dstIdx + 2] = 0.0f;
        dstData[dstIdx + 3] = 0.0f;
        continue;
      }

      const double fx = (sampleX - 0.5) - baseX;
      const double fy = (sampleY - 0.5) - baseY;
      const int ix0 = static_cast<int>(baseX);
      const int iy0 = static_cast<int>(baseY);

      double accum[4] = {0.0, 0.0, 0.0, 0.0};
      double totalWeight = 0.0;
      accumulateNeighbor(ix0, iy0, (1.0 - fx) * (1.0 - fy), accum, totalWeight);
      accumulateNeighbor(ix0 + 1, iy0, fx * (1.0 - fy), accum, totalWeight);
      accumulateNeighbor(ix0, iy0 + 1, (1.0 - fx) * fy, accum, totalWeight);
      accumulateNeighbor(ix0 + 1, iy0 + 1, fx * fy, accum, totalWeight);

      if (totalWeight > 0.0) {
        const double invWeight = 1.0 / totalWeight;
        dstData[dstIdx + 0] = static_cast<float>(accum[0] * invWeight);
        dstData[dstIdx + 1] = static_cast<float>(accum[1] * invWeight);
        dstData[dstIdx + 2] = static_cast<float>(accum[2] * invWeight);
        dstData[dstIdx + 3] = static_cast<float>(accum[3] * invWeight);
      } else {
        const double nearestX = std::floor(sampleX);
        const double nearestY = std::floor(sampleY);
        if (std::isfinite(nearestX) && std::isfinite(nearestY) && nearestX >= 0.0 &&
            nearestY >= 0.0 && nearestX < maxBaseX && nearestY < maxBaseY) {
          const int nx = static_cast<int>(nearestX);
          const int ny = static_cast<int>(nearestY);
          if (isInsideUserSubregion(nx, ny)) {
            const std::size_t srcIdx =
                (static_cast<std::size_t>(ny) * static_cast<std::size_t>(srcW) + nx) * 4;
            dstData[dstIdx + 0] = srcData[srcIdx + 0];
            dstData[dstIdx + 1] = srcData[srcIdx + 1];
            dstData[dstIdx + 2] = srcData[srcIdx + 2];
            dstData[dstIdx + 3] = srcData[srcIdx + 3];
            continue;
          }
        }
        dstData[dstIdx + 0] = 0.0f;
        dstData[dstIdx + 1] = 0.0f;
        dstData[dstIdx + 2] = 0.0f;
        dstData[dstIdx + 3] = 0.0f;
      }
    }
  }
}

}  // namespace tiny_skia::filter
