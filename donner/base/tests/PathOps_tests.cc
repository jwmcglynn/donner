#include "donner/base/PathOps.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/BezierUtils.h"
#include "donner/base/tests/BaseTestUtils.h"

namespace donner {
namespace {

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Optional;

Path RectPath(double x, double y, double width, double height) {
  return PathBuilder().addRect(Box2d::FromXYWH(x, y, width, height)).build();
}

Path CirclePath(Vector2d center, double radius) {
  return PathBuilder().addCircle(center, radius).build();
}

Path CircleDonutPath(Vector2d center, double outerRadius, double innerRadius) {
  return PathBuilder().addCircle(center, outerRadius).addCircle(center, innerRadius).build();
}

Path NonZeroRectDonutPath() {
  return PathBuilder()
      .addRect(Box2d::FromXYWH(0, 0, 100, 100))
      .moveTo({25, 25})
      .lineTo({25, 75})
      .lineTo({75, 75})
      .lineTo({75, 25})
      .closePath()
      .build();
}

PathBooleanInput Input(Path path) {
  return PathBooleanInput{.path = std::move(path)};
}

PathBooleanResult Boolean(PathBooleanOp op, std::initializer_list<PathBooleanInput> inputs) {
  const std::vector<PathBooleanInput> inputVector(inputs);
  return ApplyPathBoolean(op, inputVector);
}

std::string PathData(const PathBooleanResult& result) {
  if (result.paths.empty()) {
    return "";
  }
  return std::string(result.paths.front().toSVGPathData());
}

std::string Diagnostics(const PathBooleanResult& result) {
  std::string diagnostics;
  for (std::string_view diagnostic : result.diagnostics) {
    if (!diagnostics.empty()) {
      diagnostics += "; ";
    }
    diagnostics += diagnostic;
  }
  return diagnostics;
}

std::size_t CommandCount(const Path& path, Path::Verb verb) {
  std::size_t count = 0;
  for (const Path::Command& command : path.commands()) {
    if (command.verb == verb) {
      ++count;
    }
  }
  return count;
}

MATCHER_P(HasCommandVerb, expectedVerb, "") {
  return testing::ExplainMatchResult(
      testing::Contains(testing::Field("verb", &Path::Command::verb, testing::Eq(expectedVerb))),
      arg.commands(), result_listener);
}

MATCHER_P2(CommandCountIs, expectedVerb, expectedCount, "") {
  *result_listener << "path data: " << arg.toSVGPathData();
  return testing::ExplainMatchResult(testing::Eq(expectedCount), CommandCount(arg, expectedVerb),
                                     result_listener);
}

MATCHER_P(IsInside, point, "") {
  *result_listener << "path data: " << arg.toSVGPathData();
  return arg.isInside(point);
}

MATCHER_P(IsOutside, point, "") {
  *result_listener << "path data: " << arg.toSVGPathData();
  return !arg.isInside(point);
}

Path QuadraticCapPath() {
  return PathBuilder()
      .moveTo({0, 0})
      .quadTo({50, 50}, {100, 0})
      .lineTo({100, 80})
      .lineTo({0, 80})
      .closePath()
      .build();
}

Path CubicCapPath() {
  return PathBuilder()
      .moveTo({0, 0})
      .curveTo({25, 70}, {75, 70}, {100, 0})
      .lineTo({100, 90})
      .lineTo({0, 90})
      .closePath()
      .build();
}

Path ReversedCubicCapPath() {
  return PathBuilder()
      .moveTo({0, 90})
      .lineTo({100, 90})
      .lineTo({100, 0})
      .curveTo({75, 70}, {25, 70}, {0, 0})
      .closePath()
      .build();
}

Path RegionBelowLineBoundary() {
  return PathBuilder()
      .moveTo({0, 50})
      .lineTo({100, 50})
      .lineTo({100, 100})
      .lineTo({0, 100})
      .closePath()
      .build();
}

Path RegionBelowLinePrefixBoundary() {
  return PathBuilder()
      .moveTo({0, 50})
      .lineTo({75, 50})
      .lineTo({75, 100})
      .lineTo({0, 100})
      .closePath()
      .build();
}

Path RegionAboveReversedLineContainedBoundary() {
  return PathBuilder()
      .moveTo({75, 50})
      .lineTo({25, 50})
      .lineTo({25, 0})
      .lineTo({75, 0})
      .closePath()
      .build();
}

Path RegionAboveReversedLineSuffixBoundary() {
  return PathBuilder()
      .moveTo({100, 50})
      .lineTo({25, 50})
      .lineTo({25, 0})
      .lineTo({100, 0})
      .closePath()
      .build();
}

Path RegionAboveStraightQuadraticBoundary() {
  return PathBuilder()
      .moveTo({0, 50})
      .quadTo({50, 50}, {100, 50})
      .lineTo({100, 0})
      .lineTo({0, 0})
      .closePath()
      .build();
}

Path RegionAboveStraightQuadraticSuffixBoundary() {
  return PathBuilder()
      .moveTo({25, 50})
      .quadTo({62.5, 50}, {100, 50})
      .lineTo({100, 0})
      .lineTo({25, 0})
      .closePath()
      .build();
}

Path RegionAboveStraightCubicBoundary() {
  return PathBuilder()
      .moveTo({0, 50})
      .curveTo({25, 50}, {75, 50}, {100, 50})
      .lineTo({100, 0})
      .lineTo({0, 0})
      .closePath()
      .build();
}

Path RegionAboveStraightCubicSuffixBoundary() {
  return PathBuilder()
      .moveTo({25, 50})
      .curveTo({43.75, 50}, {81.25, 50}, {100, 50})
      .lineTo({100, 0})
      .lineTo({25, 0})
      .closePath()
      .build();
}

Path FuzzerDegenerateCurveSearchLhsPath() {
  constexpr double kPoint = -19.215686274509807;
  constexpr double kNearPoint1 = -19.20042725261311;
  constexpr double kNearPoint2 = -19.191271839475093;
  return PathBuilder()
      .moveTo({kPoint, kPoint})
      .quadTo({kPoint, kPoint}, {kPoint, kNearPoint1})
      .curveTo({kPoint, kPoint}, {kPoint, kPoint}, {kPoint, kPoint})
      .quadTo({kPoint, kPoint}, {kPoint, kPoint})
      .quadTo({kPoint, kPoint}, {kPoint, kNearPoint2})
      .quadTo({kPoint, kPoint}, {kPoint, kPoint})
      .quadTo({kPoint, kPoint}, {kPoint, kPoint})
      .quadTo({kPoint, kPoint}, {kPoint, kPoint})
      .quadTo({kPoint, kPoint}, {kPoint, kPoint})
      .closePath()
      .build();
}

Path FuzzerDegenerateCurveSearchRhsPath() {
  constexpr double kPoint = -19.215686274509807;
  return PathBuilder()
      .moveTo({kPoint, kPoint})
      .quadTo({kPoint, kPoint}, {kPoint, kPoint})
      .closePath()
      .build();
}

Path FuzzerCubicDifferenceSearchLhsPath() {
  constexpr double kLow = -96.07843137254902;
  constexpr double kHigh = 96.078431372549;
  constexpr double kNearX = -96.06317235065232;
  constexpr double kNearY = 96.85969329365986;
  return PathBuilder()
      .moveTo({kLow, kLow})
      .curveTo({kLow, kLow}, {kLow, kLow}, {kLow, kLow})
      .curveTo({kLow, kLow}, {kLow, kNearY}, {kHigh, kLow})
      .curveTo({kLow, kLow}, {kLow, kLow}, {kLow, kLow})
      .curveTo({kLow, kLow}, {kLow, kLow}, {kLow, kLow})
      .curveTo({kLow, kLow}, {kLow, kLow}, {kLow, kLow})
      .curveTo({kLow, kLow}, {kLow, kLow}, {kNearX, kLow})
      .closePath()
      .build();
}

Path FuzzerCubicDifferenceSearchRhsPath() {
  constexpr double kLow = -96.07843137254902;
  constexpr double kNearY = -95.96246280613413;
  return PathBuilder()
      .moveTo({kLow, kLow})
      .curveTo({kLow, kNearY}, {kLow, kLow}, {kLow, kLow})
      .closePath()
      .build();
}

std::array<Vector2d, 3> ExtractQuadraticSpan(const std::array<Vector2d, 3>& points, double t0,
                                             double t1) {
  const auto firstSplit = SplitQuadratic(points[0], points[1], points[2], t1);
  if (t0 <= 0.0) {
    return firstSplit.first;
  }

  const double relativeT = t0 / t1;
  const auto secondSplit =
      SplitQuadratic(firstSplit.first[0], firstSplit.first[1], firstSplit.first[2], relativeT);
  return secondSplit.second;
}

std::array<Vector2d, 4> ExtractCubicSpan(const std::array<Vector2d, 4>& points, double t0,
                                         double t1) {
  const auto firstSplit = SplitCubic(points[0], points[1], points[2], points[3], t1);
  if (t0 <= 0.0) {
    return firstSplit.first;
  }

  const double relativeT = t0 / t1;
  const auto secondSplit = SplitCubic(firstSplit.first[0], firstSplit.first[1], firstSplit.first[2],
                                      firstSplit.first[3], relativeT);
  return secondSplit.second;
}

Path RegionBelowQuadraticArch() {
  return PathBuilder()
      .moveTo({0, 50})
      .quadTo({50, 0}, {100, 50})
      .lineTo({100, 100})
      .lineTo({0, 100})
      .closePath()
      .build();
}

Path RegionAboveQuadraticArch() {
  return PathBuilder()
      .moveTo({0, 30})
      .quadTo({60, 100}, {100, 30})
      .lineTo({100, 0})
      .lineTo({0, 0})
      .closePath()
      .build();
}

Path RegionAboveSharedQuadraticArch() {
  return PathBuilder()
      .moveTo({0, 50})
      .quadTo({50, 0}, {100, 50})
      .lineTo({100, 0})
      .lineTo({0, 0})
      .closePath()
      .build();
}

Path RegionAbovePartialQuadraticArch() {
  const std::array<Vector2d, 3> shared =
      ExtractQuadraticSpan({Vector2d(0, 50), Vector2d(50, 0), Vector2d(100, 50)}, 0.25, 0.75);
  return PathBuilder()
      .moveTo(shared[0])
      .quadTo(shared[1], shared[2])
      .lineTo({shared[2].x, 0})
      .lineTo({shared[0].x, 0})
      .closePath()
      .build();
}

Path RegionBelowQuadraticPrefixArch() {
  const std::array<Vector2d, 3> shared =
      ExtractQuadraticSpan({Vector2d(0, 50), Vector2d(50, 0), Vector2d(100, 50)}, 0.0, 0.75);
  return PathBuilder()
      .moveTo(shared[0])
      .quadTo(shared[1], shared[2])
      .lineTo({shared[2].x, 100})
      .lineTo({shared[0].x, 100})
      .closePath()
      .build();
}

Path RegionAboveQuadraticSuffixArch() {
  const std::array<Vector2d, 3> shared =
      ExtractQuadraticSpan({Vector2d(0, 50), Vector2d(50, 0), Vector2d(100, 50)}, 0.25, 1.0);
  return PathBuilder()
      .moveTo(shared[0])
      .quadTo(shared[1], shared[2])
      .lineTo({shared[2].x, 0})
      .lineTo({shared[0].x, 0})
      .closePath()
      .build();
}

Path RegionAboveReversedQuadraticSuffixArch() {
  const std::array<Vector2d, 3> shared =
      ExtractQuadraticSpan({Vector2d(0, 50), Vector2d(50, 0), Vector2d(100, 50)}, 0.25, 1.0);
  return PathBuilder()
      .moveTo(shared[2])
      .quadTo(shared[1], shared[0])
      .lineTo({shared[0].x, 0})
      .lineTo({shared[2].x, 0})
      .closePath()
      .build();
}

Path RegionBelowCubicArch() {
  return PathBuilder()
      .moveTo({0, 50})
      .curveTo({25, 0}, {75, 0}, {100, 50})
      .lineTo({100, 100})
      .lineTo({0, 100})
      .closePath()
      .build();
}

Path RegionAbovePartialCubicArch() {
  const std::array<Vector2d, 4> shared = ExtractCubicSpan(
      {Vector2d(0, 50), Vector2d(25, 0), Vector2d(75, 0), Vector2d(100, 50)}, 0.25, 0.75);
  return PathBuilder()
      .moveTo(shared[0])
      .curveTo(shared[1], shared[2], shared[3])
      .lineTo({shared[3].x, 0})
      .lineTo({shared[0].x, 0})
      .closePath()
      .build();
}

Path RegionBelowCubicPrefixArch() {
  const std::array<Vector2d, 4> shared = ExtractCubicSpan(
      {Vector2d(0, 50), Vector2d(25, 0), Vector2d(75, 0), Vector2d(100, 50)}, 0.0, 0.75);
  return PathBuilder()
      .moveTo(shared[0])
      .curveTo(shared[1], shared[2], shared[3])
      .lineTo({shared[3].x, 100})
      .lineTo({shared[0].x, 100})
      .closePath()
      .build();
}

Path RegionAboveCubicSuffixArch() {
  const std::array<Vector2d, 4> shared = ExtractCubicSpan(
      {Vector2d(0, 50), Vector2d(25, 0), Vector2d(75, 0), Vector2d(100, 50)}, 0.25, 1.0);
  return PathBuilder()
      .moveTo(shared[0])
      .curveTo(shared[1], shared[2], shared[3])
      .lineTo({shared[3].x, 0})
      .lineTo({shared[0].x, 0})
      .closePath()
      .build();
}

Path RegionAboveReversedCubicSuffixArch() {
  const std::array<Vector2d, 4> shared = ExtractCubicSpan(
      {Vector2d(0, 50), Vector2d(25, 0), Vector2d(75, 0), Vector2d(100, 50)}, 0.25, 1.0);
  return PathBuilder()
      .moveTo(shared[3])
      .curveTo(shared[2], shared[1], shared[0])
      .lineTo({shared[0].x, 0})
      .lineTo({shared[3].x, 0})
      .closePath()
      .build();
}

Path RegionAboveCubicArch() {
  return PathBuilder()
      .moveTo({0, 30})
      .curveTo({25, 100}, {75, 100}, {100, 30})
      .lineTo({100, 0})
      .lineTo({0, 0})
      .closePath()
      .build();
}

Path RegionAboveSharedCubicArch() {
  return PathBuilder()
      .moveTo({0, 50})
      .curveTo({25, 0}, {75, 0}, {100, 50})
      .lineTo({100, 0})
      .lineTo({0, 0})
      .closePath()
      .build();
}

}  // namespace

TEST(PathOpsTest, IntersectsOverlappingRectangles) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(RectPath(10, 10, 40, 40)), Input(RectPath(30, 25, 40, 20))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  EXPECT_EQ(PathData(result), "M 30 25 L 50 25 L 50 45 L 30 45 Z");
}

