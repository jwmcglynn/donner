#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <optional>
#include <utility>

#include "tiny_skia/Path.h"
#include "tiny_skia/PathBuilder.h"
#include "tiny_skia/Stroke.h"

using ::testing::Optional;

namespace {

/// A circle of four cubics, radius 40 around (50, 50).
tiny_skia::Path CubicCircle() {
  constexpr float kKappa = 0.5522847f;
  constexpr float kCenter = 50.0f;
  constexpr float kRadius = 40.0f;
  constexpr float kHandle = kKappa * kRadius;
  tiny_skia::PathBuilder builder;
  builder.moveTo(kCenter + kRadius, kCenter);
  builder.cubicTo(kCenter + kRadius, kCenter + kHandle, kCenter + kHandle, kCenter + kRadius,
                  kCenter, kCenter + kRadius);
  builder.cubicTo(kCenter - kHandle, kCenter + kRadius, kCenter - kRadius, kCenter + kHandle,
                  kCenter - kRadius, kCenter);
  builder.cubicTo(kCenter - kRadius, kCenter - kHandle, kCenter - kHandle, kCenter - kRadius,
                  kCenter, kCenter - kRadius);
  builder.cubicTo(kCenter + kHandle, kCenter - kRadius, kCenter + kRadius, kCenter - kHandle,
                  kCenter + kRadius, kCenter);
  builder.close();
  return *builder.finish();
}

/// A path whose contour has already measured far enough that float rounding absorbs the length
/// of every measured piece of the small curves that follow: 200 trips along a 20,000-unit line
/// (a distance of 8,000,000, where a float step is 0.5) and then \p curveCount loops 0.5 units
/// tall, each subdivided into pieces about 0.1 long.
tiny_skia::Path AbsorbedCurves(int curveCount) {
  tiny_skia::PathBuilder builder;
  builder.moveTo(0.0f, 0.0f);
  for (int trip = 0; trip < 200; ++trip) {
    builder.lineTo(20000.0f, 0.0f);
    builder.lineTo(0.0f, 0.0f);
  }
  for (int curve = 0; curve < curveCount; ++curve) {
    builder.cubicTo(0.0f, 0.5f, 0.1f, 0.5f, 0.1f, 0.0f);
    builder.cubicTo(0.1f, -0.5f, 0.0f, -0.5f, 0.0f, 0.0f);
  }
  return *builder.finish();
}

/// The `4 4` dash pattern the dash tests use.
tiny_skia::StrokeDash FourFourDash() {
  return *tiny_skia::StrokeDash::create({4.0f, 4.0f}, 0.0f);
}

}  // namespace

TEST(PathTest, StrokeStopsAtTheOutputLimit) {
  // At a resolution scale of 100,000 the stroker emits about 16,000 outline points for this
  // circle. A limit below that stops the expansion and produces no outline.
  const tiny_skia::Path circle = CubicCircle();
  tiny_skia::Stroke stroke;
  stroke.width = 2.0f;

  tiny_skia::StrokeOutputLimit tight{.maxPoints = 4096};
  EXPECT_THAT(circle.stroke(stroke, 100000.0f, &tight), testing::Eq(std::nullopt));
  EXPECT_TRUE(tight.exceeded);

  tiny_skia::StrokeOutputLimit ample{.maxPoints = std::size_t{1} << 20};
  const std::optional<tiny_skia::Path> outline = circle.stroke(stroke, 100000.0f, &ample);
  ASSERT_THAT(outline, Optional(testing::_));
  EXPECT_FALSE(ample.exceeded);
  EXPECT_THAT(outline->points().size(),
              testing::AllOf(testing::Gt(4096u), testing::Le(ample.maxPoints)));

  // Without a limit the stroke is unchanged.
  const std::optional<tiny_skia::Path> unlimited = circle.stroke(stroke, 100000.0f);
  ASSERT_THAT(unlimited, Optional(testing::_));
  EXPECT_THAT(unlimited->points().size(), testing::Eq(outline->points().size()));
}

