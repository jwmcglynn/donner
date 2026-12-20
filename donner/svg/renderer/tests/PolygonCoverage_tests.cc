#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/RendererImage.h"
#include "tiny_skia/Mask.h"
#include "tiny_skia/Path.h"
#include "tiny_skia/PathBuilder.h"
#include "tiny_skia/Transform.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::CropBitmap;
using editor::tests::PixelmatchIdentityParams;
using tiny_skia::FillRule;

// Clip the original float vertices against the four sides of a pixel. This geometric
// oracle shares no edge setup, scanline partition or rounding code with the rasterizer.
struct Point2D {
  double x = 0.0;
  double y = 0.0;
};

std::vector<Point2D> ClipPolygonHalfPlane(const std::vector<Point2D>& poly, auto inside,
                                          auto intersect) {
  std::vector<Point2D> out;
  if (poly.empty()) {
    return out;
  }
  Point2D prev = poly.back();
  bool prevInside = inside(prev);
  for (const Point2D& curr : poly) {
    const bool currInside = inside(curr);
    if (currInside) {
      if (!prevInside) {
        out.push_back(intersect(prev, curr));
      }
      out.push_back(curr);
    } else if (prevInside) {
      out.push_back(intersect(prev, curr));
    }
    prev = curr;
    prevInside = currInside;
  }
  return out;
}

double PolygonAreaInPixel(const std::vector<Point2D>& polygon, int px, int py) {
  const double x0 = static_cast<double>(px);
  const double x1 = x0 + 1.0;
  const double y0 = static_cast<double>(py);
  const double y1 = y0 + 1.0;

  auto clipped = ClipPolygonHalfPlane(
      polygon, [x0](const Point2D& p) { return p.x >= x0; },
      [x0](const Point2D& a, const Point2D& b) {
        const double t = (x0 - a.x) / (b.x - a.x);
        return Point2D{x0, a.y + t * (b.y - a.y)};
      });
  clipped = ClipPolygonHalfPlane(
      clipped, [x1](const Point2D& p) { return p.x <= x1; },
      [x1](const Point2D& a, const Point2D& b) {
        const double t = (x1 - a.x) / (b.x - a.x);
        return Point2D{x1, a.y + t * (b.y - a.y)};
      });
  clipped = ClipPolygonHalfPlane(
      clipped, [y0](const Point2D& p) { return p.y >= y0; },
      [y0](const Point2D& a, const Point2D& b) {
        const double t = (y0 - a.y) / (b.y - a.y);
        return Point2D{a.x + t * (b.x - a.x), y0};
      });
  clipped = ClipPolygonHalfPlane(
      clipped, [y1](const Point2D& p) { return p.y <= y1; },
      [y1](const Point2D& a, const Point2D& b) {
        const double t = (y1 - a.y) / (b.y - a.y);
        return Point2D{a.x + t * (b.x - a.x), y1};
      });

  if (clipped.size() < 3) {
    return 0.0;
  }
  double area2 = 0.0;
  for (std::size_t i = 0; i < clipped.size(); ++i) {
    const Point2D& a = clipped[i];
    const Point2D& b = clipped[(i + 1) % clipped.size()];
    area2 += a.x * b.y - b.x * a.y;
  }
  return std::abs(area2) * 0.5;
}

using Polygon = std::vector<Point2D>;

/// Encode coverage as opaque gray so that every step of the mask is visible in the PNGs.
RendererBitmap CoverageBitmap(Vector2i size, auto sample) {
  RendererBitmap bitmap;
  bitmap.dimensions = size;
  bitmap.rowBytes = static_cast<std::size_t>(size.x) * 4;
  bitmap.pixels.reserve(bitmap.rowBytes * size.y);
  for (int y = 0; y < size.y; ++y) {
    for (int x = 0; x < size.x; ++x) {
      const auto value = static_cast<std::uint8_t>(sample(x, y));
      bitmap.pixels.insert(bitmap.pixels.end(), {value, value, value, 255});
    }
  }
  return bitmap;
}