TEST(PathOpsTest, UnionsDisjointRectanglesAsCompoundPath) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(RectPath(10, 10, 20, 20)), Input(RectPath(50, 50, 20, 20))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  EXPECT_EQ(PathData(result),
            "M 10 10 L 30 10 L 30 30 L 10 30 Z M 50 50 L 70 50 L 70 70 L 50 70 Z");
}

TEST(PathOpsTest, DifferenceKeepsFirstInputMinusLaterInputs) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RectPath(10, 10, 40, 40)), Input(RectPath(30, 25, 40, 20))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(20, 20)));
  EXPECT_THAT(path, IsOutside(Vector2d(35, 30)));
  EXPECT_THAT(path, IsOutside(Vector2d(60, 30)));
}

TEST(PathOpsTest, DifferenceCreatesHoleForNestedContour) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RectPath(0, 0, 100, 100)), Input(RectPath(25, 25, 50, 50))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(10, 10)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
}

TEST(PathOpsTest, UnionPreservesNonZeroCompoundPathHole) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(NonZeroRectDonutPath()), Input(RectPath(150, 0, 20, 20))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(10, 10)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(160, 10)));
}

TEST(PathOpsTest, DifferencePreservesNonOverlappingNonZeroCompoundPathLobes) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(NonZeroRectDonutPath()), Input(RectPath(75, -10, 50, 120))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(10, 10)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(90, 10)));
}

TEST(PathOpsTest, DifferenceCreatesCurvedHoleForNestedContour) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(CirclePath({50, 50}, 40)), Input(CirclePath({50, 50}, 15))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_EQ(result.paths.size(), 1u);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 2u));
  EXPECT_THAT(path, CommandCountIs(Path::Verb::ClosePath, 2u));
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(5, 50)));
}

TEST(PathOpsTest, IntersectOfNestedCirclesKeepsInnerCircle) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(CirclePath({50, 50}, 40)), Input(CirclePath({50, 50}, 15))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_EQ(result.paths.size(), 1u);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 1u));
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(5, 50)));
}