TEST(PathTest, StrokeOutputLimitHoldsForTheFinishedOutline) {
  // The last contour's caps, its closing join, and the inner side appended when a contour is
  // finished are all emitted after the stroker's last check inside the segment loop. The limit
  // still holds for the outline returned.
  tiny_skia::Stroke roundCaps;
  roundCaps.width = 2.0f;
  roundCaps.lineCap = tiny_skia::LineCap::Round;
  tiny_skia::PathBuilder open;
  open.moveTo(0.0f, 0.0f);
  open.lineTo(10.0f, 0.0f);
  const tiny_skia::Path line = *open.finish();

  tiny_skia::Stroke miterJoins;
  miterJoins.width = 2.0f;
  tiny_skia::PathBuilder closed;
  closed.moveTo(0.0f, 0.0f);
  closed.lineTo(10.0f, 0.0f);
  closed.lineTo(10.0f, 10.0f);
  closed.close();
  const tiny_skia::Path triangle = *closed.finish();

  for (const auto& [path, stroke] : {std::pair{line, roundCaps}, std::pair{triangle, miterJoins}}) {
    const std::optional<tiny_skia::Path> full = path.stroke(stroke, 1.0f);
    ASSERT_THAT(full, Optional(testing::_));
    const std::size_t points = full->points().size();
    tiny_skia::StrokeOutputLimit tight{.maxPoints = points - 1};
    EXPECT_THAT(path.stroke(stroke, 1.0f, &tight), testing::Eq(std::nullopt));
    EXPECT_TRUE(tight.exceeded);
    tiny_skia::StrokeOutputLimit exact{.maxPoints = points};
    EXPECT_THAT(path.stroke(stroke, 1.0f, &exact), Optional(testing::_));
    EXPECT_FALSE(exact.exceeded);
    EXPECT_EQ(exact.emittedPoints, points);
  }

  tiny_skia::StrokeOutputLimit tiny{.maxPoints = 4};
  EXPECT_THAT(line.stroke(roundCaps, 1.0f, &tiny), testing::Eq(std::nullopt));
  EXPECT_TRUE(tiny.exceeded);
}

TEST(PathTest, DashStopsAtTheStepLimit) {
  // Measuring a dashed curve subdivides it to the device tolerance, so the steps it takes grow
  // with the resolution scale. A limit below what the measurement takes stops it and produces no
  // dashed path; a limit at it changes nothing.
  const tiny_skia::Path circle = CubicCircle();
  const tiny_skia::StrokeDash dash = FourFourDash();
  tiny_skia::StrokeOutputLimit coarse;
  ASSERT_THAT(circle.dash(dash, 1.0f, &coarse), Optional(testing::_));
  tiny_skia::StrokeOutputLimit ample;
  const std::optional<tiny_skia::Path> dashed = circle.dash(dash, 10000.0f, &ample);
  ASSERT_THAT(dashed, Optional(testing::_));
  EXPECT_THAT(ample.dashSteps, testing::Gt(coarse.dashSteps));
  const std::optional<tiny_skia::Path> unlimited = circle.dash(dash, 10000.0f);
  ASSERT_THAT(unlimited, Optional(testing::_));
  EXPECT_THAT(dashed->points(), testing::ElementsAreArray(unlimited->points()));

  tiny_skia::StrokeOutputLimit tight{.maxDashSteps = ample.dashSteps - 1};
  EXPECT_THAT(circle.dash(dash, 10000.0f, &tight), testing::Eq(std::nullopt));
  EXPECT_TRUE(tight.exceeded);
  tiny_skia::StrokeOutputLimit exact{.maxDashSteps = ample.dashSteps};
  EXPECT_THAT(circle.dash(dash, 10000.0f, &exact), Optional(testing::_));
  EXPECT_FALSE(exact.exceeded);
}

