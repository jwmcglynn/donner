#include "donner/svg/renderer/PatternTile.h"

#include <gmock/gmock.h>

#include <cmath>
#include <limits>
#include <optional>

#include "donner/base/tests/BaseTestUtils.h"

namespace donner::svg {
namespace {

using testing::DoubleNear;

TEST(PatternTile, RasterMetricsUsePatternThenTargetComposition) {
  const Transform2d targetFromPattern = Transform2d::SkewX(std::atan(1.0));
  const Transform2d deviceFromTarget = Transform2d::Scale(2.0, 3.0);

  const std::optional<PatternTileRasterMetrics> metrics = ComputePatternTileRasterMetrics(
      Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0), targetFromPattern * deviceFromTarget);

  ASSERT_TRUE(metrics.has_value());
  EXPECT_EQ(metrics->pixelWidth, 4);
  EXPECT_EQ(metrics->pixelHeight, 8);
  EXPECT_THAT(metrics->rasterFromPatternScale,
              Vector2Eq(DoubleNear(4.0, 1e-9), DoubleNear(8.0, 1e-9)));
}

TEST(PatternTile, RasterMetricsPreserveNonSquareDimensions) {
  const std::optional<PatternTileRasterMetrics> metrics =
      ComputePatternTileRasterMetrics(Box2d::FromXYWH(3.0, 4.0, 2.5, 4.0), Transform2d());

  ASSERT_TRUE(metrics.has_value());
  EXPECT_EQ(metrics->pixelWidth, 5);
  EXPECT_EQ(metrics->pixelHeight, 8);
  EXPECT_THAT(metrics->rasterFromPatternScale,
              Vector2Eq(DoubleNear(2.0, 1e-9), DoubleNear(2.0, 1e-9)));
}

TEST(PatternTile, TargetFromRasterPreservesTranslatedPatternPlacement) {
  const Transform2d targetFromPattern = Transform2d::SkewX(std::atan(1.0)) *
                                        Transform2d::Scale(2.0) * Transform2d::Translate(3.0, 5.0);

  const Transform2d targetFromRaster =
      TargetFromPatternRaster(targetFromPattern, Vector2d(4.0, 6.0));

  EXPECT_THAT(targetFromRaster, TransformIs(0.5, 0.0, 1.0 / 3.0, 1.0 / 3.0, 3.0, 5.0));
  EXPECT_THAT(targetFromRaster.transformPosition(Vector2d(8.0, 12.0)),
              Vector2Eq(DoubleNear(11.0, 1e-9), DoubleNear(9.0, 1e-9)));
  EXPECT_THAT(targetFromRaster.inverse().transformPosition(Vector2d(3.0, 5.0)),
              Vector2Eq(DoubleNear(0.0, 1e-9), DoubleNear(0.0, 1e-9)));
}

TEST(PatternTile, TargetFromRasterDividesCoordinatesBeforeAnisotropicTransform) {
  const Transform2d targetFromPattern = Transform2d::Rotate(std::atan(1.0)) *
                                        Transform2d::SkewX(std::atan(0.5)) *
                                        Transform2d::Translate(7.0, 11.0);
  const Vector2d rasterFromPatternScale(3.0, 5.0);
  const Vector2d rasterPosition(12.0, 10.0);

  const Transform2d targetFromRaster =
      TargetFromPatternRaster(targetFromPattern, rasterFromPatternScale);
  const Vector2d expectedTargetPosition =
      targetFromPattern.transformPosition(rasterPosition / rasterFromPatternScale);

  EXPECT_THAT(targetFromRaster.transformPosition(rasterPosition),
              Vector2Eq(DoubleNear(expectedTargetPosition.x, 1e-9),
                        DoubleNear(expectedTargetPosition.y, 1e-9)));
}

TEST(PatternTile, RasterMetricsRejectUnsafeDimensionsAndTransforms) {
  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  constexpr double kMax = std::numeric_limits<double>::max();
  const Transform2d identity;

  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 0.0, 1.0), identity));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, -1.0, 1.0), identity));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, 0.0), identity));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, -1.0), identity));
  EXPECT_FALSE(
      ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, kInfinity, 1.0), identity));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, kNaN, 1.0), identity));
  EXPECT_FALSE(
      ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, kInfinity), identity));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, kNaN), identity));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0),
                                               Transform2d::Scale(0.0, 1.0)));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(
      Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0),
      Transform2d::Scale(std::numeric_limits<double>::denorm_min(), 1.0)));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0),
                                               Transform2d::Scale(kMax, kMax)));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0),
                                               Transform2d::Scale(kMax, 1.0 / kMax)));
  EXPECT_FALSE(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0),
                                               Transform2d::Scale(1.0 / kMax, kMax)));

  Transform2d nonFiniteTransform;
  nonFiniteTransform.data[5] = kInfinity;
  EXPECT_FALSE(
      ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 1.0, 1.0), nonFiniteTransform));
  EXPECT_THAT(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 10.0, 10.0), identity,
                                              Vector2i(0, 10)),
              testing::Eq(std::nullopt));
  EXPECT_THAT(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 10.0, 10.0), identity,
                                              Vector2i(-1, 10)),
              testing::Eq(std::nullopt));
  EXPECT_THAT(ComputePatternTileRasterMetrics(Box2d::FromXYWH(0.0, 0.0, 10.0, 10.0), identity,
                                              Vector2i(10, 0)),
              testing::Eq(std::nullopt));
}