TEST(PathOpsTest, UnionOfNestedCirclesKeepsOuterCircle) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(CirclePath({50, 50}, 40)), Input(CirclePath({50, 50}, 15))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_EQ(result.paths.size(), 1u);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 1u));
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(5, 50)));
}

TEST(PathOpsTest, LowIntersectionCapAllowsNestedCircleContainment) {
  PathBooleanOptions options;
  options.maxIntersections = 64;
  const std::array<PathBooleanInput, 2> inputs = {
      Input(CirclePath({50, 50}, 40)),
      Input(CirclePath({50, 50}, 15)),
  };

  const PathBooleanResult unionResult = ApplyPathBoolean(PathBooleanOp::Union, inputs, options);
  ASSERT_EQ(unionResult.status, PathBooleanStatus::Ok) << Diagnostics(unionResult);
  ASSERT_EQ(unionResult.paths.size(), 1u);
  EXPECT_THAT(unionResult.paths.front(), IsInside(Vector2d(50, 50)));
  EXPECT_THAT(unionResult.paths.front(), IsOutside(Vector2d(5, 50)));

  const PathBooleanResult intersectResult =
      ApplyPathBoolean(PathBooleanOp::Intersect, inputs, options);
  ASSERT_EQ(intersectResult.status, PathBooleanStatus::Ok) << Diagnostics(intersectResult);
  ASSERT_EQ(intersectResult.paths.size(), 1u);
  EXPECT_THAT(intersectResult.paths.front(), IsInside(Vector2d(50, 50)));
  EXPECT_THAT(intersectResult.paths.front(), IsOutside(Vector2d(50, 25)));
}

TEST(PathOpsTest, XorOfNestedCirclesCreatesCurvedRing) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Xor, {Input(CirclePath({50, 50}, 40)), Input(CirclePath({50, 50}, 15))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_EQ(result.paths.size(), 1u);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 2u));
  EXPECT_THAT(path, CommandCountIs(Path::Verb::ClosePath, 2u));
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(5, 50)));
}

TEST(PathOpsTest, DifferenceOfCircleCoveredByLargerCircleIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(CirclePath({50, 50}, 15)), Input(CirclePath({50, 50}, 40))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, IntersectRespectsEvenOddInputFillRule) {
  const Path donut = PathBuilder()
                         .addRect(Box2d::FromXYWH(0, 0, 100, 100))
                         .addRect(Box2d::FromXYWH(25, 25, 50, 50))
                         .build();
  PathBooleanInput donutInput = Input(donut);
  donutInput.fillRule = FillRule::EvenOdd;

  const std::array<PathBooleanInput, 2> inputs = {
      donutInput,
      Input(RectPath(40, 40, 10, 10)),
  };
  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Intersect, inputs);

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, IntersectRespectsEvenOddCurvedInputHole) {
  PathBooleanInput donutInput = Input(CircleDonutPath({50, 50}, 40, 15));
  donutInput.fillRule = FillRule::EvenOdd;

  const std::array<PathBooleanInput, 2> inputs = {
      donutInput,
      Input(CirclePath({50, 50}, 5)),
  };
  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Intersect, inputs);

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, IntersectKeepsCurvedDonutRingOutsideHole) {
  PathBooleanInput donutInput = Input(CircleDonutPath({50, 50}, 40, 15));
  donutInput.fillRule = FillRule::EvenOdd;

  const std::array<PathBooleanInput, 2> inputs = {
      donutInput,
      Input(RectPath(45, 20, 10, 20)),
  };
  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Intersect, inputs);

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 10)));
}

TEST(PathOpsTest, XorExcludesOverlap) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Xor, {Input(RectPath(10, 10, 40, 40)), Input(RectPath(30, 25, 40, 20))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(20, 20)));
  EXPECT_THAT(path, IsOutside(Vector2d(35, 30)));
  EXPECT_THAT(path, IsInside(Vector2d(60, 30)));
}

TEST(PathOpsTest, EmptyIntersectionReportsEmptyWithoutOutput) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(RectPath(10, 10, 20, 20)), Input(RectPath(50, 50, 20, 20))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, PointTouchingIntersectionIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(RectPath(0, 0, 10, 10)), Input(RectPath(10, 10, 10, 10))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, SharedEdgeIntersectionIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(RectPath(0, 0, 10, 10)), Input(RectPath(10, 0, 10, 10))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, SharedEdgeUnionProducesSingleExteriorContour) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(RectPath(0, 0, 10, 10)), Input(RectPath(10, 0, 10, 10))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  ASSERT_EQ(result.paths.size(), 1u);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 1u));
  EXPECT_THAT(path, CommandCountIs(Path::Verb::ClosePath, 1u));
  EXPECT_THAT(path, IsInside(Vector2d(5, 5)));
  EXPECT_THAT(path, IsInside(Vector2d(15, 5)));
  EXPECT_THAT(path, IsOutside(Vector2d(25, 5)));
}

TEST(PathOpsTest, IntersectOfLineAndStraightQuadraticSharedBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowLineBoundary()), Input(RegionAboveStraightQuadraticBoundary())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsLineAndStraightQuadraticSharedBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowLineBoundary()), Input(RegionAboveStraightQuadraticBoundary())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 75)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 25)));
}

TEST(PathOpsTest, IntersectOfLineAndStraightCubicSharedBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowLineBoundary()), Input(RegionAboveStraightCubicBoundary())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsLineAndStraightCubicSharedBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowLineBoundary()), Input(RegionAboveStraightCubicBoundary())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 75)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 25)));
}

TEST(PathOpsTest, IntersectOfPartiallySharedLineAndStraightQuadraticBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(RegionBelowLinePrefixBoundary()),
                                         Input(RegionAboveStraightQuadraticSuffixBoundary())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsPartiallySharedLineAndStraightQuadraticBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference, {Input(RegionBelowLinePrefixBoundary()),
                                          Input(RegionAboveStraightQuadraticSuffixBoundary())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 75)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(90, 75)));
}

TEST(PathOpsTest, IntersectOfPartiallySharedLineAndStraightCubicBoundaryIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect,
      {Input(RegionBelowLinePrefixBoundary()), Input(RegionAboveStraightCubicSuffixBoundary())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsPartiallySharedLineAndStraightCubicBoundarySide) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Difference,
      {Input(RegionBelowLinePrefixBoundary()), Input(RegionAboveStraightCubicSuffixBoundary())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 75)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(90, 75)));
}

TEST(PathOpsTest, IntersectOfOppositeDirectionContainedLineBoundaryIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect,
      {Input(RegionBelowLineBoundary()), Input(RegionAboveReversedLineContainedBoundary())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsOppositeDirectionContainedLineBoundarySide) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Difference,
      {Input(RegionBelowLineBoundary()), Input(RegionAboveReversedLineContainedBoundary())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 75)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 25)));
}

TEST(PathOpsTest, IntersectOfOppositeDirectionOverlappingLineBoundaryIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect,
      {Input(RegionBelowLinePrefixBoundary()), Input(RegionAboveReversedLineSuffixBoundary())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsOppositeDirectionOverlappingLineBoundarySide) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Difference,
      {Input(RegionBelowLinePrefixBoundary()), Input(RegionAboveReversedLineSuffixBoundary())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 75)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(90, 75)));
}

TEST(PathOpsTest, TransformedInputsParticipateInOutputCoordinates) {
  PathBooleanInput translated = Input(RectPath(0, 0, 20, 20));
  translated.outputFromPath = Transform2d::Translate({20, 15});
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(RectPath(10, 10, 40, 40)), translated});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  EXPECT_EQ(PathData(result), "M 20 15 L 40 15 L 40 35 L 20 35 Z");
}

TEST(PathOpsTest, RotatedAndScaledInputParticipatesInOutputCoordinates) {
  PathBooleanInput transformed = Input(RectPath(0, 0, 10, 10));
  transformed.outputFromPath = Transform2d::Scale({2, 1}) * Transform2d::Rotate(M_PI / 2.0);
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(RectPath(-20, 0, 20, 20)), transformed});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(-10, 5)));
  EXPECT_THAT(path, IsOutside(Vector2d(5, 5)));
}

TEST(PathOpsTest, TransformedCircleInputParticipatesInCurveIntersection) {
  PathBooleanInput translated = Input(CirclePath({0, 0}, 25));
  translated.outputFromPath = Transform2d::Translate({60, 50});
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(CirclePath({40, 50}, 25)), translated});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(25, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(75, 50)));
}

