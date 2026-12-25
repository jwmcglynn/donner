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