TEST(PatternTile, RasterMetricsAcceptMaximumBoundedAllocation) {
  const std::optional<PatternTileRasterMetrics> metrics = ComputePatternTileRasterMetrics(
      Box2d::FromXYWH(0.0, 0.0, kMaxPatternTileRasterDimension / 2.0,
                      kMaxPatternTileRasterDimension / 2.0),
      Transform2d());

  ASSERT_TRUE(metrics.has_value());
  EXPECT_EQ(metrics->pixelWidth, kMaxPatternTileRasterDimension);
  EXPECT_EQ(metrics->pixelHeight, kMaxPatternTileRasterDimension);
}

// A tile that is large in its own units but small on the device needs only the device's resolution.
TEST(PatternTile, RasterMetricsOfScaledDownLargeTileFollowTheDevice) {
  const std::optional<PatternTileRasterMetrics> metrics = ComputePatternTileRasterMetrics(
      Box2d::FromXYWH(0.0, 0.0, 5000.0, 100.0), Transform2d::Scale(0.01));

  ASSERT_TRUE(metrics.has_value());
  EXPECT_EQ(metrics->pixelWidth, 100);
  EXPECT_EQ(metrics->pixelHeight, 200);
  EXPECT_THAT(metrics->rasterFromPatternScale,
              Vector2Eq(DoubleNear(0.02, 1e-9), DoubleNear(2.0, 1e-9)));
}

TEST(PatternTile, RasterMetricsRefuseALargeTileWithoutARasterSize) {
  constexpr double kLimit = kMaxPatternTileRasterDimension;
  const Box2d tile = Box2d::FromXYWH(0.0, 0.0, kLimit, 10.0);
  EXPECT_FALSE(ComputePatternTileRasterMetrics(tile, Transform2d()));
  EXPECT_TRUE(PatternTileNeedsWindow(tile, Transform2d()));
  EXPECT_FALSE(PatternTileNeedsWindow(tile, Transform2d::Scale(0.5)));
  EXPECT_FALSE(PatternTileNeedsWindow(tile, Transform2d::Scale(0.0)));

  const std::optional<PatternTileRasterMetrics> metrics =
      ComputePatternTileRasterMetrics(tile, Transform2d(), Vector2i(1024, 20));
  ASSERT_TRUE(metrics.has_value());
  EXPECT_EQ(metrics->pixelWidth, 1024);
  EXPECT_EQ(metrics->pixelHeight, 20);
  EXPECT_THAT(metrics->rasterFromPatternScale, Vector2Eq(0.25, 2.0));
}

/// Parameters for a tile of \p size drawn over \p bounds.
PatternTileWindowParams WindowParams(const Vector2d& size, const Box2d& bounds,
                                     const Transform2d& deviceFromPattern = Transform2d()) {
  return PatternTileWindowParams{.tileRect = Box2d::WithSize(size),
                                 .deviceFromPattern = deviceFromPattern,
                                 .paintedBounds = bounds};
}

// The device pixel for soft edges is two raster pixels, and one more is for the sampling filter.
TEST(PatternTile, WindowCoversTheBoundsAtTwiceTheResolution) {
  const auto window = ComputePatternTileWindow(
      WindowParams({100000.0, 100000.0}, Box2d::FromXYWH(10.0, 20.0, 60.0, 50.0)));
  ASSERT_TRUE(window.has_value());
  EXPECT_EQ(window->rasterSize, Vector2i(126, 106));
  EXPECT_THAT(window->rect.topLeft, Vector2Eq(DoubleNear(8.5, 1e-9), DoubleNear(18.5, 1e-9)));
  EXPECT_THAT(window->rect.bottomRight, Vector2Eq(DoubleNear(71.5, 1e-9), DoubleNear(71.5, 1e-9)));
  EXPECT_THAT(window->tileOrigins, testing::ElementsAre(Vector2d(0.0, 0.0)));
}