TEST(PathOpsTest, ScaledCircleInputParticipatesInContainment) {
  PathBooleanInput scaled = Input(CirclePath({0, 0}, 10));
  scaled.outputFromPath = Transform2d::Scale({1.5, 1.5}) * Transform2d::Translate({50, 50});
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference, {Input(CirclePath({50, 50}, 40)), scaled});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(5, 50)));
}

TEST(PathOpsTest, ReflectedInputParticipatesInOutputCoordinates) {
  PathBooleanInput reflected = Input(RectPath(0, 0, 10, 10));
  reflected.outputFromPath = Transform2d::Scale({-1, 1}) * Transform2d::Translate({20, 0});
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(RectPath(15, 0, 20, 10)), reflected});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(17, 5)));
  EXPECT_THAT(path, IsOutside(Vector2d(12, 5)));
  EXPECT_THAT(path, IsOutside(Vector2d(22, 5)));
}

TEST(PathOpsTest, SkewedInputParticipatesInOutputCoordinates) {
  PathBooleanInput skewed = Input(RectPath(0, 0, 20, 20));
  skewed.outputFromPath = Transform2d::SkewX(M_PI / 4.0);
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(RectPath(15, 5, 20, 10)), skewed});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(25, 10)));
  EXPECT_THAT(path, IsOutside(Vector2d(10, 10)));
  EXPECT_THAT(path, IsOutside(Vector2d(38, 10)));
}

TEST(PathOpsTest, RetainedCurvesStayBezierSegments) {
  const Path circle = PathBuilder().addCircle({20, 20}, 10).build();
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Union, {Input(circle), Input(RectPath(50, 50, 10, 10))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  EXPECT_THAT(result.paths.front(), HasCommandVerb(Path::Verb::CurveTo));
}

TEST(PathOpsTest, IntersectOverlappingCirclesProducesCurvedLens) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(CirclePath({40, 50}, 25)), Input(CirclePath({60, 50}, 25))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(25, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(75, 50)));
}

TEST(PathOpsTest, UnionOfOverlappingCirclesCoversBothLobes) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(CirclePath({40, 50}, 25)), Input(CirclePath({60, 50}, 25))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(25, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(75, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(5, 50)));
}

TEST(PathOpsTest, DifferenceOfOverlappingCirclesRemovesLens) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(CirclePath({40, 50}, 25)), Input(CirclePath({60, 50}, 25))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(25, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(75, 50)));
}

TEST(PathOpsTest, XorOfOverlappingCirclesExcludesLens) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Xor, {Input(CirclePath({40, 50}, 25)), Input(CirclePath({60, 50}, 25))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(25, 50)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(75, 50)));
}

TEST(PathOpsTest, TangentCurvedIntersectionIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(CirclePath({0, 0}, 10)), Input(CirclePath({20, 0}, 10))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DisjointCurvedIntersectionIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(CirclePath({0, 0}, 10)), Input(CirclePath({40, 0}, 10))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, UnionOfDuplicateCurvedContoursKeepsSingleContour) {
  const Path circle = CirclePath({20, 20}, 10);
  const PathBooleanResult result = Boolean(PathBooleanOp::Union, {Input(circle), Input(circle)});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_EQ(result.paths.size(), 1u);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 1u));
  EXPECT_THAT(path, CommandCountIs(Path::Verb::ClosePath, 1u));
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(20, 20)));
  EXPECT_THAT(path, IsOutside(Vector2d(40, 20)));
}

TEST(PathOpsTest, IntersectOfDuplicateCurvedContoursKeepsOriginalRegion) {
  const Path circle = CirclePath({20, 20}, 10);
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(circle), Input(circle)});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_EQ(result.paths.size(), 1u);
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 1u));
  EXPECT_THAT(path, CommandCountIs(Path::Verb::ClosePath, 1u));
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(20, 20)));
  EXPECT_THAT(path, IsOutside(Vector2d(40, 20)));
}

// The result for equal inputs is the first input, with the same vertices.
TEST(PathOpsTest, DuplicateInputsKeepTheirVerticesAfterClosePath) {
  const auto closed = [] {
    return PathBuilder().moveTo({50, 50}).lineTo({150, 50}).lineTo({150, 150}).closePath();
  };
  const Path implicitMoveTo = closed().lineTo({50, 150}).build();
  const Path explicitMoveTo = closed().moveTo({50, 50}).lineTo({50, 150}).build();
  const Path repeatedClose = closed().closePath().build();
  const Transform2d outputFromPath = Transform2d::Translate({10, 20});
  const auto moved = [&](const Path& path) {
    return PathBooleanInput{.path = path, .outputFromPath = outputFromPath};
  };

  for (const PathBooleanOp op : {PathBooleanOp::Union, PathBooleanOp::Intersect}) {
    for (const auto& [first, second] :
         {std::pair(implicitMoveTo, implicitMoveTo), std::pair(implicitMoveTo, explicitMoveTo),
          std::pair(explicitMoveTo, implicitMoveTo), std::pair(repeatedClose, repeatedClose)}) {
      SCOPED_TRACE(first.toSVGPathData());
      const PathBooleanResult result = Boolean(op, {moved(first), moved(second)});
      EXPECT_THAT(result.status, Eq(PathBooleanStatus::Ok)) << Diagnostics(result);
      EXPECT_THAT(result.paths, ElementsAre(first.transformed(outputFromPath)));
    }
  }
}

TEST(PathOpsTest, DifferenceOfDuplicateCurvedContoursIsEmpty) {
  const Path circle = CirclePath({20, 20}, 10);
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference, {Input(circle), Input(circle)});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, XorOfDuplicateCurvedContoursIsEmpty) {
  const Path circle = CirclePath({20, 20}, 10);
  const PathBooleanResult result = Boolean(PathBooleanOp::Xor, {Input(circle), Input(circle)});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, UnionOfOppositeDirectionCurvedContoursKeepsSingleRegion) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Union, {Input(CubicCapPath()), Input(ReversedCubicCapPath())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, -10)));
}

TEST(PathOpsTest, DifferenceOfOppositeDirectionCurvedContoursIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference, {Input(CubicCapPath()), Input(ReversedCubicCapPath())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, IntersectOfSharedQuadraticBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowQuadraticArch()), Input(RegionAboveSharedQuadraticArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, UnionOfSharedQuadraticBoundaryCoversBothSides) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Union,
              {Input(RegionBelowQuadraticArch()), Input(RegionAboveSharedQuadraticArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 10)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, -10)));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 110)));
}

TEST(PathOpsTest, DifferenceRetainsSharedQuadraticBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowQuadraticArch()), Input(RegionAboveSharedQuadraticArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::QuadTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 10)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectOfSharedCubicBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowCubicArch()), Input(RegionAboveSharedCubicArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsSharedCubicBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowCubicArch()), Input(RegionAboveSharedCubicArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 5)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectOfPartialSharedQuadraticBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowQuadraticArch()), Input(RegionAbovePartialQuadraticArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsPartialSharedQuadraticBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowQuadraticArch()), Input(RegionAbovePartialQuadraticArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::QuadTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 10)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectOfOverlappingPartialSharedQuadraticBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowQuadraticPrefixArch()), Input(RegionAboveQuadraticSuffixArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsOverlappingPartialSharedQuadraticBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowQuadraticPrefixArch()), Input(RegionAboveQuadraticSuffixArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::QuadTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 10)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectOfOppositeDirectionOverlappingPartialSharedQuadraticBoundaryIsEmpty) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect,
      {Input(RegionBelowQuadraticPrefixArch()), Input(RegionAboveReversedQuadraticSuffixArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsOppositeDirectionOverlappingPartialSharedQuadraticBoundarySide) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Difference,
      {Input(RegionBelowQuadraticPrefixArch()), Input(RegionAboveReversedQuadraticSuffixArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::QuadTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 10)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectOfPartialSharedCubicBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowCubicArch()), Input(RegionAbovePartialCubicArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsPartialSharedCubicBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowCubicArch()), Input(RegionAbovePartialCubicArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 5)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectOfOverlappingPartialSharedCubicBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowCubicPrefixArch()), Input(RegionAboveCubicSuffixArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsOverlappingPartialSharedCubicBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowCubicPrefixArch()), Input(RegionAboveCubicSuffixArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 5)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectOfOppositeDirectionOverlappingPartialSharedCubicBoundaryIsEmpty) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowCubicPrefixArch()), Input(RegionAboveReversedCubicSuffixArch())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DifferenceRetainsOppositeDirectionOverlappingPartialSharedCubicBoundarySide) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Difference,
              {Input(RegionBelowCubicPrefixArch()), Input(RegionAboveReversedCubicSuffixArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(path, IsOutside(Vector2d(50, 5)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 70)));
}