RendererBitmap AreaBitmap(Vector2i size, auto area) {
  return CoverageBitmap(
      size, [&](int x, int y) { return std::lround(255.0 * std::clamp(area(x, y), 0.0, 1.0)); });
}

RendererBitmap Rasterize(std::span<const Polygon> contours, FillRule rule,
                         Vector2i size = Vector2i(12, 8), bool close = true) {
  tiny_skia::PathBuilder builder;
  for (const auto& contour : contours) {
    builder.moveTo(static_cast<float>(contour.front().x), static_cast<float>(contour.front().y));
    for (std::size_t i = 1; i < contour.size(); ++i) {
      builder.lineTo(static_cast<float>(contour[i].x), static_cast<float>(contour[i].y));
    }
    if (close) {
      builder.close();
    }
  }
  const auto path = builder.finish();
  auto mask = tiny_skia::Mask::fromSize(size.x, size.y);
  if (!path || !mask) {
    ADD_FAILURE() << "Unable to build polygon mask";
    return {};
  }
  mask->fillPath(*path, rule, true, tiny_skia::Transform::identity());
  return CoverageBitmap(size, [&](int x, int y) { return mask->data()[y * size.x + x]; });
}

TEST(PolygonCoverageTest, DisjointContoursPreserveEachOthersCoverage) {
  // The two triangles in #2347 changed 135 pixels in the left half of one mask.
  const Vector2i size(256, 128);
  const Polygon left = {{20.3f, 20.2f}, {24.1f, 90.7f}, {60.6f, 88.1f}};
  const Polygon right = {{200.2f, 30.6f}, {231.7f, 35.3f}, {210.4f, 95.9f}};
  const auto single = Rasterize(std::array{left}, FillRule::Winding, size);
  const auto both = Rasterize(std::array{left, right}, FillRule::Winding, size);
  const Vector2i half(128, 128);
  CompareBitmapToBitmap(CropBitmap(both, Vector2i::Zero(), half),
                        CropBitmap(single, Vector2i::Zero(), half), "disjoint_left",
                        PixelmatchIdentityParams());
  const auto leftArea = [&](int x, int y) { return PolygonAreaInPixel(left, x, y); };
  const auto combinedArea = [&](int x, int y) {
    return leftArea(x, y) + PolygonAreaInPixel(right, x, y);
  };
  CompareBitmapToBitmap(single, AreaBitmap(size, leftArea), "triangle_area",
                        PixelmatchIdentityParams());
  CompareBitmapToBitmap(both, AreaBitmap(size, combinedArea), "two_triangle_area",
                        PixelmatchIdentityParams());
}

TEST(PolygonCoverageTest, WindingAndParityResolveBeforeRounding) {
  const Polygon outer = {{-2, -1}, {10.75f, -1}, {10.75f, 6.875f}, {-2, 6.875f}};
  const Polygon hole = {{0.375f, 1.125f}, {7.75f, 2.625f}, {3.125f, 5.75f}};
  auto reversed = hole;
  std::reverse(reversed.begin(), reversed.end());
  const auto filled = Rasterize(std::array{outer, hole}, FillRule::Winding);
  const auto cut = Rasterize(std::array{outer, reversed}, FillRule::Winding);
  CompareBitmapToBitmap(cut, Rasterize(std::array{hole, outer}, FillRule::EvenOdd),
                        "winding_and_parity", PixelmatchIdentityParams());
  CompareBitmapToBitmap(filled, Rasterize(std::array{outer, outer}, FillRule::Winding),
                        "double_winding", PixelmatchIdentityParams());
  const auto outside = [&](int x, int y) { return PolygonAreaInPixel(outer, x, y); };
  const auto difference = [&](int x, int y) {
    return outside(x, y) - PolygonAreaInPixel(hole, x, y);
  };
  CompareBitmapToBitmap(filled, AreaBitmap(Vector2i(12, 8), outside), "clipped_fill",
                        PixelmatchIdentityParams());
  CompareBitmapToBitmap(cut, AreaBitmap(Vector2i(12, 8), difference), "clipped_hole",
                        PixelmatchIdentityParams());
}