TEST(PatternTile, WindowNamesEveryTileItTouches) {
  const auto window = ComputePatternTileWindow(
      WindowParams({3000.0, 4000.0}, Box2d::FromXYWH(2990.0, -10.0, 20.0, 20.0)));
  ASSERT_TRUE(window.has_value());
  EXPECT_THAT(window->tileOrigins,
              testing::ElementsAre(Vector2d(0.0, -4000.0), Vector2d(3000.0, -4000.0),
                                   Vector2d(0.0, 0.0), Vector2d(3000.0, 0.0)));
}

TEST(PatternTile, WindowKeepsTheWholeTileOnASmallAxis) {
  const auto window = ComputePatternTileWindow(
      WindowParams({100000.0, 3.0}, Box2d::FromXYWH(0.0, 0.0, 60.0, 600.0)));
  ASSERT_TRUE(window.has_value());
  EXPECT_EQ(window->rasterSize, Vector2i(126, 6));
  EXPECT_THAT(window->rect.topLeft.y, testing::Eq(0.0));
  EXPECT_THAT(window->rect.bottomRight.y, testing::Eq(3.0));
  EXPECT_THAT(window->tileOrigins,
              testing::ElementsAre(Vector2d(-100000.0, 0.0), Vector2d(0.0, 0.0)));
}

// Two views of one pattern share a pixel grid, also where a tile's size is not a whole number of
// pixels.
TEST(PatternTile, WindowsOfTwoViewsShareAPixelGrid) {
  PatternTileWindowParams params =
      WindowParams({30000.3, 7000.7}, Box2d::FromXYWH(0.0, 0.0, 60.0, 60.0),
                   Transform2d::Rotate(0.3) * Transform2d::Scale(1.1));
  const auto first = ComputePatternTileWindow(params);
  params.paintedBounds = Box2d::FromXYWH(31.0, 17.0, 9.0, 5.0);
  const auto second = ComputePatternTileWindow(params);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_LT(second->rasterSize.x, first->rasterSize.x);

  const Vector2d scale = Vector2d(first->rasterSize.x, first->rasterSize.y) / first->rect.size();
  EXPECT_THAT(Vector2d(second->rasterSize.x, second->rasterSize.y) / second->rect.size(),
              Vector2Eq(DoubleNear(scale.x, 1e-9), DoubleNear(scale.y, 1e-9)));
  const Vector2d offset = (second->rect.topLeft - first->rect.topLeft) * scale;
  EXPECT_THAT(offset, Vector2Eq(DoubleNear(std::round(offset.x), 1e-6),
                                DoubleNear(std::round(offset.y), 1e-6)));
}

TEST(PatternTile, WindowStaysWithinItsLimit) {
  PatternTileWindowParams params =
      WindowParams({100000.0, 100000.0}, Box2d::FromXYWH(0.3, 0.3, 9000.0, 60.0));
  const auto window = ComputePatternTileWindow(params);
  ASSERT_TRUE(window.has_value());
  EXPECT_LE(window->rasterSize.x, kMaxPatternTileRasterDimension);
  EXPECT_GT(window->rasterSize.x, kMaxPatternTileRasterDimension * 9 / 10);

  params.maxRasterSize = 120;
  const auto limited = ComputePatternTileWindow(params);
  ASSERT_TRUE(limited.has_value());
  EXPECT_LE(limited->rasterSize.x, 120);
  EXPECT_LE(limited->rasterSize.y, 120);
}

TEST(PatternTile, WindowRefusesTooManyTilesAndUnusableInput) {
  const Box2d bounds = Box2d::FromXYWH(0.0, 0.0, 60.0, 60.0);
  EXPECT_FALSE(ComputePatternTileWindow(
      WindowParams({3000.0, 3000.0}, Box2d::FromXYWH(1.0, 1.0, 14000.0, 14000.0))));
  EXPECT_FALSE(
      ComputePatternTileWindow(WindowParams({3000.0, 3000.0}, bounds, Transform2d::Scale(0.0))));
  EXPECT_FALSE(
      ComputePatternTileWindow(WindowParams({3000.0, 3000.0}, bounds, Transform2d::Scale(1e200))));
  EXPECT_FALSE(ComputePatternTileWindow(WindowParams(
      {3000.0, 3000.0}, Box2d::FromXYWH(0.0, 0.0, std::numeric_limits<double>::infinity(), 1.0))));
}

}  // namespace
}  // namespace donner::svg