TEST(PathOpsTest, IntersectRetainsQuadraticBoundarySpan) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(QuadraticCapPath()), Input(RectPath(25, -10, 50, 100))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  EXPECT_THAT(result.paths.front(), HasCommandVerb(Path::Verb::QuadTo));
  EXPECT_THAT(result.paths.front(), IsInside(Vector2d(50, 40)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(10, 40)));
}

TEST(PathOpsTest, IntersectRetainsCubicBoundarySpan) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(CubicCapPath()), Input(RectPath(25, -10, 50, 110))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  EXPECT_THAT(result.paths.front(), HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(result.paths.front(), IsInside(Vector2d(50, 70)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(10, 50)));
}

TEST(PathOpsTest, IntersectSplitsInteriorQuadraticQuadraticCrossings) {
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowQuadraticArch()), Input(RegionAboveQuadraticArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  EXPECT_THAT(result.paths.front(), HasCommandVerb(Path::Verb::QuadTo));
  EXPECT_THAT(result.paths.front(), IsInside(Vector2d(50, 50)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(50, 20)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(50, 80)));
}

TEST(PathOpsTest, IntersectSplitsInteriorQuadraticCubicCrossings) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(RegionBelowQuadraticArch()), Input(RegionAboveCubicArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  EXPECT_THAT(result.paths.front(), HasCommandVerb(Path::Verb::QuadTo));
  EXPECT_THAT(result.paths.front(), HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(result.paths.front(), IsInside(Vector2d(50, 50)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(50, 20)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(50, 90)));
}

TEST(PathOpsTest, IntersectSplitsInteriorCubicCubicCrossings) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(RegionBelowCubicArch()), Input(RegionAboveCubicArch())});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  EXPECT_THAT(result.paths.front(), HasCommandVerb(Path::Verb::CurveTo));
  EXPECT_THAT(result.paths.front(), IsInside(Vector2d(50, 50)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(50, 10)));
  EXPECT_THAT(result.paths.front(), IsOutside(Vector2d(50, 90)));
}

TEST(PathOpsTest, MultiInputDifferenceSubtractsEveryLaterInput) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Difference, {Input(RectPath(0, 0, 100, 30)), Input(RectPath(20, 0, 20, 30)),
                                  Input(RectPath(60, 0, 20, 30))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(10, 15)));
  EXPECT_THAT(path, IsOutside(Vector2d(30, 15)));
  EXPECT_THAT(path, IsInside(Vector2d(50, 15)));
  EXPECT_THAT(path, IsOutside(Vector2d(70, 15)));
  EXPECT_THAT(path, IsInside(Vector2d(90, 15)));
}

TEST(PathOpsTest, MultiInputIntersectionRequiresEveryInput) {
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(RectPath(0, 0, 40, 40)), Input(RectPath(20, 0, 40, 40)),
                                 Input(RectPath(10, 10, 40, 40))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok);
  EXPECT_EQ(PathData(result), "M 20 10 L 40 10 L 40 40 L 20 40 Z");
}