TEST(PathTest, DashStepLimitCountsStepsWhoseLengthIsAbsorbed) {
  // Every measured piece of the small curves adds a length that float rounding absorbs into the
  // contour's distance, so none of them becomes a measured segment, yet measuring them still takes
  // time. The limit counts each step, so these curves pass a limit far below the steps they take.
  constexpr int kCurveCount = 1000;
  const tiny_skia::Path path = AbsorbedCurves(kCurveCount);
  const std::optional<tiny_skia::StrokeDash> dash =
      tiny_skia::StrokeDash::create({100000.0f, 1.0f}, 0.0f);
  ASSERT_THAT(dash, Optional(testing::_));

  tiny_skia::StrokeOutputLimit ample;
  ASSERT_THAT(path.dash(*dash, 64.0f, &ample), Optional(testing::_));
  // More than one step per curve beyond the 400 lines.
  EXPECT_THAT(ample.dashSteps, testing::Gt(400u + 2u * 2u * kCurveCount));

  tiny_skia::StrokeOutputLimit tight{.maxDashSteps = 2000};
  EXPECT_THAT(path.dash(*dash, 64.0f, &tight), testing::Eq(std::nullopt));
  EXPECT_TRUE(tight.exceeded);
}

TEST(PathTest, DashStepLimitIsSharedByEveryContour) {
  // The limit bounds the dash as a whole: two copies of a contour, which each fit it alone, pass
  // it together.
  const tiny_skia::Path circle = CubicCircle();
  const tiny_skia::StrokeDash dash = FourFourDash();
  tiny_skia::StrokeOutputLimit one;
  ASSERT_THAT(circle.dash(dash, 100.0f, &one), Optional(testing::_));

  tiny_skia::PathBuilder builder;
  builder.pushPath(circle);
  builder.pushPath(circle);
  const tiny_skia::Path twoCircles = *builder.finish();
  tiny_skia::StrokeOutputLimit both{.maxDashSteps = one.dashSteps + one.dashSteps / 2};
  EXPECT_THAT(twoCircles.dash(dash, 100.0f, &both), testing::Eq(std::nullopt));
  EXPECT_TRUE(both.exceeded);

  tiny_skia::StrokeOutputLimit ample;
  ASSERT_THAT(twoCircles.dash(dash, 100.0f, &ample), Optional(testing::_));
  EXPECT_EQ(ample.dashSteps, 2 * one.dashSteps);
}

TEST(PathTest, DashStepLimitHoldsForAContourThatEndsTheDash) {
  // A contour whose length overflows to infinity ends the dash once it is measured, without
  // reaching the dashing loop. When the step that passes the limit falls in that contour, after
  // its length has overflowed, the dash still returns nothing, although every contour the loop
  // saw fit.
  tiny_skia::PathBuilder builder;
  builder.pushPath(CubicCircle());
  builder.moveTo(-3.0e38f, 0.0f);
  builder.lineTo(3.0e38f, 0.0f);
  builder.lineTo(0.0f, 0.0f);
  const tiny_skia::Path path = *builder.finish();
  const tiny_skia::StrokeDash dash = FourFourDash();

  tiny_skia::StrokeOutputLimit ample;
  ASSERT_THAT(path.dash(dash, 1.0f, &ample), Optional(testing::_));
  ASSERT_THAT(ample.dashSteps, testing::Gt(1u));

  tiny_skia::StrokeOutputLimit allButLast{.maxDashSteps = ample.dashSteps - 1};
  EXPECT_THAT(path.dash(dash, 1.0f, &allButLast), testing::Eq(std::nullopt));
  EXPECT_TRUE(allButLast.exceeded);
}

TEST(PathTest, AnExceededLimitStopsLaterDashesAndStrokes) {
  // Once a limit is exceeded, nothing more is dashed or stroked under it.
  const tiny_skia::Path circle = CubicCircle();
  tiny_skia::Stroke stroke;
  stroke.width = 2.0f;
  tiny_skia::StrokeOutputLimit limit{.maxPoints = std::size_t{1} << 20, .exceeded = true};
  EXPECT_THAT(circle.dash(FourFourDash(), 1.0f, &limit), testing::Eq(std::nullopt));
  EXPECT_THAT(circle.stroke(stroke, 1.0f, &limit), testing::Eq(std::nullopt));
  EXPECT_EQ(limit.dashSteps, 0u);
}