TEST(PolygonCoverageTest, CrossingInsideOneRowCoversBothLobes) {
  const Polygon bow = {{1, 2.125f}, {11, 2.875f}, {1, 2.875f}, {11, 2.125f}};
  const Polygon upper = {{1, 2.125f}, {11, 2.125f}, {6, 2.5f}};
  const Polygon lower = {{1, 2.875f}, {11, 2.875f}, {6, 2.5f}};
  const auto area = [&](int x, int y) {
    return PolygonAreaInPixel(upper, x, y) + PolygonAreaInPixel(lower, x, y);
  };
  for (const auto rule : {FillRule::Winding, FillRule::EvenOdd}) {
    const auto mask = Rasterize(std::array{bow}, rule);
    CompareBitmapToBitmap(mask, Rasterize(std::array{upper, lower}, rule),
                          rule == FillRule::Winding ? "crossed_winding" : "crossed_parity",
                          PixelmatchIdentityParams());
    CompareBitmapToBitmap(mask, AreaBitmap(Vector2i(12, 8), area),
                          rule == FillRule::Winding ? "area_winding" : "area_parity",
                          PixelmatchIdentityParams());
  }
}

TEST(PolygonCoverageTest, MarkerStemAndBarUseTheirGeometricCoverage) {
  // Noto Sans Regular's T in the top text marker at 20 device pixels per em.
  const Polygon glyph = {{238.96f, 42.5f}, {237.16f, 42.5f}, {237.16f, 29.8f}, {232.7f, 29.8f},
                         {232.7f, 28.22f}, {243.4f, 28.22f}, {243.4f, 29.8f},  {238.96f, 29.8f}};
  const Vector2i size(250, 50);
  const auto area = [&](int x, int y) { return PolygonAreaInPixel(glyph, x, y); };
  CompareBitmapToBitmap(Rasterize(std::array{glyph}, FillRule::Winding, size),
                        AreaBitmap(size, area), "marker_stem_and_bar", PixelmatchIdentityParams());
}

TEST(PolygonCoverageTest, ManyCoincidentContoursResolveBeforeRounding) {
  const Polygon band = {{1, 3.125f}, {10, 3.125f}, {10, 3.875f}, {1, 3.875f}};
  std::vector<Polygon> copies(512, band);
  const auto single = Rasterize(std::array{band}, FillRule::Winding);
  const auto empty = CoverageBitmap(Vector2i(12, 8), [](int, int) { return 0; });
  CompareBitmapToBitmap(Rasterize(copies, FillRule::Winding), single, "dense_winding",
                        PixelmatchIdentityParams());
  CompareBitmapToBitmap(Rasterize(copies, FillRule::EvenOdd), empty, "dense_even",
                        PixelmatchIdentityParams());
  copies.push_back(band);
  CompareBitmapToBitmap(Rasterize(copies, FillRule::EvenOdd), single, "dense_odd",
                        PixelmatchIdentityParams());
}

TEST(PolygonCoverageTest, OpenDiagonalLineEnclosesNoArea) {
  const Polygon line = {{-1.25f, 1.0625f}, {13.75f, 7.875f}};
  const Vector2i size(12, 8);
  const auto empty = CoverageBitmap(size, [](int, int) { return 0; });
  for (const auto rule : {FillRule::Winding, FillRule::EvenOdd}) {
    CompareBitmapToBitmap(Rasterize(std::array{line}, rule, size, /*close=*/false), empty,
                          rule == FillRule::Winding ? "open_line_winding" : "open_line_parity",
                          PixelmatchIdentityParams());
  }
}

}  // namespace
}  // namespace donner::svg