TEST(PathOpsTest, RequiresAtLeastTwoInputs) {
  const std::array<PathBooleanInput, 1> inputs = {
      Input(RectPath(0, 0, 20, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs);

  EXPECT_EQ(result.status, PathBooleanStatus::InvalidInput);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, OpenContoursAreClosedAtMoveToAndPathEnd) {
  const Path openTriangles = PathBuilder()
                                 .moveTo({0, 0})
                                 .lineTo({20, 0})
                                 .lineTo({0, 20})
                                 .moveTo({40, 0})
                                 .lineTo({60, 0})
                                 .lineTo({40, 20})
                                 .build();

  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect, {Input(openTriangles), Input(RectPath(-10, -10, 100, 100))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(Diagnostics(result), HasSubstr("dropping"));
}

TEST(PathOpsTest, MoveOnlyContoursDoNotEmitSegments) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .moveTo({10, 10})
                        .lineTo({30, 10})
                        .lineTo({10, 30})
                        .moveTo({80, 80})
                        .closePath()
                        .build();

  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(path), Input(RectPath(0, 0, 40, 40))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(Diagnostics(result), HasSubstr("dropping"));
}

TEST(PathOpsTest, RejectsMoveOnlyInputContours) {
  const Path moveOnly = PathBuilder().moveTo({0, 0}).moveTo({10, 10}).closePath().build();
  const std::array<PathBooleanInput, 2> inputs = {
      Input(moveOnly),
      Input(RectPath(0, 0, 20, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs);

  EXPECT_EQ(result.status, PathBooleanStatus::InvalidInput);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, RespectsOutputCommandCap) {
  PathBooleanOptions options;
  options.maxOutputCommands = 2;
  const std::array<PathBooleanInput, 2> inputs = {
      Input(RectPath(10, 10, 20, 20)),
      Input(RectPath(50, 50, 20, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs, options);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, RespectsInputCurveCap) {
  PathBooleanOptions options;
  options.maxCurveCount = 3;
  const std::array<PathBooleanInput, 2> inputs = {
      Input(RectPath(0, 0, 20, 20)),
      Input(RectPath(30, 0, 20, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs, options);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, RespectsIntersectionCap) {
  PathBooleanOptions options;
  options.maxIntersections = 0;
  const std::array<PathBooleanInput, 2> inputs = {
      Input(RectPath(0, 0, 20, 20)),
      Input(RectPath(10, 10, 20, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs, options);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, FuzzerTimeoutDegenerateCurveSearchReturnsTooComplex) {
  PathBooleanOptions options;
  options.maxCurveCount = 64;
  options.maxIntersections = 256;
  options.maxOutputCommands = 512;
  const Transform2d outputFromPath = Transform2d::Rotate(0.25);
  const std::array<PathBooleanInput, 2> inputs = {
      PathBooleanInput{
          .path = FuzzerDegenerateCurveSearchLhsPath(),
          .fillRule = FillRule::EvenOdd,
          .outputFromPath = outputFromPath,
      },
      PathBooleanInput{
          .path = FuzzerDegenerateCurveSearchRhsPath(),
          .fillRule = FillRule::EvenOdd,
          .outputFromPath = outputFromPath,
      },
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Xor, inputs, options);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, FuzzerTimeoutCubicDifferenceReturnsTooComplex) {
  PathBooleanOptions options;
  options.maxCurveCount = 64;
  options.maxIntersections = 256;
  options.maxOutputCommands = 512;
  const std::array<PathBooleanInput, 2> inputs = {
      PathBooleanInput{
          .path = FuzzerCubicDifferenceSearchLhsPath(),
          .fillRule = FillRule::EvenOdd,
      },
      PathBooleanInput{
          .path = FuzzerCubicDifferenceSearchRhsPath(),
          .fillRule = FillRule::EvenOdd,
      },
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Difference, inputs, options);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, RejectsNonFiniteInputCoordinates) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const Path invalidPath = PathBuilder().moveTo({0, 0}).lineTo({nan, 10}).closePath().build();
  const std::array<PathBooleanInput, 2> inputs = {
      Input(invalidPath),
      Input(RectPath(0, 0, 20, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs);

  EXPECT_EQ(result.status, PathBooleanStatus::InvalidInput);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, RejectsNonFiniteCurveCoordinates) {
  const double inf = std::numeric_limits<double>::infinity();
  const Path invalidQuadratic =
      PathBuilder().moveTo({0, 0}).quadTo({10, inf}, {20, 0}).closePath().build();
  const std::array<PathBooleanInput, 2> quadraticInputs = {
      Input(invalidQuadratic),
      Input(RectPath(0, 0, 20, 20)),
  };
  const PathBooleanResult quadraticResult = ApplyPathBoolean(PathBooleanOp::Union, quadraticInputs);
  EXPECT_EQ(quadraticResult.status, PathBooleanStatus::InvalidInput);
  EXPECT_THAT(quadraticResult.paths, IsEmpty());
  EXPECT_THAT(quadraticResult.diagnostics, Not(IsEmpty()));

  const Path invalidCubic =
      PathBuilder().moveTo({0, 0}).curveTo({10, 0}, {15, 10}, {inf, 20}).closePath().build();
  const std::array<PathBooleanInput, 2> cubicInputs = {
      Input(invalidCubic),
      Input(RectPath(0, 0, 20, 20)),
  };
  const PathBooleanResult cubicResult = ApplyPathBoolean(PathBooleanOp::Union, cubicInputs);
  EXPECT_EQ(cubicResult.status, PathBooleanStatus::InvalidInput);
  EXPECT_THAT(cubicResult.paths, IsEmpty());
  EXPECT_THAT(cubicResult.diagnostics, Not(IsEmpty()));
}

TEST(PathOpsTest, InvalidGeometricToleranceUsesDefaultTolerance) {
  for (double invalidTolerance : {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
                                  std::numeric_limits<double>::infinity()}) {
    PathBooleanOptions options;
    options.geometricTolerance = invalidTolerance;
    const std::array<PathBooleanInput, 2> inputs = {
        Input(RectPath(0, 0, 20, 20)),
        Input(RectPath(10, 10, 20, 20)),
    };

    const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Intersect, inputs, options);

    ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
    EXPECT_EQ(PathData(result), "M 10 10 L 20 10 L 20 20 L 10 20 Z");
  }
}

TEST(PathOpsTest, DeterministicCommandOrder) {
  const std::array<PathBooleanInput, 2> inputs = {
      Input(RectPath(10, 10, 40, 40)),
      Input(RectPath(30, 25, 40, 20)),
  };

  const PathBooleanResult first = ApplyPathBoolean(PathBooleanOp::Intersect, inputs);
  const PathBooleanResult second = ApplyPathBoolean(PathBooleanOp::Intersect, inputs);

  ASSERT_EQ(first.status, PathBooleanStatus::Ok);
  ASSERT_EQ(second.status, PathBooleanStatus::Ok);
  EXPECT_EQ(PathData(first), PathData(second));
}

TEST(PathOpsTest, DeterministicCurvedCommandOrder) {
  const std::array<PathBooleanInput, 2> inputs = {
      Input(CirclePath({40, 50}, 25)),
      Input(CirclePath({60, 50}, 25)),
  };

  const PathBooleanResult first = ApplyPathBoolean(PathBooleanOp::Union, inputs);
  const PathBooleanResult second = ApplyPathBoolean(PathBooleanOp::Union, inputs);

  ASSERT_EQ(first.status, PathBooleanStatus::Ok);
  ASSERT_EQ(second.status, PathBooleanStatus::Ok);
  EXPECT_EQ(PathData(first), PathData(second));
}

TEST(PathOpsTest, DuplicateInputShortcutRespectsOutputCommandCap) {
  // The duplicate-input shortcut returns the shared path directly, but must
  // still honor the output command cap.
  PathBooleanOptions options;
  options.maxOutputCommands = 2;
  const std::array<PathBooleanInput, 2> inputs = {
      Input(RectPath(10, 10, 40, 40)),
      Input(RectPath(10, 10, 40, 40)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs, options);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(Diagnostics(result), HasSubstr("maxOutputCommands"));
}

TEST(PathOpsTest, XorOfThreeDuplicateInputsKeepsRegion) {
  // Xor over an odd number of identical regions covers each point an odd
  // number of times, so the region itself survives.
  const std::array<PathBooleanInput, 3> inputs = {
      Input(RectPath(10, 10, 40, 40)),
      Input(RectPath(10, 10, 40, 40)),
      Input(RectPath(10, 10, 40, 40)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Xor, inputs);

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  EXPECT_EQ(PathData(result), "M 10 10 L 50 10 L 50 50 L 10 50 Z");
}

TEST(PathOpsTest, UnionWithClosedLoopCubicCrossingRect) {
  // A single cubic segment that starts and ends at the same point (a closed
  // loop with a zero-length chord) participates in winding classification.
  Path teardrop =
      PathBuilder().moveTo({0, 0}).curveTo({-30, -60}, {30, -60}, {0, 0}).closePath().build();

  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(std::move(teardrop)), Input(RectPath(-50, -10, 100, 20))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(0, -30)));  // Loop interior above the rect.
  EXPECT_THAT(path, IsInside(Vector2d(0, 0)));    // Rect interior.
  EXPECT_THAT(path, IsOutside(Vector2d(20, -30)));
  EXPECT_THAT(path, IsOutside(Vector2d(0, -50)));
}

TEST(PathOpsTest, UnionDropsDisjointSingleSegmentLoopContour) {
  // Characterization: a contour made of exactly one closed segment (start and
  // end quantize to the same point) is currently skipped by output tracing, so
  // a disjoint union keeps only the other input.
  Path teardrop =
      PathBuilder().moveTo({0, 0}).curveTo({-30, -60}, {30, -60}, {0, 0}).closePath().build();

  const PathBooleanResult result =
      Boolean(PathBooleanOp::Union, {Input(std::move(teardrop)), Input(RectPath(100, 0, 50, 50))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, CommandCountIs(Path::Verb::MoveTo, 1u));
  EXPECT_THAT(path, IsInside(Vector2d(125, 25)));
  EXPECT_THAT(path, IsOutside(Vector2d(0, -30)));
}

TEST(PathOpsTest, IntersectOfOppositeDirectionContainedBoundaryContainedInputFirstIsEmpty) {
  // Same coincident-contained boundary as the container-first test, but with
  // the short contained segment appearing first in segment order.
  const PathBooleanResult result = Boolean(
      PathBooleanOp::Intersect,
      {Input(RegionAboveReversedLineContainedBoundary()), Input(RegionBelowLineBoundary())});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, UnionIgnoresZeroLengthSegmentFromDuplicateVertex) {
  // A duplicated vertex produces a zero-length line segment. It cannot carry
  // an intersection parameterization or a boundary orientation, so it must be
  // ignored without corrupting the union of the two rects.
  Path dupVertexRect = PathBuilder()
                           .moveTo({0, 0})
                           .lineTo({0, 0})
                           .lineTo({100, 0})
                           .lineTo({100, 100})
                           .lineTo({0, 100})
                           .closePath()
                           .build();

  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(std::move(dupVertexRect)), Input(RectPath(0, -50, 50, 50))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(25, -25)));
  EXPECT_THAT(path, IsOutside(Vector2d(75, -25)));
  EXPECT_THAT(path, IsOutside(Vector2d(-10, 50)));
}

TEST(PathOpsTest, UnionIgnoresZeroLengthSegmentAgainstCurve) {
  // The zero-length segment's bounding box also overlaps curve segments; the
  // line-curve intersection must reject the degenerate line gracefully.
  Path dupVertexRect = PathBuilder()
                           .moveTo({0, 0})
                           .lineTo({0, 0})
                           .lineTo({100, 0})
                           .lineTo({100, 100})
                           .lineTo({0, 100})
                           .closePath()
                           .build();

  const PathBooleanResult result = Boolean(
      PathBooleanOp::Union, {Input(std::move(dupVertexRect)), Input(CirclePath({-20, -20}, 30))});

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  ASSERT_THAT(result.paths, Not(IsEmpty()));
  const Path& path = result.paths.front();
  EXPECT_THAT(path, IsInside(Vector2d(50, 50)));
  EXPECT_THAT(path, IsInside(Vector2d(-40, -20)));
  EXPECT_THAT(path, IsOutside(Vector2d(-45, 20)));
}

TEST(PathOpsTest, IntersectEmptyWhenQuadraticNeverCrossesRectEdgeLine) {
  // The rect's top edge sits 5e-7 below the arch apex: close enough that the
  // segment bounding boxes overlap, but the edge's infinite line never crosses
  // the quadratic (negative discriminant). No intersections, empty result.
  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect,
              {Input(RegionBelowQuadraticArch()), Input(RectPath(40, 10, 20, 14.9999995))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(Diagnostics(result), HasSubstr("after classifying"));
}

TEST(PathOpsTest, HugeOutputCommandCapDoesNotOverflowTraceBudget) {
  // A maximal output command cap must not overflow the contour search budget
  // computation; the operation behaves exactly like the default.
  PathBooleanOptions options;
  options.maxOutputCommands = std::numeric_limits<std::size_t>::max();
  const std::array<PathBooleanInput, 2> inputs = {
      Input(RectPath(10, 10, 40, 40)),
      Input(RectPath(30, 25, 40, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Intersect, inputs, options);

  ASSERT_EQ(result.status, PathBooleanStatus::Ok) << Diagnostics(result);
  EXPECT_EQ(PathData(result), "M 30 25 L 50 25 L 50 45 L 30 45 Z");
}

TEST(PathOpsTest, IntersectOfCollinearBoundariesSeparatedBeyondToleranceIsEmpty) {
  // Two slivers with collinear diagonal boundaries separated by ~1.27e-6 in
  // parameter space: the boxes overlap within tolerance, but the collinear
  // spans do not, so no intersections are recorded and the result is empty.
  Path sliverA = PathBuilder()
                     .moveTo({0, 0})
                     .lineTo({0.7, 0.7})
                     .lineTo({0.7, 1.5})
                     .lineTo({0, 0.8})
                     .closePath()
                     .build();
  Path sliverB = PathBuilder()
                     .moveTo({0.7000009, 0.7000009})
                     .lineTo({1.4, 1.4})
                     .lineTo({1.4, 2.2})
                     .lineTo({0.7000009, 1.5000009})
                     .closePath()
                     .build();

  const PathBooleanResult result =
      Boolean(PathBooleanOp::Intersect, {Input(std::move(sliverA)), Input(std::move(sliverB))});

  EXPECT_EQ(result.status, PathBooleanStatus::EmptyResult) << Diagnostics(result);
  EXPECT_THAT(result.paths, IsEmpty());
}

TEST(PathOpsTest, DisjointMultiContourPairClassificationRespectsAggregateWorkBudget) {
  // Build two paths with many disjoint rectangular contours. Total segment count stays well below
  // maxCurveCount (100000), and there are zero intersections, so without an aggregate pair
  // classification budget this would perform quadratic bounding-box and winding scans before ever
  // reaching maxOutputCommands.
  auto makeDisjointGrid = [](int count, double yOffset) {
    PathBuilder builder;
    for (int i = 0; i < count; ++i) {
      builder.addRect(Box2d::FromXYWH(static_cast<double>(i) * 4.0, yOffset, 2.0, 2.0));
    }
    return builder.build();
  };

  // 750 disjoint rectangles per input = 6000 segments total (< maxCurveCount), ~18M segment pairs.
  const std::array<PathBooleanInput, 2> inputs = {
      Input(makeDisjointGrid(750, 0.0)),
      Input(makeDisjointGrid(750, 100.0)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(result.diagnostics, Not(IsEmpty()));
  EXPECT_THAT(Diagnostics(result), HasSubstr("maxPairClassificationWork"));
}

TEST(PathOpsTest, EdgeClassificationRespectsAggregatePairClassificationBudget) {
  // Small inputs pass the segment-pair count check (28 pairs for two rects), then exceed a
  // tight maxPairClassificationWork cap during edge-winding classification and fail closed.
  PathBooleanOptions options;
  options.maxPairClassificationWork = 40;
  const std::array<PathBooleanInput, 2> inputs = {
      Input(RectPath(0, 0, 20, 20)),
      Input(RectPath(10, 10, 20, 20)),
  };

  const PathBooleanResult result = ApplyPathBoolean(PathBooleanOp::Union, inputs, options);

  EXPECT_EQ(result.status, PathBooleanStatus::TooComplex);
  EXPECT_THAT(result.paths, IsEmpty());
  EXPECT_THAT(Diagnostics(result), HasSubstr("maxPairClassificationWork"));
}

TEST(PathOpsTest, FilledPathIntersectsRectRejectsDisjointMultiContourWithinBudget) {
  PathBuilder builder;
  for (int i = 0; i < 750; ++i) {
    builder.addRect(Box2d::FromXYWH(static_cast<double>(i) * 4.0, 0.0, 2.0, 2.0));
  }
  const Path disjointGrid = builder.build();

  // Rect placed inside the overall bounding box of the grid but between contours.
  const Box2d betweenContours = Box2d::FromXYWH(2.5, 0.25, 1.0, 1.5);
  EXPECT_FALSE(
      FilledPathIntersectsRect(disjointGrid, FillRule::NonZero, Transform2d(), betweenContours));
}

TEST(PathOpsTest, FilledPathIntersectsRectPreservesHitAcrossManyDisjointContours) {
  // 750 distant rectangular contours (3000+ segments, >4M segment pairs if fed to ApplyPathBoolean)
  // plus a thin horizontal bar crossing the marquee rectangle with no path endpoint inside the
  // marquee and no marquee corner inside the bar.
  PathBuilder builder;
  for (int i = 0; i < 750; ++i) {
    builder.addRect(Box2d::FromXYWH(static_cast<double>(i) * 4.0, 100.0, 2.0, 2.0));
  }
  builder.addRect(Box2d::FromXYWH(0.0, 4.0, 100.0, 2.0));
  const Path pathWithCrossingBar = builder.build();

  const Box2d marquee = Box2d::FromXYWH(40.0, 0.0, 20.0, 10.0);
  EXPECT_TRUE(
      FilledPathIntersectsRect(pathWithCrossingBar, FillRule::NonZero, Transform2d(), marquee));

  // Same setup with a narrow cubic arch crossing into the marquee while all path endpoints and all
  // four marquee corners remain outside each other.
  PathBuilder curvedBuilder;
  for (int i = 0; i < 750; ++i) {
    curvedBuilder.addRect(Box2d::FromXYWH(static_cast<double>(i) * 4.0, 100.0, 2.0, 2.0));
  }
  curvedBuilder.moveTo({45.0, 20.0}).curveTo({47.0, -2.0}, {53.0, -2.0}, {55.0, 20.0}).closePath();
  const Path pathWithCrossingCurve = curvedBuilder.build();

  EXPECT_TRUE(
      FilledPathIntersectsRect(pathWithCrossingCurve, FillRule::NonZero, Transform2d(), marquee));
}

TEST(PathOpsTest, FilledPathIntersectsRectRespectsEvenOddCancellation) {
  // Two identical overlapping rectangles cancel completely under FillRule::EvenOdd, so a marquee
  // crossed by their canceled boundary must not report a filled intersection.
  const Path canceledBar = PathBuilder()
                               .addRect(Box2d::FromXYWH(-10.0, 4.0, 30.0, 2.0))
                               .addRect(Box2d::FromXYWH(-10.0, 4.0, 30.0, 2.0))
                               .build();
  const Box2d marquee = Box2d::FromXYWH(0.0, 0.0, 10.0, 10.0);

  EXPECT_FALSE(FilledPathIntersectsRect(canceledBar, FillRule::EvenOdd, Transform2d(), marquee));
  EXPECT_TRUE(FilledPathIntersectsRect(canceledBar, FillRule::NonZero, Transform2d(), marquee));
}

/// Matches the \ref FilledArea of a path that is not too complex.
auto FilledAreaIs(auto boundsMatcher) {
  return AllOf(Field("bounds", &FilledArea::bounds, boundsMatcher),
               Field("tooComplex", &FilledArea::tooComplex, false));
}

TEST(PathOpsTest, FindFilledAreaIgnoresCanceledContours) {
  const Path path = PathBuilder()
                        .addRect(Box2d::FromXYWH(10, 10, 10, 10))
                        .addRect(Box2d::FromXYWH(100, 100, 10, 10))
                        .addRect(Box2d::FromXYWH(100, 100, 10, 10))
                        .build();
  const Box2d all = Box2d::FromXYWH(0, 0, 200, 200);

  EXPECT_THAT(FindFilledArea(path, FillRule::EvenOdd, Transform2d(), all),
              FilledAreaIs(Optional(Box2d::FromXYWH(10, 10, 10, 10))));
  EXPECT_THAT(FindFilledArea(path, FillRule::NonZero, Transform2d(), all),
              FilledAreaIs(Optional(Box2d::FromXYWH(10, 10, 100, 100))));
  EXPECT_THAT(
      FindFilledArea(path, FillRule::EvenOdd, Transform2d(), Box2d::FromXYWH(90, 90, 50, 50)),
      FilledAreaIs(Eq(std::nullopt)));
}

/// A canceled contour stays canceled right next to a filled one.
TEST(PathOpsTest, FindFilledAreaIgnoresCanceledContourNextToFill) {
  const Path path = PathBuilder()
                        .addRect(Box2d::FromXYWH(0, 0, 10, 10))
                        .addRect(Box2d::FromXYWH(10.1, -40, 5, 90))
                        .addRect(Box2d::FromXYWH(10.1, -40, 5, 90))
                        .build();

  EXPECT_THAT(
      FindFilledArea(path, FillRule::EvenOdd, Transform2d(), Box2d::FromXYWH(-100, -100, 200, 200)),
      FilledAreaIs(Optional(Box2d::FromXYWH(0, 0, 10, 10))));
}

/// The curve has a cusp at its midpoint, where it has no direction.
TEST(PathOpsTest, FindFilledAreaIncludesCurveWithCusp) {
  const Path path =
      PathBuilder().moveTo({0, 0}).curveTo({100, 100}, {0, 100}, {100, 0}).closePath().build();

  EXPECT_THAT(
      FindFilledArea(path, FillRule::NonZero, Transform2d(), Box2d::FromXYWH(-1, -1, 102, 102)),
      FilledAreaIs(Optional(BoxEq(Vector2Near(0, 0), Vector2Near(100, 75)))));
}

TEST(PathOpsTest, FindFilledAreaIsLimitedToRect) {
  const Path path = PathBuilder().addRect(Box2d::FromXYWH(0, 0, 10, 10)).build();
  const Transform2d targetFromPath = Transform2d::Scale({2.0, 2.0});

  EXPECT_THAT(
      FindFilledArea(path, FillRule::NonZero, targetFromPath, Box2d::FromXYWH(15, 5, 20, 5)),
      FilledAreaIs(Optional(Box2d::FromXYWH(15, 5, 5, 5))));
  EXPECT_THAT(FindFilledArea(path, FillRule::NonZero, targetFromPath, Box2d::FromXYWH(5, 5, 5, 5)),
              FilledAreaIs(Optional(Box2d::FromXYWH(5, 5, 5, 5))))
      << "A rectangle wholly inside the fill";
  EXPECT_THAT(FindFilledArea(path, FillRule::NonZero, targetFromPath, Box2d::FromXYWH(21, 0, 5, 5)),
              FilledAreaIs(Eq(std::nullopt)));
}

TEST(PathOpsTest, SampledEdgeHasFillLooksAtOneSideOfTheBorder) {
  const Path path = PathBuilder().addRect(Box2d::FromXYWH(0, 0, 10, 10)).build();
  const auto hasFill = [&](const Box2d& rect, RectSide side) {
    return SampledEdgeHasFill(path, FillRule::NonZero, Transform2d::Scale({2.0, 2.0}), rect, side);
  };

  const Box2d around = Box2d::FromXYWH(-1, -1, 30, 30);
  EXPECT_TRUE(hasFill(around, RectSide::Inside));
  EXPECT_FALSE(hasFill(around, RectSide::Outside));

  const Box2d across = Box2d::FromXYWH(-1, 5, 5, 30);
  EXPECT_TRUE(hasFill(across, RectSide::Inside));
  EXPECT_TRUE(hasFill(across, RectSide::Outside));

  const Box2d within = Box2d::FromXYWH(5, 5, 5, 5);
  EXPECT_TRUE(hasFill(within, RectSide::Inside));
  EXPECT_TRUE(hasFill(within, RectSide::Outside));

  const Box2d apart = Box2d::FromXYWH(30, 0, 5, 5);
  EXPECT_FALSE(hasFill(apart, RectSide::Inside));
  EXPECT_TRUE(hasFill(apart, RectSide::Outside));
}

/// Open contours are closed for filling, so a line has no area but an open triangle does.
TEST(PathOpsTest, SampledEdgeHasFillClosesContours) {
  const Path line = PathBuilder().moveTo({10, 10}).lineTo({50, 30}).build();
  const Path triangle = PathBuilder().moveTo({10, 10}).lineTo({50, 30}).lineTo({10, 30}).build();
  const Box2d around = Box2d::FromXYWH(0, 0, 100, 100);
  const Box2d apart = Box2d::FromXYWH(60, 60, 10, 10);

  EXPECT_FALSE(
      SampledEdgeHasFill(line, FillRule::NonZero, Transform2d(), around, RectSide::Inside));
  EXPECT_FALSE(
      SampledEdgeHasFill(line, FillRule::NonZero, Transform2d(), apart, RectSide::Outside));
  EXPECT_TRUE(
      SampledEdgeHasFill(triangle, FillRule::NonZero, Transform2d(), around, RectSide::Inside));
  EXPECT_TRUE(
      SampledEdgeHasFill(triangle, FillRule::NonZero, Transform2d(), apart, RectSide::Outside));
}

/// A line has no area, also if rounding puts its middle on one side of it.
TEST(PathOpsTest, SampledEdgeHasFillIgnoresLinesWithDecimalCoordinates) {
  for (int i = 0; i < 1000; ++i) {
    const Vector2d start((i * 37 % 1000) / 10.0, (i * 91 % 1000) / 10.0);
    const Vector2d end((i * 53 % 1000) / 10.0, (i * 17 % 1000) / 10.0 + 0.1);
    const Path line = PathBuilder().moveTo(start).lineTo(end).build();
    // The middle of the rectangle is the middle of the line.
    const Box2d around = line.bounds().inflatedBy(1.0);

    EXPECT_FALSE(
        SampledEdgeHasFill(line, FillRule::NonZero, Transform2d(), around, RectSide::Inside))
        << start << " to " << end;
  }
}

TEST(PathOpsTest, SampledEdgeHasFillIgnoresCanceledContours) {
  const Path path = PathBuilder()
                        .addRect(Box2d::FromXYWH(0, 0, 10, 10))
                        .addRect(Box2d::FromXYWH(0, 0, 10, 10))
                        .build();
  const Box2d around = Box2d::FromXYWH(-1, -1, 30, 30);

  EXPECT_FALSE(
      SampledEdgeHasFill(path, FillRule::EvenOdd, Transform2d(), around, RectSide::Inside));
  EXPECT_TRUE(SampledEdgeHasFill(path, FillRule::NonZero, Transform2d(), around, RectSide::Inside));
}

/// Pins up to which size \ref FindFilledArea is exact, because callers fall back to the whole path
/// beyond it. `SVGSVGElement` documents these numbers. Each size is a test of its own, because the
/// time grows with the square of it.
class FindFilledAreaComplexityLimitTest : public testing::Test {
protected:
  static bool IsTooComplex(const Path& path) {
    return FindFilledArea(path, FillRule::EvenOdd, Transform2d(), path.bounds().inflatedBy(1.0))
        .tooComplex;
  }

  static Path CanceledSquares(int count) {
    PathBuilder builder;
    for (int i = 0; i < count; ++i) {
      builder.addRect(Box2d::FromXYWH(i * 4.0, 0, 2, 2)).addRect(Box2d::FromXYWH(i * 4.0, 0, 2, 2));
    }
    return builder.build();
  }

  static Path CanceledCircles(int count) {
    PathBuilder builder;
    for (int i = 0; i < count; ++i) {
      builder.addCircle({i * 4.0, 0}, 1).addCircle({i * 4.0, 0}, 1);
    }
    return builder.build();
  }
};

TEST_F(FindFilledAreaComplexityLimitTest, OnlySegmentsNearTheRectangleCount) {
  EXPECT_FALSE(FindFilledArea(CanceledSquares(1000), FillRule::EvenOdd, Transform2d(),
                              Box2d::FromXYWH(100, 0, 50, 2))
                   .tooComplex);
}

TEST_F(FindFilledAreaComplexityLimitTest, Accepts800Lines) {
  EXPECT_FALSE(IsTooComplex(CanceledSquares(100)));
}

TEST_F(FindFilledAreaComplexityLimitTest, Refuses960Lines) {
  EXPECT_TRUE(IsTooComplex(CanceledSquares(120)));
}

TEST_F(FindFilledAreaComplexityLimitTest, Accepts400Curves) {
  EXPECT_FALSE(IsTooComplex(CanceledCircles(50)));
}

TEST_F(FindFilledAreaComplexityLimitTest, Refuses520Curves) {
  EXPECT_TRUE(IsTooComplex(CanceledCircles(65)));
}

/// A diagonal line whose bounds contain a small rectangle is not compared with other segments
/// unless it crosses the rectangle.
TEST(PathOpsTest, FindFilledAreaIgnoresDiagonalLinesThatMissRect) {
  PathBuilder builder;
  for (int i = 0; i < 1500; ++i) {
    const double x = 2.0 * i;
    builder.moveTo({x, 0}).lineTo({x + 1, 0}).lineTo({x + 3001, 3000}).lineTo({x + 3000, 3000});
    builder.closePath();
  }
  const Path hatch = builder.build();

  // At y = 1500, the bars fill x from 1500 + 2i to 1501 + 2i.
  EXPECT_THAT(FindFilledArea(hatch, FillRule::NonZero, Transform2d(),
                             Box2d::FromXYWH(3001.4, 1500, 0.1, 0.1)),
              FilledAreaIs(Eq(std::nullopt)));
  EXPECT_THAT(
      FindFilledArea(hatch, FillRule::NonZero, Transform2d(),
                     Box2d::FromXYWH(3000.5, 1500, 1, 0.1)),
      FilledAreaIs(Optional(BoxEq(Vector2Near(3000.5, 1500), Vector2Near(3001.1, 1500.1)))));
}

}  // namespace donner
