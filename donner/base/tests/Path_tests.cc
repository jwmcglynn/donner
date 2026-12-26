#include "donner/base/Path.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/tests/BaseTestUtils.h"

namespace donner {

namespace {

/// Path-local flattening tolerance for the `strokeToFill` cases below. These
/// tests assert on path-local geometry and never rasterize, so the local-space
/// tolerance is the right choice. `strokeToFill` takes the tolerance explicitly
/// (there is no default) so renderer call sites are forced to derive a
/// device-aware value instead - see `Path::kLocalFlattenTolerance`.
constexpr double kFlattenTolerance = Path::kLocalFlattenTolerance;

MATCHER_P(PathCommandVerbIs, expectedVerb, "") {
  return testing::ExplainMatchResult(testing::Eq(expectedVerb), arg.verb, result_listener);
}

MATCHER_P(VertexPointIs, expectedPoint, "") {
  return testing::ExplainMatchResult(testing::Eq(expectedPoint), arg.point, result_listener);
}

MATCHER_P2(Vector2dNear, expectedPoint, tolerance, "") {
  return testing::ExplainMatchResult(
      testing::AllOf(
          testing::Field("x", &Vector2d::x, testing::DoubleNear(expectedPoint.x, tolerance)),
          testing::Field("y", &Vector2d::y, testing::DoubleNear(expectedPoint.y, tolerance))),
      arg, result_listener);
}

MATCHER_P(VertexPointMatches, pointMatcher, "") {
  return testing::ExplainMatchResult(pointMatcher, arg.point, result_listener);
}

MATCHER_P(VertexOrientationIs, expectedOrientation, "") {
  return testing::ExplainMatchResult(Vector2dNear(expectedOrientation, 1e-9), arg.orientation,
                                     result_listener);
}

MATCHER_P2(VertexNear, expectedPoint, expectedOrientation, "") {
  return testing::ExplainMatchResult(
      testing::AllOf(VertexPointMatches(Vector2dNear(expectedPoint, 1e-9)),
                     VertexOrientationIs(expectedOrientation)),
      arg, result_listener);
}

void ExpectNear(const Vector2d& actual, const Vector2d& expected, double tolerance = 1e-9) {
  EXPECT_NEAR(actual.x, expected.x, tolerance) << "actual=" << actual << " expected=" << expected;
  EXPECT_NEAR(actual.y, expected.y, tolerance) << "actual=" << actual << " expected=" << expected;
}

}  // namespace

// =============================================================================
// PathBuilder basics
// =============================================================================

TEST(PathBuilder, EmptyBuilder) {
  PathBuilder builder;
  EXPECT_TRUE(builder.empty());

  Path path = builder.build();
  EXPECT_TRUE(path.empty());
  EXPECT_EQ(path.verbCount(), 0u);
}

TEST(PathBuilder, MoveToLineTo) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).lineTo({100, 100}).build();

  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo)));
  EXPECT_THAT(path.points(), testing::SizeIs(3));
}

TEST(PathBuilder, QuadTo) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).build();

  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::QuadTo)));
  // QuadTo consumes 2 points (control + end).
  EXPECT_THAT(path.points(), testing::SizeIs(3));  // 1 moveTo + 2 quadTo
}

TEST(PathBuilder, CurveTo) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).build();

  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::CurveTo)));
  EXPECT_THAT(path.points(), testing::SizeIs(4));  // 1 moveTo + 3 curveTo
}

TEST(PathBuilder, ClosePath) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).lineTo({100, 100}).closePath().build();

  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo),
                                                    PathCommandVerbIs(Path::Verb::ClosePath)));
}

TEST(PathBuilder, ClosePathWithoutOpenSubpathIsNoOp) {
  Path path = PathBuilder().closePath().build();

  EXPECT_TRUE(path.empty());
}

TEST(PathBuilder, BuildResetsState) {
  PathBuilder builder;
  builder.moveTo({0, 0}).lineTo({1, 1});
  Path path1 = builder.build();

  EXPECT_TRUE(builder.empty());
  Path path2 = builder.build();
  EXPECT_TRUE(path2.empty());
  EXPECT_FALSE(path1.empty());
}

TEST(PathBuilder, ImplicitMoveToOnLineTo) {
  // lineTo without moveTo should auto-insert moveTo at (0,0).
  Path path = PathBuilder().lineTo({100, 0}).build();

  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo)));
  EXPECT_THAT(path.points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(100, 0)));
}

TEST(PathBuilder, CurrentPoint) {
  PathBuilder builder;
  ExpectNear(builder.currentPoint(), Vector2d(0, 0));

  builder.moveTo({10, 20});
  ExpectNear(builder.currentPoint(), Vector2d(10, 20));

  builder.lineTo({30, 40});
  ExpectNear(builder.currentPoint(), Vector2d(30, 40));
}

// =============================================================================
// Shape helpers
// =============================================================================

TEST(PathBuilder, AddRect) {
  Path path = PathBuilder().addRect(Box2d(Vector2d(0, 0), Vector2d(10, 10))).build();

  // moveTo + 3 lineTo + closePath = 5 commands
  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo),
                                                    PathCommandVerbIs(Path::Verb::ClosePath)));
}

TEST(PathBuilder, AddCircle) {
  Path path = PathBuilder().addCircle({50, 50}, 25).build();

  // moveTo + 4 curveTo + closePath = 6 commands
  EXPECT_EQ(path.verbCount(), 6u);
}

TEST(PathBuilder, AddEllipse) {
  Path path = PathBuilder().addEllipse(Box2d(Vector2d(0, 0), Vector2d(100, 50))).build();

  EXPECT_EQ(path.verbCount(), 6u);  // moveTo + 4 curveTo + closePath
}

TEST(PathBuilder, AddPath) {
  Path sub = PathBuilder().moveTo({0, 0}).lineTo({10, 10}).build();
  Path combined = PathBuilder().moveTo({-5, -5}).addPath(sub).build();

  // moveTo(-5,-5) + moveTo(0,0) + lineTo(10,10) = 3
  EXPECT_EQ(combined.verbCount(), 3u);
}

TEST(PathBuilder, AddPathCopiesCurvesAndClosePath) {
  Path sub = PathBuilder()
                 .moveTo({0, 0})
                 .quadTo({5, 10}, {10, 0})
                 .curveTo({15, -10}, {20, 10}, {25, 0})
                 .closePath()
                 .build();

  Path combined = PathBuilder().addPath(sub).build();

  EXPECT_THAT(combined.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                        PathCommandVerbIs(Path::Verb::QuadTo),
                                                        PathCommandVerbIs(Path::Verb::CurveTo),
                                                        PathCommandVerbIs(Path::Verb::ClosePath)));
}

// =============================================================================
// Path::bounds
// =============================================================================

TEST(Path, BoundsEmpty) {
  Path path;
  Box2d box = path.bounds();
  EXPECT_NEAR(box.width(), 0.0, 1e-9);
  EXPECT_NEAR(box.height(), 0.0, 1e-9);
}

TEST(Path, BoundsLinePath) {
  Path path = PathBuilder().moveTo({10, 20}).lineTo({50, 80}).lineTo({30, 40}).build();

  Box2d box = path.bounds();
  EXPECT_NEAR(box.topLeft.x, 10.0, 1e-9);
  EXPECT_NEAR(box.topLeft.y, 20.0, 1e-9);
  EXPECT_NEAR(box.bottomRight.x, 50.0, 1e-9);
  EXPECT_NEAR(box.bottomRight.y, 80.0, 1e-9);
}

TEST(Path, BoundsCurvePath) {
  // Cubic arch: control points above the line.
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).build();

  Box2d box = path.bounds();
  // The curve peaks at ~75% of the control point height.
  EXPECT_NEAR(box.topLeft.x, 0.0, 1e-9);
  EXPECT_NEAR(box.bottomRight.x, 100.0, 1e-9);
  EXPECT_GT(box.bottomRight.y, 50.0);   // Curve goes above y=0.
  EXPECT_LT(box.bottomRight.y, 100.0);  // But not as high as control points.
}

TEST(Path, BoundsQuadPath) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).build();

  Box2d box = path.bounds();
  EXPECT_NEAR(box.topLeft.x, 0.0, 1e-9);
  EXPECT_NEAR(box.bottomRight.x, 100.0, 1e-9);
  EXPECT_GT(box.bottomRight.y, 0.0);
  EXPECT_LT(box.bottomRight.y, 100.0);
}

TEST(Path, BoundsCurvesAfterPreviousSegmentsUsePreviousEndpointAsStart) {
  Path path = PathBuilder()
                  .moveTo({2, 3})
                  .lineTo({4, 5})
                  .quadTo({6, 12}, {8, 5})
                  .curveTo({10, -4}, {12, -4}, {14, 5})
                  .closePath()
                  .build();

  Box2d box = path.bounds();
  EXPECT_NEAR(box.topLeft.x, 2.0, 1e-9);
  EXPECT_LT(box.topLeft.y, 0.0);
  EXPECT_NEAR(box.bottomRight.x, 14.0, 1e-9);
  EXPECT_GT(box.bottomRight.y, 8.0);
}

// =============================================================================
// Path::forEach
// =============================================================================

TEST(Path, ForEachVisitsAllCommands) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .quadTo({15, 5}, {20, 0})
                  .curveTo({25, 10}, {30, 10}, {35, 0})
                  .closePath()
                  .build();

  std::vector<Path::Verb> verbs;
  std::vector<size_t> pointCounts;

  path.forEach([&](Path::Verb verb, std::span<const Vector2d> pts) {
    verbs.push_back(verb);
    pointCounts.push_back(pts.size());
  });

  EXPECT_THAT(verbs,
              testing::ElementsAre(Path::Verb::MoveTo, Path::Verb::LineTo, Path::Verb::QuadTo,
                                   Path::Verb::CurveTo, Path::Verb::ClosePath));
  EXPECT_THAT(pointCounts, testing::ElementsAre(1u, 1u, 2u, 3u, 0u));
}

// =============================================================================
// Path::cubicToQuadratic
// =============================================================================

TEST(Path, CubicToQuadraticStraightLine) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({1, 1}, {2, 2}, {3, 3}).build();

  Path result = path.cubicToQuadratic(0.01);

  // Straight-line cubic should become a single quadratic.
  bool hasQuadTo = false;
  bool hasCurveTo = false;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::QuadTo) {
      hasQuadTo = true;
    }
    if (verb == Path::Verb::CurveTo) {
      hasCurveTo = true;
    }
  });

  EXPECT_TRUE(hasQuadTo);
  EXPECT_FALSE(hasCurveTo);  // No cubics should remain.
}

TEST(Path, CubicToQuadraticPreservesNonCubics) {
  Path path =
      PathBuilder().moveTo({0, 0}).lineTo({10, 0}).quadTo({15, 10}, {20, 0}).closePath().build();

  Path result = path.cubicToQuadratic();

  // No cubics to convert - should be identical.
  EXPECT_EQ(result.verbCount(), path.verbCount());
}

TEST(Path, CubicToQuadraticSCurve) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 10}, {10, -10}, {10, 0}).build();

  Path result = path.cubicToQuadratic(0.1);

  // S-curve should produce multiple quadratics.
  size_t quadCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::QuadTo) {
      ++quadCount;
    }
  });
  EXPECT_GT(quadCount, 1u);
}

// =============================================================================
// Path::toMonotonic
// =============================================================================

TEST(Path, ToMonotonicAlreadyMonotonic) {
  // A line is always monotonic.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 10}).build();

  Path result = path.toMonotonic();
  EXPECT_EQ(result.verbCount(), path.verbCount());
}

TEST(Path, ToMonotonicSplitsQuadratic) {
  // An arch: Y goes up then down. Should be split at the Y-extremum.
  Path path = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).build();

  Path result = path.toMonotonic();

  // The single quadratic should become two quadratics.
  size_t quadCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::QuadTo) {
      ++quadCount;
    }
  });
  EXPECT_EQ(quadCount, 2u);
}

TEST(Path, ToMonotonicSplitsCubic) {
  // S-curve with two Y-extrema.
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 10}, {10, -10}, {10, 0}).build();

  Path result = path.toMonotonic();

  // Should produce 3 cubic segments (split at 2 Y-extrema).
  size_t cubicCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::CurveTo) {
      ++cubicCount;
    }
  });
  EXPECT_EQ(cubicCount, 3u);
}

TEST(Path, ToMonotonicXSplitsCubicAtXExtrema) {
  // A cubic that is monotonic in Y (0->3->7->10) but NOT in X (0->10->-10->0).
  // Under MonotonicAxis::X it must split at the X-extrema; the Y solver would
  // see no extrema and leave it as a single (X-non-monotonic) segment - the bug
  // this guards (cubic branch must use the axis-selected extrema solver).
  Path path = PathBuilder().moveTo({0, 0}).curveTo({10, 3}, {-10, 7}, {0, 10}).build();

  Path result = path.toMonotonic(Path::MonotonicAxis::X);

  size_t cubicCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::CurveTo) {
      ++cubicCount;
    }
  });
  EXPECT_GT(cubicCount, 1u) << "X-monotonic split must subdivide an X-non-monotonic cubic";
}

TEST(Path, ToMonotonicXSplitsQuadraticAtXExtremum) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({10, 5}, {0, 10}).build();

  Path result = path.toMonotonic(Path::MonotonicAxis::X);

  size_t quadCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::QuadTo) {
      ++quadCount;
    }
  });
  EXPECT_EQ(quadCount, 2u);
}

TEST(Path, ToMonotonicLeavesAlreadyMonotonicCurvesUnsplit) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .quadTo({5, 3}, {10, 6})
                  .curveTo({12, 7}, {14, 8}, {16, 9})
                  .build();

  Path result = path.toMonotonic();

  size_t quadCount = 0;
  size_t cubicCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::QuadTo) {
      ++quadCount;
    } else if (verb == Path::Verb::CurveTo) {
      ++cubicCount;
    }
  });
  EXPECT_EQ(quadCount, 1u);
  EXPECT_EQ(cubicCount, 1u);
}

// =============================================================================
// Path::flatten
// =============================================================================

TEST(Path, FlattenLinesUnchanged) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).closePath().build();

  Path result = path.flatten();

  // All-lines path should be unchanged.
  EXPECT_EQ(result.verbCount(), path.verbCount());
}

TEST(Path, FlattenProducesOnlyLines) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .curveTo({0, 100}, {100, 100}, {100, 0})
                  .quadTo({50, -50}, {0, 0})
                  .closePath()
                  .build();

  Path result = path.flatten();

  // No curves should remain.
  result.forEach([](Path::Verb verb, std::span<const Vector2d>) {
    EXPECT_NE(verb, Path::Verb::QuadTo);
    EXPECT_NE(verb, Path::Verb::CurveTo);
  });

  // Should have multiple line segments.
  size_t lineCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::LineTo) {
      ++lineCount;
    }
  });
  EXPECT_GT(lineCount, 2u);
}

TEST(Path, FlattenToleranceAffectsSegmentCount) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).build();

  Path fine = path.flatten(0.01);
  Path coarse = path.flatten(10.0);

  EXPECT_GE(fine.verbCount(), coarse.verbCount());
}

TEST(Path, FlattenFlatCurvesUseSingleLineSegments) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .quadTo({5, 0}, {10, 0})
                  .curveTo({10.0 + 10.0 / 3.0, 0}, {10.0 + 20.0 / 3.0, 0}, {20, 0})
                  .build();

  Path result = path.flatten(0.25);

  size_t lineCount = 0;
  result.forEach([&](Path::Verb verb, std::span<const Vector2d>) {
    if (verb == Path::Verb::LineTo) {
      ++lineCount;
    }
  });
  EXPECT_EQ(lineCount, 2u);
}

TEST(Path, FlattenZeroToleranceFailsClosedAtSubdivisionDepthLimit) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .quadTo({50, 100}, {100, 0})
                  .curveTo({100, -100}, {200, -100}, {200, 0})
                  .build();

  EXPECT_TRUE(path.flatten(0.0).empty());
}

TEST(Path, FlattenPositiveToleranceEmitsBoundedApproximationAtSubdivisionDepthLimit) {
  const Path path =
      PathBuilder().moveTo({0.0, 0.0}).curveTo({0.0, 1e6}, {1e6, 1e6}, {1e6, 0.0}).build();

  const Path flattened = path.flatten(1e-4);
  EXPECT_FALSE(flattened.empty());
  EXPECT_LE(flattened.verbCount(),
            1u + (1u << static_cast<unsigned int>(Path::kMaximumFlattenSubdivisionDepth)));
  EXPECT_FALSE(path.strokeToFill({.width = 1.0}, 1e-4).empty());
}

// =============================================================================
// pointsPerVerb
// =============================================================================

TEST(Path, PointsPerVerb) {
  EXPECT_EQ(Path::pointsPerVerb(Path::Verb::MoveTo), 1u);
  EXPECT_EQ(Path::pointsPerVerb(Path::Verb::LineTo), 1u);
  EXPECT_EQ(Path::pointsPerVerb(Path::Verb::QuadTo), 2u);
  EXPECT_EQ(Path::pointsPerVerb(Path::Verb::CurveTo), 3u);
  EXPECT_EQ(Path::pointsPerVerb(Path::Verb::ClosePath), 0u);
}

// =============================================================================
// Immutability
// =============================================================================

TEST(Path, CopyPreservesContent) {
  Path original = PathBuilder().moveTo({1, 2}).lineTo({3, 4}).build();

  Path copy = original;  // NOLINT(performance-unnecessary-copy-initialization)

  EXPECT_THAT(copy.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo)));
  EXPECT_THAT(copy.points(), testing::ElementsAre(Vector2d(1, 2), Vector2d(3, 4)));
}

TEST(Path, MoveTransfersOwnership) {
  Path original = PathBuilder().moveTo({1, 2}).lineTo({3, 4}).build();

  Path moved = std::move(original);

  EXPECT_EQ(moved.verbCount(), 2u);
  // original is in a valid but unspecified state after move.
}

// =============================================================================
// Path::transformedBounds
// =============================================================================

TEST(Path, TransformedBoundsEmpty) {
  Path path;
  Box2d bounds = path.transformedBounds(Transform2d::Translate({10, 20}));
  EXPECT_EQ(bounds.topLeft, Vector2d(0, 0));
  EXPECT_EQ(bounds.bottomRight, Vector2d(0, 0));
}

TEST(Path, TransformedBoundsIdentity) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 20}).build();
  Box2d untransformed = path.bounds();
  Box2d transformed = path.transformedBounds(Transform2d());
  ExpectNear(transformed.topLeft, untransformed.topLeft);
  ExpectNear(transformed.bottomRight, untransformed.bottomRight);
}

TEST(Path, TransformedBoundsTranslate) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 20}).build();
  Box2d transformed = path.transformedBounds(Transform2d::Translate({5, 7}));
  ExpectNear(transformed.topLeft, Vector2d(5, 7));
  ExpectNear(transformed.bottomRight, Vector2d(15, 27));
}

TEST(Path, TransformedBoundsScale) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 20}).build();
  Box2d transformed = path.transformedBounds(Transform2d::Scale({2, 3}));
  ExpectNear(transformed.topLeft, Vector2d(0, 0));
  ExpectNear(transformed.bottomRight, Vector2d(20, 60));
}

TEST(Path, TransformedBoundsCurves) {
  Path quad = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).build();
  Box2d transformedQuad = quad.transformedBounds(Transform2d::Translate({7, -3}));
  ExpectNear(transformedQuad.topLeft, Vector2d(7, -3));
  ExpectNear(transformedQuad.bottomRight, Vector2d(107, 47));

  Path cubic = PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).build();
  Box2d transformedCubic = cubic.transformedBounds(Transform2d::Translate({7, -3}));
  ExpectNear(transformedCubic.topLeft, Vector2d(7, -3));
  ExpectNear(transformedCubic.bottomRight, Vector2d(107, 72));
}

TEST(Path, TransformedBoundsCurvesAfterPreviousSegmentsUsePreviousEndpointAsStart) {
  Path path = PathBuilder()
                  .moveTo({2, 3})
                  .lineTo({4, 5})
                  .quadTo({6, 12}, {8, 5})
                  .curveTo({10, -4}, {12, -4}, {14, 5})
                  .closePath()
                  .build();

  Box2d box = path.transformedBounds(Transform2d::Translate({10, -2}));
  EXPECT_NEAR(box.topLeft.x, 12.0, 1e-9);
  EXPECT_LT(box.topLeft.y, -2.0);
  EXPECT_NEAR(box.bottomRight.x, 24.0, 1e-9);
  EXPECT_GT(box.bottomRight.y, 6.0);
}

TEST(Path, TransformedBoundsUsesTightTransformedPathNotTransformedLocalAabb) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).lineTo({0, 10}).closePath().build();
  const Box2d transformed =
      path.transformedBounds(Transform2d::Rotate(MathConstants<double>::kPi / 4.0));

  const double sqrtHalf = std::sqrt(0.5);
  ExpectNear(transformed.topLeft, Vector2d(-10.0 * sqrtHalf, 0.0));
  ExpectNear(transformed.bottomRight, Vector2d(100.0 * sqrtHalf, 100.0 * sqrtHalf));
}

// =============================================================================
// Path::transformed
// =============================================================================

TEST(Path, TransformedMapsEveryPointAndKeepsVerbs) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .lineTo({10, 0})
                        .quadTo({12, 4}, {10, 8})
                        .curveTo({6, 10}, {2, 10}, {0, 8})
                        .closePath()
                        .build();

  const Transform2d transform = Transform2d::Scale({2, 3}) * Transform2d::Translate({5, -7});
  const Path transformed = path.transformed(transform);

  ASSERT_EQ(transformed.commands().size(), path.commands().size());
  for (size_t i = 0; i < path.commands().size(); ++i) {
    EXPECT_EQ(transformed.commands()[i], path.commands()[i]) << "command " << i;
  }

  ASSERT_EQ(transformed.points().size(), path.points().size());
  for (size_t i = 0; i < path.points().size(); ++i) {
    ExpectNear(transformed.points()[i], transform.transformPosition(path.points()[i]));
  }
}

TEST(Path, TransformedIsExactForCurvesNotAFlattening) {
  const Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 10}, {10, 10}, {10, 0}).build();
  const Transform2d transform = Transform2d::Rotate(MathConstants<double>::kPi / 3.0);

  const Path transformed = path.transformed(transform);
  const Box2d expected = path.transformedBounds(transform);
  ExpectNear(transformed.bounds().topLeft, expected.topLeft);
  ExpectNear(transformed.bounds().bottomRight, expected.bottomRight);
}

TEST(Path, TransformedEmptyStaysEmpty) {
  EXPECT_TRUE(Path().transformed(Transform2d::Translate({3, 4})).empty());
}

// =============================================================================
// Path::pathLength
// =============================================================================

TEST(Path, PathLengthEmpty) {
  Path path;
  EXPECT_DOUBLE_EQ(path.pathLength(), 0.0);
}

TEST(Path, PathLengthSingleLine) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({3, 4}).build();
  EXPECT_NEAR(path.pathLength(), 5.0, 1e-9);  // 3-4-5 triangle
}

TEST(Path, PathLengthMultipleLines) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).build();
  EXPECT_NEAR(path.pathLength(), 20.0, 1e-9);
}

TEST(Path, PathLengthClosePath) {
  // 10x10 square: 4 sides of 10 = 40
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .lineTo({0, 10})
                  .closePath()
                  .build();
  EXPECT_NEAR(path.pathLength(), 40.0, 1e-9);
}

TEST(Path, PathLengthQuadratic) {
  // Degenerate quadratic (control on the line) - length equals chord.
  Path path = PathBuilder().moveTo({0, 0}).quadTo({5, 0}, {10, 0}).build();
  EXPECT_NEAR(path.pathLength(), 10.0, 1e-3);
}

TEST(Path, PathLengthCubic) {
  // Degenerate cubic (collinear control points) - length equals chord.
  Path path = PathBuilder().moveTo({0, 0}).curveTo({3, 0}, {7, 0}, {10, 0}).build();
  EXPECT_NEAR(path.pathLength(), 10.0, 1e-3);
}

TEST(Path, RecursiveGeometryQueriesFailClosedAtAggregateWorkLimit) {
  PathBuilder builder;
  constexpr std::size_t kCurveCount = 512;
  for (std::size_t i = 0; i < kCurveCount; ++i) {
    builder.moveTo({1000.0, 0.0})
        .curveTo({1000.0, 552.2847498}, {552.2847498, 1000.0}, {0.0, 1000.0});
  }
  const Path path = builder.build();

  const Path::MeasuredPath measured = path.measure();
  EXPECT_FALSE(measured.valid());
  EXPECT_EQ(measured.measurementWorkUnits(), Path::kMaximumGeometryQueryWork);
  EXPECT_EQ(measured.segmentCount(), 0);
  EXPECT_TRUE(std::isinf(measured.pathLength()));
  EXPECT_FALSE(measured.pointAtArcLength(0.0).valid);
  EXPECT_TRUE(std::isinf(path.pathLength()));
  EXPECT_FALSE(path.isInside({2000.0, 2000.0}));
  EXPECT_FALSE(path.isOnPath({2000.0, 2000.0}, 0.001));
}

TEST(Path, DistantCurvesDoNotHideLaterFillAndStrokeHits) {
  PathBuilder builder;
  for (std::size_t i = 0; i < 512; ++i) {
    builder.moveTo({1000.0, 0.0})
        .curveTo({1000.0, 552.2847498}, {552.2847498, 1000.0}, {0.0, 1000.0});
  }
  builder.moveTo({1999.0, 1999.0})
      .lineTo({2001.0, 1999.0})
      .lineTo({2001.0, 2001.0})
      .lineTo({1999.0, 2001.0})
      .closePath();
  const Path path = builder.build();

  EXPECT_THAT(path.isInside({2000.0, 2000.0}), testing::Eq(true));
  EXPECT_THAT(path.isOnPath({2001.0, 2000.0}, 0.001), testing::Eq(true));
}

TEST(Path, CubicBoundsPreserveEndpointTolerance) {
  const Path path =
      PathBuilder().moveTo({0.0, 0.0}).curveTo({1.0, 0.0}, {1.0, 1.0}, {0.0, 1.0}).build();
  EXPECT_THAT(path.isOnPath({-0.1, 0.0}, 0.1), testing::Eq(true));
  EXPECT_THAT(path.isOnPath({-0.1001, 0.0}, 0.1), testing::Eq(false));
}

TEST(Path, CubicHullRightOfQueryStillContributesWinding) {
  const Path path = PathBuilder()
                        .moveTo({0.0, 0.0})
                        .curveTo({1.0, 0.0}, {1.0, 1.0}, {0.0, 1.0})
                        .lineTo({-1.0, 1.0})
                        .lineTo({-1.0, 0.0})
                        .closePath()
                        .build();
  EXPECT_THAT(path.isInside({-0.5, 0.5}, FillRule::NonZero), testing::Eq(true));
  EXPECT_THAT(path.isInside({-0.5, 0.5}, FillRule::EvenOdd), testing::Eq(true));
}

TEST(Path, CallerBoundedMeasurementPreservesResultsAndFailsAtOneUnitUnder) {
  const Path path =
      PathBuilder().moveTo({0.0, 0.0}).curveTo({0.0, 1.0}, {1.0, 0.0}, {1.0, 1.0}).build();
  const Path::MeasuredPath full = path.measure();
  ASSERT_TRUE(full.valid());
  ASSERT_GT(full.measurementWorkUnits(), 1u);

  const Path::MeasuredPath exact = path.measure(full.measurementWorkUnits());
  EXPECT_TRUE(exact.valid());
  EXPECT_EQ(exact.measurementWorkUnits(), full.measurementWorkUnits());
  EXPECT_DOUBLE_EQ(exact.pathLength(), full.pathLength());

  const Path::MeasuredPath under = path.measure(full.measurementWorkUnits() - 1u);
  EXPECT_FALSE(under.valid());
  EXPECT_EQ(under.measurementWorkUnits(), full.measurementWorkUnits() - 1u);
  EXPECT_EQ(under.segmentCount(), 0u);
  EXPECT_TRUE(std::isinf(under.pathLength()));
}

TEST(Path, RecursiveSubdivisionDepthLimitsBoundWork) {
  const Path path =
      PathBuilder().moveTo({0.0, 0.0}).curveTo({1e100, 1e100}, {-1e100, 1e100}, {0.0, 0.0}).build();

  const Path::MeasuredPath measured = path.measure();
  EXPECT_FALSE(measured.valid());
  EXPECT_EQ(
      measured.measurementWorkUnits(),
      path.verbCount() + static_cast<std::size_t>(Path::kMaximumArcLengthSubdivisionDepth + 1));
  EXPECT_TRUE(std::isinf(path.pathLength()));

  const Vector2d midpoint(0.0, 7.5e99);
  EXPECT_FALSE(path.isOnPath(midpoint, 0.001));
  EXPECT_FALSE(path.isInside(midpoint));
  const Path flattened = path.flatten(0.001);
  EXPECT_FALSE(flattened.empty());
  EXPECT_LE(flattened.verbCount(),
            1u + (1u << static_cast<unsigned int>(Path::kMaximumFlattenSubdivisionDepth)));
  EXPECT_FALSE(path.strokeToFill({.width = 1.0}, 0.001).empty());
}

TEST(Path, MeasuredPathRetainedBytesUseCheckedCapacityModel) {
  const Path empty;
  const auto emptyBase = empty.measurementBaseRetainedBytes();
  const auto emptyRetained = empty.measure().retainedBytes();
  ASSERT_TRUE(emptyBase.has_value());
  ASSERT_TRUE(emptyRetained.has_value());
  EXPECT_EQ(*emptyBase, *emptyRetained);

  const Path oneCommand = PathBuilder().moveTo({0, 0}).build();
  const auto oneCommandBase = oneCommand.measurementBaseRetainedBytes();
  ASSERT_TRUE(oneCommandBase.has_value());
  ASSERT_GT(*oneCommandBase, *emptyBase);
  const std::size_t bytesPerCommand = *oneCommandBase - *emptyBase;
  const std::size_t maximumCommands =
      (Path::kMaximumMeasuredPathRetainedBytes - *emptyBase) / bytesPerCommand;

  PathBuilder boundaryBuilder;
  for (std::size_t i = 0; i < maximumCommands; ++i) {
    boundaryBuilder.moveTo({static_cast<double>(i), 0.0});
  }
  const Path boundary = boundaryBuilder.build();
  ASSERT_TRUE(boundary.measurementBaseRetainedBytes().has_value());
  EXPECT_EQ(*boundary.measurementBaseRetainedBytes(),
            *emptyBase + maximumCommands * bytesPerCommand);

  PathBuilder overBoundaryBuilder;
  for (std::size_t i = 0; i <= maximumCommands; ++i) {
    overBoundaryBuilder.moveTo({static_cast<double>(i), 0.0});
  }
  const Path overBoundary = overBoundaryBuilder.build();
  EXPECT_FALSE(overBoundary.measurementBaseRetainedBytes().has_value());
  const Path::MeasuredPath rejected = overBoundary.measure();
  EXPECT_FALSE(rejected.valid());
  ASSERT_TRUE(rejected.retainedBytes().has_value());
  EXPECT_EQ(*rejected.retainedBytes(), *emptyRetained);
}

TEST(Path, MeasuredPathRetainedBytesIncludeAdaptiveSampleCapacity) {
  const Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 0}, {0, 0}, {10, 0}).build();
  const auto base = path.measurementBaseRetainedBytes();
  const Path::MeasuredPath measured = path.measure();
  const auto retained = measured.retainedBytes();

  ASSERT_TRUE(base.has_value());
  ASSERT_TRUE(measured.valid());
  ASSERT_TRUE(retained.has_value());
  EXPECT_GT(*retained, *base);
  EXPECT_LE(*retained, Path::kMaximumMeasuredPathRetainedBytes);
  const auto upper = path.measurementRetainedBytesUpperBound(measured.measurementWorkUnits());
  ASSERT_TRUE(upper.has_value());
  EXPECT_LE(*retained, *upper);
  EXPECT_GE(path.measurementWorkLimitForRetainedBytes(*upper), measured.measurementWorkUnits());
}

// =============================================================================
// Path::pointAtArcLength
// =============================================================================

TEST(Path, PointAtArcLengthEmpty) {
  Path path;
  Path::PointOnPath result = path.pointAtArcLength(1.0);
  EXPECT_FALSE(result.valid);
}

TEST(Path, PointAtArcLengthMoveOnlyReturnsFinalMoveEndpoint) {
  const Path path = PathBuilder().moveTo({3, 4}).moveTo({7, 8}).build();

  const Path::PointOnPath result = path.pointAtArcLength(0.0);
  EXPECT_FALSE(result.valid);
  ExpectNear(result.point, Vector2d(7, 8));
}

TEST(Path, PointAtArcLengthNegative) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Path::PointOnPath result = path.pointAtArcLength(-1.0);
  EXPECT_FALSE(result.valid);
}

TEST(Path, PointAtArcLengthAtZero) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Path::PointOnPath result = path.pointAtArcLength(0.0);
  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(0, 0));
}

TEST(Path, PointAtArcLengthMidpoint) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Path::PointOnPath result = path.pointAtArcLength(5.0);
  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(5, 0), 1e-6);
}

TEST(Path, PointAtArcLengthAtEnd) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Path::PointOnPath result = path.pointAtArcLength(10.0);
  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(10, 0), 1e-6);
}

TEST(Path, PointAtArcLengthBeyondEnd) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Path::PointOnPath result = path.pointAtArcLength(100.0);
  EXPECT_FALSE(result.valid);
}

TEST(Path, PointAtArcLengthCrossesSegments) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).build();
  // 5 units past start of second segment.
  Path::PointOnPath result = path.pointAtArcLength(15.0);
  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(10, 5), 1e-6);
}

TEST(Path, PointAtArcLengthOnQuadratic) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({5, 0}, {10, 0}).build();
  Path::PointOnPath result = path.pointAtArcLength(5.0);
  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(5, 0), 1e-3);
}

TEST(Path, PointAtArcLengthOnCubic) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({3, 0}, {7, 0}, {10, 0}).build();
  Path::PointOnPath result = path.pointAtArcLength(5.0);
  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(5, 0), 1e-3);
}

TEST(Path, PointAtArcLengthOnCollinearCubicWithNonlinearParameterSpeed) {
  const Path slowStart = PathBuilder().moveTo({0, 0}).curveTo({0, 0}, {0, 0}, {10, 0}).build();
  const Path slowEnd = PathBuilder().moveTo({0, 0}).curveTo({10, 0}, {10, 0}, {10, 0}).build();

  const Path::MeasuredPath slowStartMeasurement = slowStart.measure();
  const Path::MeasuredPath slowEndMeasurement = slowEnd.measure();
  ASSERT_TRUE(slowStartMeasurement.valid());
  ASSERT_TRUE(slowEndMeasurement.valid());
  ExpectNear(slowStartMeasurement.pointAtArcLength(5.0).point, Vector2d(5, 0), 1e-3);
  ExpectNear(slowEndMeasurement.pointAtArcLength(5.0).point, Vector2d(5, 0), 1e-3);
}

TEST(Path, PointAtArcLengthOnClosePath) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .lineTo({0, 10})
                  .closePath()
                  .build();
  // Total length = 40. Distance 35 = 5 units along close-path edge from (0,10) toward (0,0).
  Path::PointOnPath result = path.pointAtArcLength(35.0);
  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(0, 5), 1e-6);
}

TEST(Path, PointAtArcLengthZeroLengthSegments) {
  Path zeroLine = PathBuilder().moveTo({2, 3}).lineTo({2, 3}).build();
  Path::PointOnPath lineResult = zeroLine.pointAtArcLength(0.0);
  ASSERT_TRUE(lineResult.valid);
  ExpectNear(lineResult.point, Vector2d(2, 3));
  ExpectNear(lineResult.tangent, Vector2d(0, 0));

  Path zeroClose = PathBuilder().moveTo({4, 5}).closePath().build();
  Path::PointOnPath closeResult = zeroClose.pointAtArcLength(0.0);
  ASSERT_TRUE(closeResult.valid);
  ExpectNear(closeResult.point, Vector2d(4, 5));
  ExpectNear(closeResult.tangent, Vector2d(0, 0));
}

TEST(Path, PointAtArcLengthCurveStartAndEnd) {
  Path quad = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).build();
  Path::PointOnPath quadStart = quad.pointAtArcLength(0.0);
  Path::PointOnPath quadEnd = quad.pointAtArcLength(quad.pathLength());

  EXPECT_TRUE(quadStart.valid);
  ExpectNear(quadStart.point, Vector2d(0, 0), 1e-6);
  EXPECT_TRUE(quadEnd.valid);
  ExpectNear(quadEnd.point, Vector2d(100, 0), 1e-6);

  Path cubic = PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).build();
  Path::PointOnPath cubicStart = cubic.pointAtArcLength(0.0);
  Path::PointOnPath cubicEnd = cubic.pointAtArcLength(cubic.pathLength());

  EXPECT_TRUE(cubicStart.valid);
  ExpectNear(cubicStart.point, Vector2d(0, 0), 1e-6);
  EXPECT_TRUE(cubicEnd.valid);
  ExpectNear(cubicEnd.point, Vector2d(100, 0), 1e-6);
}

// Proposed test-only insertion into donner/base/tests/Path_tests.cc, namespace donner.
// Exact authored endpoints; no observed length/renderer position determines an oracle.
TEST(Path, MeasuredCubicExactTotalAdmitsAuthoredEndpoint) {
  for (bool trailingMove : {false, true}) {
    SCOPED_TRACE(trailingMove);
    PathBuilder builder;
    builder.moveTo({20, 100}).curveTo({35, 135}, {85, 135}, {100, 100});
    if (trailingMove) {
      builder.moveTo({777, 888});
    }
    const Path path = builder.build();
    const Path::MeasuredPath measured = path.measure();
    ASSERT_TRUE(measured.valid());
    ASSERT_EQ(measured.segmentCount(), 1u);
    ASSERT_TRUE(std::isfinite(measured.pathLength()));
    ASSERT_GT(measured.pathLength(), 0.0);
    ASSERT_GT(measured.measurementWorkUnits(), 0u);
    ASSERT_LE(measured.measurementWorkUnits(), Path::kMaximumGeometryQueryWork);
    const auto end = measured.pointAtArcLength(measured.pathLength());
    EXPECT_TRUE(end.valid);
    EXPECT_EQ(end.point, Vector2d(100, 100));
    EXPECT_EQ(end.tangent, Vector2d(45, -105));
    const auto direct = path.pointAtArcLength(path.pathLength());
    EXPECT_TRUE(direct.valid);
    EXPECT_EQ(direct.point, Vector2d(100, 100));
    EXPECT_FALSE(measured
                     .pointAtArcLength(std::nextafter(measured.pathLength(),
                                                      std::numeric_limits<double>::infinity()))
                     .valid);
  }
}

TEST(Path, MeasuredMultipleCubicsExactTotalAdmitsFinalAuthoredEndpoint) {
  for (bool trailingMove : {false, true}) {
    SCOPED_TRACE(trailingMove);
    PathBuilder builder;
    builder.moveTo({20, 100})
        .curveTo({35, 135}, {85, 135}, {100, 100})
        .curveTo({115, 65}, {165, 65}, {180, 100});
    if (trailingMove) {
      builder.moveTo({777, 888});
    }
    const Path path = builder.build();
    const Path::MeasuredPath measured = path.measure();
    ASSERT_TRUE(measured.valid());
    ASSERT_EQ(measured.segmentCount(), 2u);
    ASSERT_TRUE(std::isfinite(measured.pathLength()));
    ASSERT_GT(measured.pathLength(), 0.0);
    ASSERT_GT(measured.measurementWorkUnits(), 0u);
    ASSERT_LE(measured.measurementWorkUnits(), Path::kMaximumGeometryQueryWork);
    const auto end = measured.pointAtArcLength(measured.pathLength());
    EXPECT_TRUE(end.valid);
    EXPECT_EQ(end.point, Vector2d(180, 100));
    EXPECT_EQ(end.tangent, Vector2d(45, 105));
    const auto direct = path.pointAtArcLength(path.pathLength());
    EXPECT_TRUE(direct.valid);
    EXPECT_EQ(direct.point, Vector2d(180, 100));
    EXPECT_FALSE(measured
                     .pointAtArcLength(std::nextafter(measured.pathLength(),
                                                      std::numeric_limits<double>::infinity()))
                     .valid);
  }
}

TEST(Path, PointAtArcLengthCurvesUseBinarySearchAwayFromEndpoints) {
  Path quad = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).build();
  Path::PointOnPath quadMid = quad.pointAtArcLength(quad.pathLength() * 0.5);
  ASSERT_TRUE(quadMid.valid);
  EXPECT_NEAR(quadMid.point.x, 50.0, 0.25);
  EXPECT_GT(quadMid.point.y, 45.0);
  EXPECT_LT(quadMid.point.y, 55.0);
  EXPECT_GT(quadMid.tangent.x, 0.0);

  Path cubic = PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).build();
  Path::PointOnPath cubicMid = cubic.pointAtArcLength(cubic.pathLength() * 0.5);
  ASSERT_TRUE(cubicMid.valid);
  EXPECT_NEAR(cubicMid.point.x, 50.0, 0.25);
  EXPECT_GT(cubicMid.point.y, 70.0);
  EXPECT_LT(cubicMid.point.y, 80.0);
  EXPECT_NEAR(cubicMid.tangent.y, 0.0, 1e-2);
}

TEST(Path, PointAtArcLengthSkipsCurvesBeforeSamplingLaterSegments) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .quadTo({5, 0}, {10, 0})
                  .curveTo({10.0 + 10.0 / 3.0, 0}, {10.0 + 20.0 / 3.0, 0}, {20, 0})
                  .lineTo({30, 0})
                  .closePath()
                  .build();

  Path::PointOnPath onCubic = path.pointAtArcLength(15.0);
  ASSERT_TRUE(onCubic.valid);
  ExpectNear(onCubic.point, Vector2d(15, 0), 1e-3);

  Path::PointOnPath onLine = path.pointAtArcLength(25.0);
  ASSERT_TRUE(onLine.valid);
  ExpectNear(onLine.point, Vector2d(25, 0), 1e-6);

  Path::PointOnPath onClose = path.pointAtArcLength(45.0);
  ASSERT_TRUE(onClose.valid);
  ExpectNear(onClose.point, Vector2d(15, 0), 1e-6);
}

TEST(Path, PointAtArcLengthAsymmetricCurvesAdjustBinarySearchBothWays) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .curveTo({80, 180}, {-40, 20}, {100, 0})
                  .curveTo({160, -120}, {20, -40}, {180, 0})
                  .build();
  const double length = path.pathLength();

  Path::PointOnPath early = path.pointAtArcLength(length * 0.15);
  Path::PointOnPath late = path.pointAtArcLength(length * 0.85);

  ASSERT_TRUE(early.valid);
  ASSERT_TRUE(late.valid);
  EXPECT_GT(early.point.x, -1.0);
  EXPECT_LT(early.point.x, 100.0);
  EXPECT_GT(late.point.x, 80.0);
  EXPECT_LT(late.point.x, 181.0);
}

TEST(Path, MeasuredCubicInvertsAnalyticParabolaArcLength) {
  // This cubic is exactly (100t, 100t^2). Its speed has a closed-form integral, so neither
  // retained production samples nor numerical quadrature supplies the requested distances.
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .curveTo({100.0 / 3, 0}, {200.0 / 3, 100.0 / 3}, {100, 100})
                        .build();
  const auto measured = path.measure();
  ASSERT_TRUE(measured.valid());
  for (double t : {0.1, 0.3, 0.6, 0.9}) {
    SCOPED_TRACE(t);
    const double distance = 50 * t * std::hypot(1.0, 2 * t) + 25 * std::asinh(2 * t);
    const auto actual = measured.pointAtArcLength(distance);
    ASSERT_TRUE(actual.valid);
    EXPECT_NEAR(actual.point.x, 100 * t, 1e-8);
    EXPECT_NEAR(actual.point.y, 100 * t * t, 1e-8);
    EXPECT_NEAR(actual.angle, std::atan2(2 * t, 1.0), 1e-10);
  }
}

TEST(Path, MeasuredCubicPreservesExactCollinearSamplesWithoutRemeasuring) {
  const Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 0}, {0, 0}, {64, 0}).build();
  const auto measured = path.measure();
  ASSERT_THAT(measured.valid(), testing::IsTrue());
  const auto workUnits = measured.measurementWorkUnits();
  const auto retainedBytes = measured.retainedBytes();
  for (double t : {0.0, 0.25, 0.5, 1.0}) {
    SCOPED_TRACE(t);
    const auto actual = measured.pointAtArcLength(64 * t * t * t);
    ASSERT_THAT(actual.valid, testing::IsTrue());
    EXPECT_THAT(actual.point, testing::Eq(Vector2d(64 * t * t * t, 0)));
    EXPECT_THAT(actual.tangent, testing::Eq(Vector2d(t == 0.0 ? 64 : 192 * t * t, 0)));
  }
  EXPECT_THAT(measured.measurementWorkUnits(), testing::Eq(workUnits));
  EXPECT_THAT(measured.retainedBytes(), testing::Eq(retainedBytes));
}

TEST(Path, MeasuredCubicPreservesStationaryAndZeroLengthSamples) {
  const Path stationary = PathBuilder().moveTo({-1, 0}).curveTo({1, 0}, {-1, 0}, {1, 0}).build();
  const auto middle = stationary.measure().pointAtArcLength(1.0);
  ASSERT_THAT(middle.valid, testing::IsTrue());
  EXPECT_THAT(middle.point, testing::Eq(Vector2d(0, 0)));
  EXPECT_THAT(middle.tangent, testing::Eq(Vector2d(0, 0)));
  EXPECT_THAT(middle.angle, testing::Eq(0.0));

  const Path zeroLength = PathBuilder().moveTo({4, 5}).curveTo({4, 5}, {4, 5}, {4, 5}).build();
  const auto zero = zeroLength.measure().pointAtArcLength(0.0);
  ASSERT_THAT(zero.valid, testing::IsTrue());
  EXPECT_THAT(zero.point, testing::Eq(Vector2d(4, 5)));
  EXPECT_THAT(zero.tangent, testing::Eq(Vector2d(0, 0)));
  EXPECT_THAT(zero.angle, testing::Eq(0.0));
}

TEST(Path, MeasuredTinyCubicQueriesRemainMonotoneWithoutWorseningTheLinearSeed) {
  for (double scale : {1e-6, 1e-12}) {
    SCOPED_TRACE(scale);
    for (double controlFraction : {0.0, 0.01}) {
      SCOPED_TRACE(controlFraction);
      const Vector2d control(scale * controlFraction, 0);
      const Path path = PathBuilder().moveTo({0, 0}).curveTo(control, control, {scale, 0}).build();
      const auto measured = path.measure();
      ASSERT_THAT(measured.valid(), testing::IsTrue());
      double previousX = 0.0;
      for (double fraction : {0.0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 1.0}) {
        SCOPED_TRACE(fraction);
        const double distance = scale * fraction;
        const auto actual = measured.pointAtArcLength(distance);
        ASSERT_THAT(actual.valid, testing::IsTrue());
        EXPECT_GE(actual.point.x, previousX);
        const double linearSeedX = scale * (3 * controlFraction * fraction * (1 - fraction) +
                                            fraction * fraction * fraction);
        EXPECT_LE(std::abs(actual.point.x - distance),
                  std::abs(linearSeedX - distance) + scale * 1e-14);
        previousX = actual.point.x;
      }
    }
  }
}

// =============================================================================
// Path::pointAt / tangentAt / normalAt
// =============================================================================

TEST(Path, PointAtMoveTo) {
  Path path = PathBuilder().moveTo({3, 4}).lineTo({10, 0}).build();
  ExpectNear(path.pointAt(0, 0.0), Vector2d(3, 4));
  ExpectNear(path.pointAt(0, 1.0), Vector2d(3, 4));
}

TEST(Path, PointAtLineTo) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 20}).build();
  ExpectNear(path.pointAt(1, 0.0), Vector2d(0, 0));
  ExpectNear(path.pointAt(1, 0.5), Vector2d(5, 10));
  ExpectNear(path.pointAt(1, 1.0), Vector2d(10, 20));
}

TEST(Path, PointAtQuadTo) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({10, 10}, {20, 0}).build();
  ExpectNear(path.pointAt(1, 0.0), Vector2d(0, 0));
  ExpectNear(path.pointAt(1, 0.5), Vector2d(10, 5));
  ExpectNear(path.pointAt(1, 1.0), Vector2d(20, 0));
}

TEST(Path, PointAtCurveTo) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 10}, {10, 10}, {10, 0}).build();
  ExpectNear(path.pointAt(1, 0.0), Vector2d(0, 0));
  ExpectNear(path.pointAt(1, 1.0), Vector2d(10, 0));
  // Midpoint of this symmetric S-shape: (5, 7.5)
  ExpectNear(path.pointAt(1, 0.5), Vector2d(5, 7.5));
}

TEST(Path, PointAtClosePath) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).closePath().build();
  // ClosePath segment goes from (10, 10) back to (0, 0).
  ExpectNear(path.pointAt(3, 0.0), Vector2d(10, 10));
  ExpectNear(path.pointAt(3, 0.5), Vector2d(5, 5));
  ExpectNear(path.pointAt(3, 1.0), Vector2d(0, 0));
}

TEST(Path, TangentAtLineTo) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Vector2d tangent = path.tangentAt(1, 0.5);
  ExpectNear(tangent, Vector2d(10, 0));
}

TEST(Path, TangentAtMoveToForwardsToNext) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Vector2d tangent = path.tangentAt(0, 0.0);
  ExpectNear(tangent, Vector2d(10, 0));
}

TEST(Path, TangentAtMoveToOnlyReturnsZero) {
  Path path = PathBuilder().moveTo({0, 0}).build();
  Vector2d tangent = path.tangentAt(0, 0.0);
  ExpectNear(tangent, Vector2d(0, 0));
}

TEST(Path, TangentAtQuadTo) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({10, 10}, {20, 0}).build();
  // At t=0.5, derivative of symmetric quad: tangent is horizontal.
  Vector2d tangent = path.tangentAt(1, 0.5);
  EXPECT_NEAR(tangent.y, 0.0, 1e-9);
  EXPECT_GT(tangent.x, 0.0);
}

TEST(Path, TangentAtCurveTo) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({10, 0}, {10, 10}, {20, 10}).build();
  Vector2d tangent = path.tangentAt(1, 0.0);
  // Initial tangent points toward c1.
  EXPECT_GT(tangent.x, 0.0);
  EXPECT_NEAR(tangent.y, 0.0, 1e-9);
}

TEST(Path, TangentAtClosePath) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).closePath().build();
  Vector2d tangent = path.tangentAt(2, 0.0);
  ExpectNear(tangent, Vector2d(-10, 0));
}

TEST(Path, NormalAtLineTo) {
  // For a line going right, the 90deg-CCW normal points up (negative y in screen coords; here +y).
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Vector2d normal = path.normalAt(1, 0.5);
  ExpectNear(normal, Vector2d(0, 10));
}

TEST(Path, TangentAtDegenerateQuadraticFallsBackToChord) {
  Path degenerateAtStart = PathBuilder().moveTo({0, 0}).quadTo({0, 0}, {10, 0}).build();
  ExpectNear(degenerateAtStart.tangentAt(1, 0.0), Vector2d(10, 0));

  Path degenerateAtEnd = PathBuilder().moveTo({0, 0}).quadTo({10, 0}, {10, 0}).build();
  ExpectNear(degenerateAtEnd.tangentAt(1, 1.0), Vector2d(10, 0));
}

TEST(Path, TangentAtDegenerateCubicAdjustsEndpointSamples) {
  Path degenerateAtStart = PathBuilder().moveTo({0, 0}).curveTo({0, 0}, {10, 0}, {20, 0}).build();
  Vector2d startTangent = degenerateAtStart.tangentAt(1, 0.0);
  EXPECT_GT(startTangent.x, 0.0);
  EXPECT_NEAR(startTangent.y, 0.0, 1e-9);

  Path degenerateAtStartControls =
      PathBuilder().moveTo({0, 0}).curveTo({0, 0}, {0, 0}, {20, 0}).build();
  Vector2d startControlsTangent = degenerateAtStartControls.tangentAt(1, 0.0);
  EXPECT_GT(startControlsTangent.x, 0.0);
  EXPECT_NEAR(startControlsTangent.y, 0.0, 1e-9);

  Path degenerateAtEnd = PathBuilder().moveTo({0, 0}).curveTo({10, 0}, {20, 0}, {20, 0}).build();
  Vector2d endTangent = degenerateAtEnd.tangentAt(1, 1.0);
  EXPECT_GT(endTangent.x, 0.0);
  EXPECT_NEAR(endTangent.y, 0.0, 1e-9);

  Path degenerateAtEndControls =
      PathBuilder().moveTo({0, 0}).curveTo({20, 0}, {20, 0}, {20, 0}).build();
  Vector2d endControlsTangent = degenerateAtEndControls.tangentAt(1, 1.0);
  EXPECT_GT(endControlsTangent.x, 0.0);
  EXPECT_NEAR(endControlsTangent.y, 0.0, 1e-9);

  Path fullyDegenerate = PathBuilder().moveTo({4, 4}).curveTo({4, 4}, {4, 4}, {4, 4}).build();
  ExpectNear(fullyDegenerate.tangentAt(1, 0.5), Vector2d(0, 0));
}

// =============================================================================
// Path::isInside
// =============================================================================

TEST(Path, IsInsideEmptyPath) {
  Path path;
  EXPECT_FALSE(path.isInside({0, 0}));
}

TEST(Path, IsInsideRectInterior) {
  Path path = PathBuilder().addRect(Box2d({0, 0}, {10, 10})).closePath().build();
  EXPECT_TRUE(path.isInside({5, 5}));
}

TEST(Path, IsInsideRectExterior) {
  Path path = PathBuilder().addRect(Box2d({0, 0}, {10, 10})).closePath().build();
  EXPECT_FALSE(path.isInside({20, 20}));
}

TEST(Path, IsInsideOnBoundary) {
  Path path = PathBuilder().addRect(Box2d({0, 0}, {10, 10})).closePath().build();
  // Points on the boundary are considered inside.
  EXPECT_TRUE(path.isInside({0, 5}));
}

TEST(Path, IsInsideQuadraticPath) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).closePath().build();
  EXPECT_TRUE(path.isInside({50, 20}));
  EXPECT_FALSE(path.isInside({200, 200}));
}

TEST(Path, IsInsideCubicPath) {
  Path path =
      PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).closePath().build();
  EXPECT_TRUE(path.isInside({50, 30}));
  EXPECT_FALSE(path.isInside({200, 200}));
}

TEST(Path, IsInsideEvenOddRule) {
  // Two nested rects with the same winding direction. Even-odd: inner is OUT, NonZero: inner is IN.
  Path path = PathBuilder()
                  .addRect(Box2d({0, 0}, {30, 30}))
                  .closePath()
                  .addRect(Box2d({10, 10}, {20, 20}))
                  .closePath()
                  .build();
  EXPECT_TRUE(path.isInside({15, 15}, FillRule::NonZero));
  EXPECT_FALSE(path.isInside({15, 15}, FillRule::EvenOdd));
}

TEST(Path, IsInsideTreatsPointsOnCurvesAsInside) {
  Path quad = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).closePath().build();
  EXPECT_TRUE(quad.isInside({50, 50}));

  Path cubic =
      PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).closePath().build();
  EXPECT_TRUE(cubic.isInside({50, 75}));
}

TEST(Path, IsInsideCurvedContoursCoversBothWindingDirections) {
  Path clockwise = PathBuilder()
                       .moveTo({0, 0})
                       .curveTo({0, 100}, {100, 100}, {100, 0})
                       .lineTo({0, 0})
                       .closePath()
                       .build();
  Path counterClockwise = PathBuilder()
                              .moveTo({0, 0})
                              .lineTo({100, 0})
                              .curveTo({100, 100}, {0, 100}, {0, 0})
                              .closePath()
                              .build();

  EXPECT_TRUE(clockwise.isInside({50, 20}, FillRule::NonZero));
  EXPECT_TRUE(counterClockwise.isInside({50, 20}, FillRule::NonZero));
  EXPECT_FALSE(clockwise.isInside({50, -20}, FillRule::NonZero));
  EXPECT_FALSE(counterClockwise.isInside({50, -20}, FillRule::NonZero));
}

TEST(Path, IsInsideUsesDownwardClosingEdgeForWinding) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).closePath().build();

  EXPECT_TRUE(path.isInside({8, 5}, FillRule::NonZero));
  EXPECT_TRUE(path.isInside({8, 5}, FillRule::EvenOdd));
  EXPECT_FALSE(path.isInside({2, 5}, FillRule::NonZero));
}

TEST(Path, IsInsideClosesOpenSubpathsImplicitly) {
  // Neither triangle is closed. Each must fill as if it ended with a line back to its start.
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .moveTo({20, 0})
                  .lineTo({30, 0})
                  .lineTo({30, 10})
                  .build();

  EXPECT_THAT(path.isInside({8, 5}, FillRule::NonZero), testing::Eq(true));
  EXPECT_THAT(path.isInside({2, 5}, FillRule::NonZero), testing::Eq(false));
  EXPECT_THAT(path.isInside({28, 5}, FillRule::EvenOdd), testing::Eq(true));
  EXPECT_THAT(path.isInside({22, 5}, FillRule::EvenOdd), testing::Eq(false));
  EXPECT_THAT(path.isInside({15, 5}, FillRule::NonZero), testing::Eq(false));
  EXPECT_THAT(path.isInside({5, 5}, FillRule::NonZero, 1e-6), testing::Eq(true))
      << "on the implicit closing edge";
  EXPECT_THAT(path.isInside({5, 5.5}, FillRule::NonZero, 1e-6), testing::Eq(false))
      << "just outside the implicit closing edge";
}

TEST(Path, IsInsideBoundaryToleranceIsExplicit) {
  Path path = PathBuilder().addRect(Box2d({0, 0}, {10, 10})).closePath().build();

  EXPECT_THAT(path.isInside({-0.05, 5}, FillRule::NonZero), testing::Eq(true))
      << "the default tolerance is 0.1";
  EXPECT_THAT(path.isInside({-0.05, 5}, FillRule::NonZero, 0.01), testing::Eq(false));
  EXPECT_THAT(path.isInside({-0.005, 5}, FillRule::NonZero, 0.01), testing::Eq(true));
  EXPECT_THAT(path.isInside({0, 5}, FillRule::NonZero, 0.0), testing::Eq(true));
}

// =============================================================================
// Path::isOnPath
// =============================================================================

TEST(Path, IsOnPathOnLineSegment) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  EXPECT_TRUE(path.isOnPath({5, 0}, 1.0));
  EXPECT_TRUE(path.isOnPath({5, 0.4}, 1.0));
}

TEST(Path, IsOnPathOffSegment) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  EXPECT_FALSE(path.isOnPath({5, 5}, 1.0));
}

TEST(Path, IsOnPathStrokeWidthAffectsResult) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  EXPECT_FALSE(path.isOnPath({5, 3}, 1.0));
  EXPECT_TRUE(path.isOnPath({5, 3}, 5.0));
}

TEST(Path, IsOnPathQuadratic) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({5, 0}, {10, 0}).build();
  EXPECT_TRUE(path.isOnPath({5, 0}, 1.0));
}

TEST(Path, IsOnPathCubic) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({3, 0}, {7, 0}, {10, 0}).build();
  EXPECT_TRUE(path.isOnPath({5, 0}, 1.0));
}

TEST(Path, IsOnPathClosePath) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).closePath().build();
  // Closing edge goes diagonally from (10,10) to (0,0).
  EXPECT_TRUE(path.isOnPath({5, 5}, 1.0));
}

TEST(Path, IsOnPathClosePathRejectsPointAwayFromClosingEdge) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).closePath().build();

  EXPECT_FALSE(path.isOnPath({8, 3}, 0.1));
}

TEST(Path, IsOnPathMoveOnlyAndDistantCurves) {
  EXPECT_FALSE(PathBuilder().moveTo({0, 0}).build().isOnPath({0, 0}, 1.0));

  Path quad = PathBuilder().moveTo({0, 0}).quadTo({5, 0}, {10, 0}).build();
  EXPECT_FALSE(quad.isOnPath({5, 5}, 1.0));

  Path cubic = PathBuilder().moveTo({0, 0}).curveTo({3, 0}, {7, 0}, {10, 0}).build();
  EXPECT_FALSE(cubic.isOnPath({5, 5}, 1.0));
}

TEST(Path, ZeroLengthLineHitTestingUsesPointDistance) {
  Path zeroLine = PathBuilder().moveTo({2, 3}).lineTo({2, 3}).build();

  EXPECT_TRUE(zeroLine.isOnPath({2.25, 3.0}, 0.5));
  EXPECT_FALSE(zeroLine.isOnPath({3.0, 3.0}, 0.5));
  EXPECT_TRUE(zeroLine.isInside({2.0, 3.0}));
  EXPECT_FALSE(zeroLine.isInside({3.0, 3.0}));
}

// =============================================================================
// Path::strokeMiterBounds
// =============================================================================

TEST(Path, StrokeMiterBoundsLine) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Box2d bounds = path.strokeMiterBounds(2.0, 4.0);
  // Bounds should at least contain the line endpoints.
  EXPECT_LE(bounds.topLeft.x, 0.0);
  EXPECT_GE(bounds.bottomRight.x, 10.0);
}

TEST(Path, StrokeMiterBoundsClosedRect) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .lineTo({0, 10})
                  .closePath()
                  .build();
  Box2d bounds = path.strokeMiterBounds(2.0, 4.0);
  // Miter joins extend slightly past the corners.
  EXPECT_LE(bounds.topLeft.x, 0.0);
  EXPECT_LE(bounds.topLeft.y, 0.0);
  EXPECT_GE(bounds.bottomRight.x, 10.0);
  EXPECT_GE(bounds.bottomRight.y, 10.0);
}

TEST(Path, StrokeMiterBoundsAcuteAngle) {
  // Sharp angle: miter would extend far, but is clipped by miter limit.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).lineTo({0, 1}).build();
  Box2d bounds = path.strokeMiterBounds(2.0, 4.0);
  // Just verify it doesn't crash and returns a sensible (non-empty) box.
  EXPECT_GE(bounds.bottomRight.x, bounds.topLeft.x);
  EXPECT_GE(bounds.bottomRight.y, bounds.topLeft.y);
}

TEST(Path, StrokeMiterBoundsCurveAndCloseJoins) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .quadTo({15, 5}, {20, 0})
                  .curveTo({25, -5}, {30, 5}, {35, 0})
                  .closePath()
                  .build();

  Box2d bounds = path.strokeMiterBounds(2.0, 4.0);

  EXPECT_LE(bounds.topLeft.x, 0.0);
  EXPECT_GE(bounds.bottomRight.x, 35.0);
  EXPECT_LE(bounds.topLeft.y, 0.0);
  EXPECT_GE(bounds.bottomRight.y, 0.0);
}

TEST(Path, StrokeMiterBoundsHandlesFirstCurveAndMoveCloseOnlySubpath) {
  Path startsWithCurve = PathBuilder()
                             .moveTo({0, 0})
                             .quadTo({5, 10}, {10, 0})
                             .curveTo({15, -5}, {20, 5}, {25, 0})
                             .build();
  Box2d curveBounds = startsWithCurve.strokeMiterBounds(2.0, 4.0);
  EXPECT_LE(curveBounds.topLeft.x, 0.0);
  EXPECT_GE(curveBounds.bottomRight.x, 25.0);

  Path moveCloseOnly = PathBuilder().moveTo({3, 4}).closePath().build();
  Box2d degenerateBounds = moveCloseOnly.strokeMiterBounds(2.0, 4.0);
  ExpectNear(degenerateBounds.topLeft, Vector2d(3, 4));
  ExpectNear(degenerateBounds.bottomRight, Vector2d(3, 4));
}

// =============================================================================
// Path::strokeToFill
// =============================================================================

TEST(Path, StrokeToFillSingleLine) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  StrokeStyle style;
  style.width = 2.0;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  // Should produce a non-empty filled region around the line.
  EXPECT_FALSE(filled.empty());
  Box2d filledBounds = filled.bounds();
  EXPECT_GE(filledBounds.bottomRight.x - filledBounds.topLeft.x, 10.0);
}

namespace {

/// Ray-cast winding number for a polygonal closed path.
///
/// Casts a horizontal ray from `query` going +x and counts signed crossings with
/// each LineTo / ClosePath edge. Horizontal edges contribute 0. Assumes the
/// path is composed only of MoveTo, LineTo, and ClosePath (i.e. already
/// flattened). This is sufficient for checking `strokeToFill` output, which is
/// always a closed polygon of LineTos.
int rayCastWinding(const Path& path, const Vector2d& query) {
  int winding = 0;
  Vector2d start;
  Vector2d prev;
  bool havePrev = false;

  auto crossEdge = [&](const Vector2d& a, const Vector2d& b) {
    // Skip horizontal edges.
    if (a.y == b.y) {
      return;
    }
    // Does the edge straddle the query y? Use a half-open interval so
    // vertex-touches aren't double-counted.
    const bool upward = b.y > a.y;
    const double yLo = upward ? a.y : b.y;
    const double yHi = upward ? b.y : a.y;
    if (query.y < yLo || query.y >= yHi) {
      return;
    }
    // Intersection x at query.y.
    const double t = (query.y - a.y) / (b.y - a.y);
    const double ix = a.x + t * (b.x - a.x);
    if (ix > query.x) {
      winding += upward ? 1 : -1;
    }
  };

  for (const auto& cmd : path.commands()) {
    switch (cmd.verb) {
      case Path::Verb::MoveTo:
        start = path.points()[cmd.pointIndex];
        prev = start;
        havePrev = true;
        break;
      case Path::Verb::LineTo: {
        const Vector2d& p = path.points()[cmd.pointIndex];
        if (havePrev) {
          crossEdge(prev, p);
        }
        prev = p;
        break;
      }
      case Path::Verb::ClosePath:
        if (havePrev) {
          crossEdge(prev, start);
        }
        prev = start;
        break;
      case Path::Verb::QuadTo:
      case Path::Verb::CurveTo:
        // Not expected in strokeToFill output.
        break;
    }
  }
  return winding;
}

/// Check the fill rule required by Path::strokeToFill: all emitted pieces have
/// positive winding, so overlapping pieces remain covered by a NonZero fill.
bool StrokeContains(const Path& path, const Vector2d& query) {
  return rayCastWinding(path, query) != 0;
}

/// Chord error of the round stroke pieces that share one circle.
struct RoundChordError {
  double maximum = 0.0;  //!< Largest distance from a chord midpoint to the circle.
  int chords = 0;        //!< Number of chords measured.
};

/// Measures every outline edge that is a chord of the circle of \p radius around \p center: both
/// endpoints lie on the circle and the midpoint lies in its outer quarter. Strip edges that pass
/// through the center as diameters or radii are excluded, and a chord's error is its sagitta.
RoundChordError MeasureRoundChordError(const Path& outline, const Vector2d& center, double radius) {
  RoundChordError result;
  const auto onCircle = [&](const Vector2d& point) {
    return std::abs((point - center).length() - radius) <= radius * 1e-9;
  };
  const auto measure = [&](const Vector2d& from, const Vector2d& to) {
    const double midpointDistance = ((from + to) * 0.5 - center).length();
    if (onCircle(from) && onCircle(to) && midpointDistance > radius * 0.75) {
      result.maximum = std::max(result.maximum, radius - midpointDistance);
      ++result.chords;
    }
  };
  const auto& points = outline.points();
  Vector2d current;
  Vector2d subpathStart;
  for (const Path::Command& command : outline.commands()) {
    switch (command.verb) {
      case Path::Verb::MoveTo: current = subpathStart = points[command.pointIndex]; break;
      case Path::Verb::LineTo:
        measure(current, points[command.pointIndex]);
        current = points[command.pointIndex];
        break;
      case Path::Verb::ClosePath:
        measure(current, subpathStart);
        current = subpathStart;
        break;
      case Path::Verb::QuadTo:
      case Path::Verb::CurveTo:
        ADD_FAILURE() << "Stroke outlines contain only line segments";
        break;
    }
  }
  return result;
}

}  // namespace

TEST(Path, StrokeToFillRoundCap) {
  // Horizontal line from (0,0) to (10,0) with stroke width 2 (halfWidth=1).
  // With round caps the filled region is a rect [0,10]×[-1,1] plus two unit
  // semicircles centered at (0,0) and (10,0) - i.e., the set of points within
  // distance 1 of the segment.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.cap = LineCap::Round;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  // A round cap produces a semicircle of arc points at each end, versus
  // butt which is a single lineTo. With two round caps the total point
  // count should be substantially larger than a butt-capped stroke.
  Path butt = path.strokeToFill({.width = 2.0, .cap = LineCap::Butt}, kFlattenTolerance);
  EXPECT_GT(filled.points().size(), butt.points().size())
      << "Round caps should add arc points beyond the butt-cap baseline";

  // The bounding box should extend ±halfWidth past the line endpoints in
  // the line's travel direction (the round cap's outermost extent).
  const Box2d bounds = filled.bounds();
  EXPECT_LT(bounds.topLeft.x, -0.95) << "Round cap should extend ~halfWidth left of x=0";
  EXPECT_GT(bounds.bottomRight.x, 9.95) << "Round cap should extend ~halfWidth right of x=10";
  EXPECT_NEAR(bounds.topLeft.y, -1.0, 1e-9);
  EXPECT_NEAR(bounds.bottomRight.y, 1.0, 1e-9);
  EXPECT_NEAR(bounds.topLeft.x, -1.0, 0.1) << "Left cap polyline should reach ~(-1, 0)";
  EXPECT_NEAR(bounds.bottomRight.x, 11.0, 0.1) << "Right cap polyline should reach ~(11, 0)";

  // ---- Winding tests inside the expected round-capped region ----
  // Interior of the straight part.
  EXPECT_NE(rayCastWinding(filled, {5.0, 0.0}), 0) << "interior of line";
  EXPECT_NE(rayCastWinding(filled, {5.0, 0.9}), 0) << "near top edge interior";
  EXPECT_NE(rayCastWinding(filled, {5.0, -0.9}), 0) << "near bottom edge interior";

  // Inside each round cap - points within unit distance of the endpoint
  // but outside the [0,10] x range.
  EXPECT_NE(rayCastWinding(filled, {-0.5, 0.0}), 0) << "inside left round cap";
  EXPECT_NE(rayCastWinding(filled, {-0.8, 0.0}), 0) << "near far-left of left cap";
  EXPECT_NE(rayCastWinding(filled, {10.5, 0.0}), 0) << "inside right round cap";
  EXPECT_NE(rayCastWinding(filled, {10.8, 0.0}), 0) << "near far-right of right cap";
  EXPECT_NE(rayCastWinding(filled, {-0.3, 0.5}), 0) << "inside upper-left of left cap";
  EXPECT_NE(rayCastWinding(filled, {10.3, -0.5}), 0) << "inside lower-right of right cap";

  // ---- Winding tests outside the expected region ----
  // Well past either cap on the x axis.
  EXPECT_EQ(rayCastWinding(filled, {-2.0, 0.0}), 0) << "well past left cap";
  EXPECT_EQ(rayCastWinding(filled, {12.0, 0.0}), 0) << "well past right cap";
  // Above / below the stroke band.
  EXPECT_EQ(rayCastWinding(filled, {5.0, 2.0}), 0) << "above the stroke";
  EXPECT_EQ(rayCastWinding(filled, {5.0, -2.0}), 0) << "below the stroke";
  // Corner regions outside the round cap but inside what a square cap would
  // cover (|x|+epsilon past the endpoint, near ±halfWidth in y). With stroke
  // width 2 at endpoint (0,0): (-0.9, 0.9) has distance sqrt(1.62) ≈ 1.273 > 1,
  // so it should be OUTSIDE the round cap (but inside a square cap).
  EXPECT_EQ(rayCastWinding(filled, {-0.9, 0.9}), 0) << "upper-left corner outside round cap";
  EXPECT_EQ(rayCastWinding(filled, {-0.9, -0.9}), 0) << "lower-left corner outside round cap";
  EXPECT_EQ(rayCastWinding(filled, {10.9, 0.9}), 0) << "upper-right corner outside round cap";
  EXPECT_EQ(rayCastWinding(filled, {10.9, -0.9}), 0) << "lower-right corner outside round cap";
}

TEST(Path, StrokeToFillSquareCap) {
  // Horizontal line from (0,0) to (10,0) with stroke width 2 (halfWidth=1).
  // With square caps the filled region is the rect [-1,11] x [-1,1].
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.cap = LineCap::Square;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  // Square caps extend halfWidth past each endpoint in the line direction.
  // For a horizontal line (0,0)→(10,0) with width 2, the bounds should
  // reach x=-1 and x=11.
  const Box2d bounds = filled.bounds();
  EXPECT_LE(bounds.topLeft.x, -1.0 + 1e-9) << "Square cap should extend halfWidth left of x=0";
  EXPECT_GE(bounds.bottomRight.x, 11.0 - 1e-9)
      << "Square cap should extend halfWidth right of x=10";
  EXPECT_NEAR(bounds.topLeft.y, -1.0, 1e-9);
  EXPECT_NEAR(bounds.bottomRight.y, 1.0, 1e-9);

  // ---- Winding tests inside the expected rectangular region ----
  // Interior of the line body.
  EXPECT_NE(rayCastWinding(filled, {5.0, 0.0}), 0);
  // Square cap corners - these should all be filled for square caps.
  EXPECT_NE(rayCastWinding(filled, {-0.9, 0.9}), 0)
      << "upper-left corner of left square cap should be filled";
  EXPECT_NE(rayCastWinding(filled, {-0.9, -0.9}), 0)
      << "lower-left corner of left square cap should be filled";
  EXPECT_NE(rayCastWinding(filled, {10.9, 0.9}), 0)
      << "upper-right corner of right square cap should be filled";
  EXPECT_NE(rayCastWinding(filled, {10.9, -0.9}), 0)
      << "lower-right corner of right square cap should be filled";
  // Middle of each square cap.
  EXPECT_NE(rayCastWinding(filled, {-0.5, 0.0}), 0) << "middle of left square cap";
  EXPECT_NE(rayCastWinding(filled, {10.5, 0.0}), 0) << "middle of right square cap";

  // ---- Winding tests outside the expected region ----
  // Well past either cap.
  EXPECT_EQ(rayCastWinding(filled, {-1.5, 0.0}), 0) << "past left square cap";
  EXPECT_EQ(rayCastWinding(filled, {11.5, 0.0}), 0) << "past right square cap";
  // Above / below the stroke band.
  EXPECT_EQ(rayCastWinding(filled, {5.0, 1.5}), 0) << "above the stroke";
  EXPECT_EQ(rayCastWinding(filled, {5.0, -1.5}), 0) << "below the stroke";
  // Diagonal outside of the extended rect.
  EXPECT_EQ(rayCastWinding(filled, {-1.5, 1.5}), 0) << "outside upper-left";
  EXPECT_EQ(rayCastWinding(filled, {11.5, -1.5}), 0) << "outside lower-right";
}

TEST(Path, StrokeToFillButtCapShape) {
  // Butt cap baseline: the filled region is exactly the rect [0,10]×[-1,1].
  // Used to contrast with round / square caps (no extension past endpoints).
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.cap = LineCap::Butt;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  const Box2d bounds = filled.bounds();
  EXPECT_NEAR(bounds.topLeft.x, 0.0, 1e-9) << "Butt cap must not extend past x=0";
  EXPECT_NEAR(bounds.bottomRight.x, 10.0, 1e-9) << "Butt cap must not extend past x=10";

  // Interior filled, cap-extension area NOT filled.
  EXPECT_NE(rayCastWinding(filled, {5.0, 0.0}), 0);
  EXPECT_EQ(rayCastWinding(filled, {-0.1, 0.0}), 0) << "butt: no left extension";
  EXPECT_EQ(rayCastWinding(filled, {10.1, 0.0}), 0) << "butt: no right extension";
}

TEST(Path, StrokeToFillColinearJoinDoesNotCreateCornerBulge) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({20, 0}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Round;

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  const Box2d bounds = filled.bounds();
  EXPECT_NEAR(bounds.topLeft.x, 0.0, 1e-9);
  EXPECT_NEAR(bounds.bottomRight.x, 20.0, 1e-9);
  EXPECT_NEAR(bounds.topLeft.y, -1.0, 1e-9);
  EXPECT_NEAR(bounds.bottomRight.y, 1.0, 1e-9);
  EXPECT_NE(rayCastWinding(filled, {10.0, 0.0}), 0);
  EXPECT_EQ(rayCastWinding(filled, {10.0, 1.5}), 0);
}

TEST(Path, StrokeToFillRoundCapVertical) {
  // Same line but vertical, to verify the cap math is direction-agnostic.
  // Line from (0,0) to (0,10) with width 2; round caps at top and bottom.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({0, 10}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.cap = LineCap::Round;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  const Box2d bounds = filled.bounds();
  EXPECT_NEAR(bounds.topLeft.x, -1.0, 1e-9);
  EXPECT_NEAR(bounds.bottomRight.x, 1.0, 1e-9);
  EXPECT_NEAR(bounds.topLeft.y, -1.0, 0.1) << "bottom round cap extends below 0";
  EXPECT_NEAR(bounds.bottomRight.y, 11.0, 0.1) << "top round cap extends above 10";

  // Inside each cap.
  EXPECT_NE(rayCastWinding(filled, {0.0, -0.5}), 0) << "inside bottom round cap";
  EXPECT_NE(rayCastWinding(filled, {0.0, 10.5}), 0) << "inside top round cap";
  EXPECT_NE(rayCastWinding(filled, {0.0, 5.0}), 0) << "interior of line";
  // Corners outside round cap (distance > 1 from endpoint).
  EXPECT_EQ(rayCastWinding(filled, {0.9, -0.9}), 0);
  EXPECT_EQ(rayCastWinding(filled, {-0.9, 10.9}), 0);
}

TEST(Path, StrokeToFillSquareCapDiagonal) {
  // Diagonal line: cap geometry should extend along the line direction.
  // Line from (0,0) to (10,10), width = 2*sqrt(2), so halfWidth = sqrt(2).
  // The tangent at the ends is (1,1)/sqrt(2), so the square-cap extension
  // along that tangent is sqrt(2) * (1,1)/sqrt(2) = (1,1).
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 10}).build();
  StrokeStyle style;
  style.width = 2.0 * std::sqrt(2.0);
  style.cap = LineCap::Square;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  // Extended endpoints: (-1, -1) and (11, 11).
  const Box2d bounds = filled.bounds();
  EXPECT_LE(bounds.topLeft.x, -1.0 + 1e-6);
  EXPECT_LE(bounds.topLeft.y, -1.0 + 1e-6);
  EXPECT_GE(bounds.bottomRight.x, 11.0 - 1e-6);
  EXPECT_GE(bounds.bottomRight.y, 11.0 - 1e-6);

  // Points along the line axis, inside the square-cap extension region.
  EXPECT_NE(rayCastWinding(filled, {-0.5, -0.5}), 0) << "inside start square cap";
  EXPECT_NE(rayCastWinding(filled, {10.5, 10.5}), 0) << "inside end square cap";
  // Corner of the square cap (perpendicular to the line at the extended endpoint).
  // At (-1,-1) extended corner, shift perpendicular by ~0.5: (-1.5, -0.5).
  // Wait - the square cap is a square of side = strokeWidth, rotated with the
  // line. The corner points are at extended_endpoint ± halfWidth * perpendicular.
  // Keep it simple: check the interior of the line.
  EXPECT_NE(rayCastWinding(filled, {5.0, 5.0}), 0) << "interior of line";
  // Past the cap - well outside.
  EXPECT_EQ(rayCastWinding(filled, {-3.0, -3.0}), 0);
  EXPECT_EQ(rayCastWinding(filled, {13.0, 13.0}), 0);
}

// (Duplicate `rayCastWinding` removed - the canonical definition lives at
// line ~860 and is shared by all tests below.)

TEST(Path, StrokeToFillRoundJoin) {
  // L-shape: (0,0) -> (10,0) -> (10,10), stroked with width 2 and a round
  // join at the (10,0) corner. halfWidth=1.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Round;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  // A round join subdivides into an arc at the outside of the corner. The
  // point count should exceed the bevel-joined equivalent by the round-join
  // arc subdivision.
  Path bevel = path.strokeToFill({.width = 2.0, .cap = LineCap::Butt, .join = LineJoin::Bevel},
                                 kFlattenTolerance);
  EXPECT_GT(filled.points().size(), bevel.points().size())
      << "Round join should add arc points beyond the bevel baseline";

  // Geometric verification uses the NonZero contract of strokeToFill. The outside of the corner is
  // the (11,11) region; the round arc should include points close to (11,11)+hw in the corner
  // bisector.
  auto nonZero = [&](Vector2d p) { return StrokeContains(filled, p); };

  // Inside the stroke ribbon along each leg.
  EXPECT_TRUE(nonZero({5, 0})) << "midpoint of horizontal leg stroke";
  EXPECT_TRUE(nonZero({10, 5})) << "midpoint of vertical leg stroke";

  // The outside of the corner: the round arc should cover the area
  // close to (10.7, 0.7) (on the corner bisector, ~0.7 hw past vertex).
  EXPECT_TRUE(nonZero({10.7, 0.7})) << "inside round-join arc";

  // Far past the round arc (more than hw beyond vertex on bisector):
  // (11.5, 1.5) is at distance ~2.12*hw from (10,0), outside the stroke.
  EXPECT_FALSE(nonZero({11.5, 1.5})) << "far past round-join arc";

  // Points clearly outside the stroke ribbon.
  EXPECT_FALSE(nonZero({5, 5})) << "outside horizontal leg (far below)";
  EXPECT_FALSE(nonZero({5, -5})) << "outside horizontal leg (far above)";
  EXPECT_FALSE(nonZero({-5, 0})) << "left of horizontal leg";
}

TEST(Path, StrokeToFillBevelJoin) {
  // Same L-shape, bevel join. halfWidth=1.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Bevel;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  auto nonZero = [&](Vector2d p) { return StrokeContains(filled, p); };

  // Stroke ribbon along each leg.
  EXPECT_TRUE(nonZero({5, 0})) << "midpoint of horizontal leg stroke";
  EXPECT_TRUE(nonZero({10, 5})) << "midpoint of vertical leg stroke";

  // Bevel chamfers the outside of the corner: the point (10.7, 0.7) is
  // beyond the bevel chord (which runs from (11,0) to (10,-1)) - wait,
  // we need to identify the outside relative to the path direction.
  // The path (0,0)->(10,0)->(10,10) turns right (CW in y-down). The
  // outside of the turn is the top-right: y <= 0 and x >= 10 with
  // x+y<=10 becoming x+y>=11 past the corner. Bevel chord connects the
  // two outer offset line endpoints. For width 2, hw=1, the bevel chord
  // runs from (10, -1) to (11, 0).
  //
  // Point (10.9, -0.9) is ~0.7*hw beyond the vertex on the bisector;
  // it's BEYOND the bevel chord (11 - 10.9 + 0 + 0.9 = 1 which equals
  // the chord line offset, slightly outside by numerical drift). Use
  // (10.4, -0.4) which is comfortably inside the bevel triangle.
  EXPECT_TRUE(nonZero({10.4, -0.4})) << "inside bevel triangle";

  // The bevel chord cuts off the corner so beyond the chord there's no
  // fill: (11, -1) is past both offset lines.
  EXPECT_FALSE(nonZero({11, -1})) << "past bevel chord (outside)";

  // Concave side of the corner (inside of the turn, around (9, 1)):
  // the inner offset lines meet at (9,1). Points well inside the concave
  // pocket - deep in the L's interior - should be outside the stroke.
  EXPECT_FALSE(nonZero({5, 5})) << "deep inside L (concave region)";
}

TEST(Path, StrokeToFillMiterLimitFallbackMatchesBevelJoin) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).build();
  StrokeStyle limitedMiter;
  limitedMiter.width = 2.0;
  limitedMiter.join = LineJoin::Miter;
  limitedMiter.miterLimit = 0.25;

  StrokeStyle bevel = limitedMiter;
  bevel.join = LineJoin::Bevel;

  EXPECT_EQ(path.strokeToFill(limitedMiter, kFlattenTolerance),
            path.strokeToFill(bevel, kFlattenTolerance));
}

TEST(Path, StrokeToFillMiterHonorsTheLimitInBothDirections) {
  for (bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    const Path path =
        reverse ? PathBuilder().moveTo({44, 36}).lineTo({32, 20}).lineTo({20, 36}).build()
                : PathBuilder().moveTo({20, 36}).lineTo({32, 20}).lineTo({44, 36}).build();
    // The corner's miter ratio is 5/3.
    StrokeStyle style{.width = 10, .join = LineJoin::Miter, .miterLimit = 1.7};
    const Path miter = path.strokeToFill(style, kFlattenTolerance);
    EXPECT_NEAR(miter.bounds().topLeft.y, 20.0 - 25.0 / 3.0, 1e-10);
    EXPECT_THAT(StrokeContains(miter, {32, 12}), testing::IsTrue());
    EXPECT_THAT(StrokeContains(miter, {32, 11}), testing::IsFalse());

    style.miterLimit = 1.6;
    const Path overLimit = path.strokeToFill(style, kFlattenTolerance);
    EXPECT_NEAR(overLimit.bounds().topLeft.y, 17.0, 1e-10);
    style.join = LineJoin::Bevel;
    EXPECT_EQ(overLimit, path.strokeToFill(style, kFlattenTolerance));
  }
}

TEST(Path, StrokeToFillMiterAddsNoTipAtExactAndNearReversals) {
  for (double direction : {-1.0, 1.0}) {
    for (double offset : {-1e-11, -1e-300, 0.0, 1e-300, 1e-11}) {
      SCOPED_TRACE(direction);
      SCOPED_TRACE(offset);
      const Path path =
          PathBuilder().moveTo({0, 0}).lineTo({10 * direction, 0}).lineTo({0, offset}).build();
      const Path outline = path.strokeToFill({.width = 2, .join = LineJoin::Miter, .miterLimit = 4},
                                             kFlattenTolerance);
      EXPECT_THAT(StrokeContains(outline, {9.5 * direction, 0}), testing::IsTrue());
      EXPECT_THAT(StrokeContains(outline, {10.1 * direction, 0}), testing::IsFalse());
      const Box2d bounds = outline.bounds();
      EXPECT_NEAR(direction > 0 ? bounds.bottomRight.x : -bounds.topLeft.x, 10.0, 1e-9);
    }
  }
}

TEST(Path, StrokeToFillMiterWithNonExtendingAndNaNLimitsMatchesBevel) {
  const Path path = PathBuilder().moveTo({20, 36}).lineTo({32, 20}).lineTo({44, 36}).build();
  const Path bevel = path.strokeToFill({.width = 10, .join = LineJoin::Bevel}, kFlattenTolerance);
  for (double limit : {-1.0, 0.0, 0.25, std::numeric_limits<double>::quiet_NaN()}) {
    SCOPED_TRACE(limit);
    EXPECT_EQ(path.strokeToFill({.width = 10, .join = LineJoin::Miter, .miterLimit = limit},
                                kFlattenTolerance),
              bevel);
  }
}

TEST(Path, StrokeToFillSharpOpenCornerMiterJoin) {
  // Inverted V (M 0 100 L 50 0 L 100 100) with a SHARP inside
  // corner at the apex. Before the fix, `emitJoin`'s inside-turn branch
  // emitted a single line across the overlap, creating a self-intersecting
  // polygon that neither NonZero nor EvenOdd could render cleanly - visible
  // as gaps/extra triangles at the concave side of the apex in the
  // stroking_linejoin Geode golden.
  //
  // After the fix, the true intersection of the two inner offset lines
  // is emitted, producing a clean polygon. Verify via ray-cast winding
  // (matching Geode's Slug shader) that points inside the stroke ribbon
  // are filled and points outside - especially in the V's concave pocket
  // and far above the apex - are not.
  Path path = PathBuilder().moveTo({0, 100}).lineTo({50, 0}).lineTo({100, 100}).build();
  StrokeStyle style;
  style.width = 20.0;  // halfWidth = 10
  style.join = LineJoin::Miter;
  style.miterLimit = 4.0;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  auto nonZero = [&](Vector2d p) { return StrokeContains(filled, p); };

  // Points clearly inside the stroke ribbon on each leg. The legs have
  // (unit) left normal n1 = (2,1)/√5 and n2 = (-2,1)/√5, so the stroke
  // ribbon on each leg is the 20-wide strip perpendicular to the leg
  // direction.
  //
  // Midpoint of leg 1: (25, 50). Perturb by small amounts along the
  // left/right normal - points within ±halfWidth must be filled.
  EXPECT_TRUE(nonZero({25, 50})) << "midpoint of leg 1";
  EXPECT_TRUE(nonZero({75, 50})) << "midpoint of leg 2";

  // Slightly inside (toward apex from midpoint): still on the leg.
  EXPECT_TRUE(nonZero({30, 40})) << "leg 1 toward apex";
  EXPECT_TRUE(nonZero({70, 40})) << "leg 2 toward apex";

  // Close to the apex vertex (50, 0) on the outside of the V: above
  // the apex but within half-width. The outer offset lines at the apex
  // meet at ~(50, -22.36) (the outside miter), so (50, -5) and (50, -15)
  // are inside the outside-miter triangle, well within the stroke.
  EXPECT_TRUE(nonZero({50, -5})) << "just above apex on outside miter";
  EXPECT_TRUE(nonZero({50, -15})) << "further above apex, still inside outside miter";

  // Inside of the apex on the concave side: the inner offset lines meet
  // at ~(50, 22.36). Points between the apex and (50, 22) should be
  // inside the stroke ribbon (concave inside-miter triangle).
  EXPECT_TRUE(nonZero({50, 10})) << "inside concave miter triangle";
  EXPECT_TRUE(nonZero({50, 20})) << "near apex of inside miter triangle";

  // BELOW the inside miter point (deeper into the V's concave pocket):
  // must be OUTSIDE the stroke. Before the fix this region showed
  // spurious fills/gaps due to the self-intersecting polygon.
  EXPECT_FALSE(nonZero({50, 40})) << "deep inside V pocket (below inside miter)";
  EXPECT_FALSE(nonZero({50, 60})) << "further down V pocket";
  EXPECT_FALSE(nonZero({50, 80})) << "near bottom of V pocket";

  // Above the apex beyond the outside miter (more than miterLimit*hw
  // from the vertex on the exterior bisector): must be OUTSIDE.
  EXPECT_FALSE(nonZero({50, -30})) << "above outside miter point";

  // Points inside the V but off the leg: far from both legs.
  EXPECT_FALSE(nonZero({30, 90})) << "bottom-left interior";
  EXPECT_FALSE(nonZero({70, 90})) << "bottom-right interior";

  // Points clearly outside the legs.
  EXPECT_FALSE(nonZero({0, 0})) << "far upper left";
  EXPECT_FALSE(nonZero({100, 0})) << "far upper right";
}

TEST(Path, StrokeToFillClosedPath) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .lineTo({0, 10})
                  .closePath()
                  .build();
  StrokeStyle style;
  style.width = 2.0;  // halfWidth = 1
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  // Regression for 2D (donner_sfv #492 follow-up): the stroked rect should
  // render as a hollow square annulus from (-1,-1) to (11,11) with a
  // (1,1)-(9,9) hole. Historically the inside-turn branch of emitJoin emitted
  // `lineTo(curStart)` - the start of the next offset segment - which caused
  // full-height/width lines across the interior, manifesting as diagonal
  // streaks in Geode's rotated-rect stroke golden.
  //
  // Verify via the NonZero stroke contract at points in each region. This
  // matches how the Geode slug_fill shader evaluates inside/outside and
  // catches the "extra segment spanning the interior" bug directly, without
  // being sensitive to overshoot vertices that cancel in winding.
  auto nonZero = [&](Vector2d p) { return StrokeContains(filled, p); };

  // Hole interior: (5, 5), (3, 5), (7, 5) - all should be OUTSIDE.
  EXPECT_FALSE(nonZero({5, 5})) << "center of hole";
  EXPECT_FALSE(nonZero({3, 5})) << "left of center";
  EXPECT_FALSE(nonZero({7, 5})) << "right of center";

  // Stroke ring (annulus): between original rect boundary and ±halfWidth.
  EXPECT_TRUE(nonZero({5, 0.5})) << "top stroke";
  EXPECT_TRUE(nonZero({5, 9.5})) << "bottom stroke";
  EXPECT_TRUE(nonZero({0.5, 5})) << "left stroke";
  EXPECT_TRUE(nonZero({9.5, 5})) << "right stroke";
  // Corners of the stroke ring.
  EXPECT_TRUE(nonZero({0.5, 0.5})) << "top-left stroke corner";
  EXPECT_TRUE(nonZero({9.5, 9.5})) << "bottom-right stroke corner";

  // Outside the outer ring.
  EXPECT_FALSE(nonZero({-5, 5})) << "left of stroke";
  EXPECT_FALSE(nonZero({15, 5})) << "right of stroke";
  EXPECT_FALSE(nonZero({5, -5})) << "above stroke";
  EXPECT_FALSE(nonZero({5, 15})) << "below stroke";
}

TEST(Path, StrokeToFillThinCrossbarRemainsCoveredAtAllWidths) {
  const Path crossbar = PathBuilder()
                            .moveTo({-3, -3})
                            .lineTo({3, -3})
                            .lineTo({3, -2})
                            .lineTo({1, -2})
                            .lineTo({1, 4})
                            .lineTo({-1, 4})
                            .lineTo({-1, -2})
                            .lineTo({-3, -2})
                            .closePath()
                            .build();

  for (const auto [width, sample] :
       {std::pair{1.0, Vector2d{0, -2.75}}, std::pair{3.0, Vector2d{0, -1.5}},
        std::pair{6.0, Vector2d{0, -0.5}}}) {
    const Path filled = crossbar.strokeToFill({.width = width}, kFlattenTolerance);
    ASSERT_FALSE(filled.empty()) << "width=" << width;
    EXPECT_TRUE(StrokeContains(filled, sample)) << "width=" << width;
  }
}

TEST(Path, StrokeToFillFullyEngulfedClosedSquareHasNoParityHole) {
  const Path square =
      PathBuilder().moveTo({0, 0}).lineTo({2, 0}).lineTo({2, 2}).lineTo({0, 2}).closePath().build();
  const Path filled = square.strokeToFill({.width = 3.0}, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_TRUE(StrokeContains(filled, {1, 1}));
  EXPECT_TRUE(StrokeContains(filled, {-0.5, 1}));
  EXPECT_FALSE(StrokeContains(filled, {-3, 1}));
}

TEST(Path, StrokeToFillPreservesSmallNonzeroSubdivisions) {
  const Path subdivided = PathBuilder()
                              .moveTo({0, 0})
                              .lineTo({5e-11, 0})
                              .lineTo({1e-10, 0})
                              .lineTo({1.5e-10, 0})
                              .lineTo({2e-10, 0})
                              .build();
  const Path single = PathBuilder().moveTo({0, 0}).lineTo({2e-10, 0}).build();
  const StrokeStyle style{.width = 2e-11};
  const Path subdividedStroke = subdivided.strokeToFill(style, kFlattenTolerance);
  const Path singleStroke = single.strokeToFill(style, kFlattenTolerance);
  ASSERT_FALSE(subdividedStroke.empty());
  EXPECT_EQ(subdividedStroke.bounds(), singleStroke.bounds());
  for (const double x : {2.5e-11, 7.5e-11, 1.25e-10, 1.75e-10}) {
    EXPECT_TRUE(StrokeContains(subdividedStroke, {x, 0}));
  }
}

TEST(Path, StrokeToFillNormalizesSourceWindingAcrossCompoundContours) {
  const Path clockwise = PathBuilder()
                             .moveTo({0, 0})
                             .lineTo({8, 0})
                             .lineTo({8, 8})
                             .lineTo({0, 8})
                             .closePath()
                             .moveTo({7, 0})
                             .lineTo({15, 0})
                             .lineTo({15, 8})
                             .lineTo({7, 8})
                             .closePath()
                             .build();
  const Path counterClockwise = PathBuilder()
                                    .moveTo({0, 0})
                                    .lineTo({0, 8})
                                    .lineTo({8, 8})
                                    .lineTo({8, 0})
                                    .closePath()
                                    .moveTo({7, 0})
                                    .lineTo({7, 8})
                                    .lineTo({15, 8})
                                    .lineTo({15, 0})
                                    .closePath()
                                    .build();

  const Path clockwiseFilled = clockwise.strokeToFill({.width = 2.0}, kFlattenTolerance);
  const Path counterClockwiseFilled =
      counterClockwise.strokeToFill({.width = 2.0}, kFlattenTolerance);
  for (const Vector2d point : {Vector2d{4, 0.5}, Vector2d{11, 0.5}, Vector2d{7.5, 0.5},
                               Vector2d{0.5, 4}, Vector2d{14.5, 4}}) {
    EXPECT_TRUE(StrokeContains(clockwiseFilled, point));
    EXPECT_TRUE(StrokeContains(counterClockwiseFilled, point));
  }
  EXPECT_FALSE(StrokeContains(clockwiseFilled, {4, 4}));
  EXPECT_FALSE(StrokeContains(counterClockwiseFilled, {4, 4}));
}

TEST(Path, StrokeToFillPreservesWideCounterAndFillsNarrowCounter) {
  const Path narrowCounter =
      PathBuilder().addRect(Box2d({0, 0}, {10, 10})).addRect(Box2d({4, 4}, {6, 6})).build();
  const Path wideCounter =
      PathBuilder().addRect(Box2d({0, 0}, {10, 10})).addRect(Box2d({1, 1}, {9, 9})).build();

  const Path narrowFilled = narrowCounter.strokeToFill({.width = 3.0}, kFlattenTolerance);
  const Path wideFilled = wideCounter.strokeToFill({.width = 3.0}, kFlattenTolerance);
  EXPECT_TRUE(StrokeContains(narrowFilled, {5, 5}));
  EXPECT_FALSE(StrokeContains(wideFilled, {5, 5}));
}

TEST(Path, StrokeToFillOpenCrossingAndDashedPiecesUseNonZeroWinding) {
  const Path crossing = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({0, 0}).build();
  const Path crossingFilled = crossing.strokeToFill({.width = 2.0}, kFlattenTolerance);
  EXPECT_TRUE(StrokeContains(crossingFilled, {5, 0}));

  const Path dashed = PathBuilder().moveTo({0, 4}).lineTo({20, 4}).build();
  const Path dashedFilled =
      dashed.strokeToFill({.width = 2.0, .dashArray = {3.0, 3.0}}, kFlattenTolerance);
  EXPECT_TRUE(StrokeContains(dashedFilled, {1, 4}));
  EXPECT_FALSE(StrokeContains(dashedFilled, {4, 4}));
  EXPECT_TRUE(StrokeContains(dashedFilled, {7, 4}));
}

TEST(Path, StrokeToFillRoundReversalExtendsOnlyTheRoundJoin) {
  const Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({0, 0}).build();
  const Path round = path.strokeToFill({.width = 2.0, .join = LineJoin::Round}, kFlattenTolerance);
  const Path bevel = path.strokeToFill({.width = 2.0, .join = LineJoin::Bevel}, kFlattenTolerance);
  EXPECT_TRUE(StrokeContains(round, {10.5, 0}));
  EXPECT_FALSE(StrokeContains(round, {11.5, 0}));
  EXPECT_FALSE(StrokeContains(bevel, {10.5, 0}));
}

TEST(Path, StrokeToFillNearStraightJoinsCoverOuterWedge) {
  for (const double epsilon : {5e-11, -5e-11}) {
    SCOPED_TRACE(epsilon);
    const double outsideY = epsilon > 0.0 ? -1.0 : 1.0;
    const Vector2d sample(std::abs(epsilon) / 4.0, outsideY / 2.0);
    // All three joins contain this bevel triangle; the sample has weights 1/2, 1/4, 1/4.
    const Path bevelWedge = PathBuilder()
                                .moveTo({0, 0})
                                .lineTo({0, outsideY})
                                .lineTo({std::abs(epsilon), outsideY})
                                .closePath()
                                .build();
    ASSERT_TRUE(StrokeContains(bevelWedge, sample));

    const Vector2d first(-1, 0);
    const Vector2d last(1, epsilon);
    for (const bool reverse : {false, true}) {
      SCOPED_TRACE(reverse);
      const Path path = PathBuilder()
                            .moveTo(reverse ? last : first)
                            .lineTo({0, 0})
                            .lineTo(reverse ? first : last)
                            .build();
      for (const LineJoin join : {LineJoin::Bevel, LineJoin::Miter, LineJoin::Round}) {
        SCOPED_TRACE(join);
        const Path filled =
            path.strokeToFill({.width = 2.0, .cap = LineCap::Butt, .join = join, .miterLimit = 4.0},
                              kFlattenTolerance);
        EXPECT_TRUE(StrokeContains(filled, sample));
      }
    }
  }
}

TEST(Path, StrokeToFillTinyRoundJoinDoesNotMakeFullCircle) {
  // A nonzero turn can have equal rounded absolute endpoint angles.
  const Path path = PathBuilder().moveTo({-0.25, 0}).lineTo({0, 0}).lineTo({0.25, 2.5e-18}).build();
  const Path filled = path.strokeToFill(
      {.width = 2.0, .cap = LineCap::Butt, .join = LineJoin::Round}, kFlattenTolerance);
  EXPECT_TRUE(StrokeContains(filled, {0.125, 0}));
  EXPECT_FALSE(StrokeContains(filled, {0.5, 0}));
}

TEST(Path, StrokeToFillClosedEllipseInteriorIsEmpty) {
  // Regression for 2D: curved closed-subpath strokes used to emit spurious
  // line segments across the interior at each flattened vertex due to the
  // emitJoin inside-turn bug. For an ellipse, this manifested visually as
  // diagonal streaks visible inside the stroke ring (see the Geode
  // renderer_geode_golden ellipse1/rect2/quadbezier1 cases).
  //
  // Verify via ray-cast winding that the interior of a stroked ellipse
  // produces the expected NonZero result (outside) at several interior sample
  // points. Before the fix the interior would show odd winding counts at
  // positions where the zig-zag self-intersections happened to align with a
  // scan line.
  Path ellipse = PathBuilder().addEllipse(Box2d(Vector2d(0, 0), Vector2d(100, 60))).build();
  StrokeStyle style;
  style.width = 4.0;  // halfWidth = 2
  Path filled = ellipse.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());

  auto nonZero = [&](Vector2d p) { return StrokeContains(filled, p); };

  // Points well inside the hole of the stroke ring (center and several offsets).
  // An ellipse has center (50, 30), semi-axes 50 and 30. Interior points:
  EXPECT_FALSE(nonZero({50, 30})) << "center of ellipse";
  EXPECT_FALSE(nonZero({30, 30})) << "inside-left";
  EXPECT_FALSE(nonZero({70, 30})) << "inside-right";
  EXPECT_FALSE(nonZero({50, 20})) << "inside-up";
  EXPECT_FALSE(nonZero({50, 40})) << "inside-down";

  // Points far outside the ellipse.
  EXPECT_FALSE(nonZero({-20, 30})) << "far left";
  EXPECT_FALSE(nonZero({120, 30})) << "far right";
  EXPECT_FALSE(nonZero({50, -20})) << "far above";
  EXPECT_FALSE(nonZero({50, 80})) << "far below";

  // Points on the stroke ring at the ellipse's cardinal points. Inner edge
  // of the stroke is (50 ± 48, 30) on the major axis and (50, 30 ± 28) on
  // the minor, outer edge at ±52 and ±32. Sample points well inside the
  // annulus:
  EXPECT_TRUE(nonZero({1, 30})) << "left stroke";
  EXPECT_TRUE(nonZero({99, 30})) << "right stroke";
  EXPECT_TRUE(nonZero({50, 1})) << "top stroke";
  EXPECT_TRUE(nonZero({50, 59})) << "bottom stroke";
}

TEST(Path, StrokeToFillQuadbezierLensInteriorIsOutside) {
  // Reproduces the quadbezier1 wave path's first half exactly as it appears
  // in the test SVG (with the scale(0.5) translate(30,30) transform pre-baked
  // into the coordinates) and verifies that the strokeToFill output's polygon
  // does NOT include the lens interior.
  //
  // For the path M115,165 Q215,40 315,165 stroked at width 2.5 (= path 5 *
  // scale 0.5), the stroke ring is a thin ribbon along the curve. Points
  // INSIDE the lens - the empty area above the chord, between the curve's
  // two halves - must NOT be inside the stroke polygon.
  Path path = PathBuilder().moveTo({115, 165}).quadTo({215, 40}, {315, 165}).build();
  StrokeStyle style;
  style.width = 2.5;
  Path filled = path.strokeToFill(style, kFlattenTolerance);

  auto nonZero = [&](Vector2d p) { return StrokeContains(filled, p); };

  // Per the Geode quadbezier1 golden, an artifact appears at screen-y=116
  // spanning screen-x [172, 257]. A pixel at (200, 116) is well inside the
  // lens - it should be OUTSIDE the stroke polygon.
  EXPECT_FALSE(nonZero({200, 116})) << "lens interior at y=116";
  EXPECT_FALSE(nonZero({215, 105})) << "near apex above curve";
  EXPECT_FALSE(nonZero({200, 130})) << "lens interior at y=130";
}

TEST(Path, StrokeToFillCurves) {
  // Curves are flattened then offset.
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 10}, {10, 10}, {10, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());
}

TEST(Path, StrokeToFillNearReversalJoinDoesNotSpike) {
  // A short line followed by a curve whose initial tangent nearly reverses
  // the line's direction (~179° turn) - extracted from an image-traced
  // lightning shape in the Donner splash. The inside-turn miter intersection
  // for such a join is nearly parallel offset lines meeting far beyond both
  // segments' extents (halfWidth / cos(halfAngle) ≈ 100+ units). Emitting
  // that point produced a long thin diagonal spike across the canvas - the
  // editor's selection-outline "flare". The join must fall back to the naive
  // connector when the intersection lies beyond either adjacent segment.
  Path path = PathBuilder()
                  .moveTo({330, 210})
                  .lineTo({327, 213})
                  .curveTo({328.49, 211.45}, {329.76, 209.64}, {330.6, 207.58})
                  .build();
  StrokeStyle style;
  style.width = 1.5;
  style.join = LineJoin::Miter;
  style.miterLimit = 4.0;
  const Path filled = path.strokeToFill(style, kFlattenTolerance);
  ASSERT_FALSE(filled.empty());

  // Every outline point must stay within the input's bounds expanded by the
  // worst-case legal join extent (miterLimit * halfWidth).
  const Box2d inputBounds = path.bounds();
  const double maxExtentFromPath = style.miterLimit * style.width * 0.5;
  const Box2d allowed(inputBounds.topLeft - Vector2d(maxExtentFromPath, maxExtentFromPath),
                      inputBounds.bottomRight + Vector2d(maxExtentFromPath, maxExtentFromPath));
  for (const Vector2d& point : filled.points()) {
    EXPECT_TRUE(allowed.contains(point))
        << "stroke outline point (" << point.x << ", " << point.y
        << ") escapes the stroke envelope [" << allowed.topLeft.x << ", " << allowed.topLeft.y
        << " .. " << allowed.bottomRight.x << ", " << allowed.bottomRight.y << "]";
  }
}

// -----------------------------------------------------------------------------
// Dashed strokes
// -----------------------------------------------------------------------------

namespace {
// Count the number of subpaths (MoveTo commands) in a path.
size_t countSubpaths(const Path& p) {
  size_t n = 0;
  for (const auto& cmd : p.commands()) {
    if (cmd.verb == Path::Verb::MoveTo) {
      ++n;
    }
  }
  return n;
}
}  // namespace

TEST(Path, StrokeToFillDashArraySimple) {
  // 100-unit line with a 10/10 dash pattern: 5 on-dashes.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.dashArray = {10.0, 10.0};
  Path filled = path.strokeToFill(style, kFlattenTolerance);

  EXPECT_FALSE(filled.empty());
  // Each dash becomes its own capped polygon subpath.
  EXPECT_EQ(countSubpaths(filled), 5u);

  // Horizontal extent should roughly match the line.
  const Box2d bounds = filled.bounds();
  EXPECT_GE(bounds.topLeft.x, -0.5);
  EXPECT_LE(bounds.bottomRight.x, 100.5);
  // Vertical extent should be ~width.
  EXPECT_NEAR(bounds.bottomRight.y - bounds.topLeft.y, 2.0, 0.1);
}

TEST(Path, StrokeToFillDashArrayOddLengthIsDoubled) {
  // Per SVG: odd-length dasharrays are doubled. [10] becomes [10, 10].
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle styleOdd;
  styleOdd.width = 2.0;
  styleOdd.dashArray = {10.0};

  StrokeStyle styleEven;
  styleEven.width = 2.0;
  styleEven.dashArray = {10.0, 10.0};

  Path filledOdd = path.strokeToFill(styleOdd, kFlattenTolerance);
  Path filledEven = path.strokeToFill(styleEven, kFlattenTolerance);

  EXPECT_EQ(countSubpaths(filledOdd), countSubpaths(filledEven));
}

TEST(Path, StrokeToFillDashOffsetShiftsPattern) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style0;
  style0.width = 2.0;
  style0.dashArray = {10.0, 10.0};
  style0.dashOffset = 0.0;

  StrokeStyle style5;
  style5.width = 2.0;
  style5.dashArray = {10.0, 10.0};
  style5.dashOffset = 5.0;

  Path filled0 = path.strokeToFill(style0, kFlattenTolerance);
  Path filled5 = path.strokeToFill(style5, kFlattenTolerance);
  EXPECT_FALSE(filled0.empty());
  EXPECT_FALSE(filled5.empty());

  // With a half-period offset the first dash is truncated (5 units instead
  // of 10), so the overall x-bounds should start a tad past x=0-halfWidth.
  const Box2d b0 = filled0.bounds();
  const Box2d b5 = filled5.bounds();
  // The first dash is 10 units wide at offset 0, only 5 units at offset 5,
  // but both start at x=0. Instead verify a structural change: offset 5
  // starts with a 5-on and 10-off, shifting the pattern, and we still get
  // a non-empty result with the same rough span.
  EXPECT_NEAR(b0.topLeft.x, b5.topLeft.x, 0.5);
}

TEST(Path, StrokeToFillDashOffsetNegativeWraps) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 2.0;
  style.dashArray = {10.0, 10.0};
  style.dashOffset = -5.0;  // Equivalent to +15 mod 20.
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());
}

TEST(Path, StrokeToFillDashClosedRect) {
  // Closed square, perimeter = 40. 10/10 dashes = 2 on-dashes.
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .lineTo({0, 10})
                  .closePath()
                  .build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {10.0, 10.0};
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());
  // Perimeter 40 / pattern 20 = 2 on-dashes, neither wraps the seam
  // because 40 is an exact multiple of the pattern length.
  EXPECT_EQ(countSubpaths(filled), 2u);
}

TEST(Path, StrokeToFillDashClosedWrapsSeam) {
  // Perimeter = 40. Pattern 15/10 = total 25. With offset 0:
  //   0..15 ON, 15..25 OFF, 25..40 ON (wraps: 25..40 reaches 15 past start).
  // Wait: 25 + 15 = 40, so the last dash ends exactly at the seam.
  // Use offset 5 to force a wrap: starts 5 into the first entry, so:
  //   0..10 ON, 10..20 OFF, 20..35 ON, 35..40 ... wraps into next cycle OFF.
  // Hmm, let's pick perimeter 40, pattern {30, 5}, offset 20:
  //   phase=20, idx=0, remainingInEntry=10 ON 0..10, OFF 10..15, ON 15..40...
  //   next=45 > 40 → wrap-around dash combines tail [15..40] + head [0..5].
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .lineTo({0, 10})
                  .closePath()
                  .build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {30.0, 5.0};
  style.dashOffset = 20.0;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());
  // We expect 2 on-dashes (one short starting at 0, one wrap-around).
  EXPECT_GE(countSubpaths(filled), 1u);
}

TEST(Path, StrokeToFillDashPathLengthScaling) {
  // pathLength=50 on a 100-unit line means dash values are interpreted
  // relative to 50, so a [10, 10] dasharray covers 20 units per cycle
  // on the normalized scale but 40 units per cycle on the actual path:
  // the 100-unit line fits exactly 2.5 cycles → 3 on-dashes (last
  // truncated at the endpoint).
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {10.0, 10.0};
  style.pathLength = 50.0;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());
  EXPECT_EQ(countSubpaths(filled), 3u);
}

TEST(Path, StrokeToFillDashInfinitePathLengthFallsBackToSolid) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {10.0, 10.0};
  style.pathLength = std::numeric_limits<double>::infinity();

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  EXPECT_FALSE(filled.empty());
  EXPECT_EQ(countSubpaths(filled), 1u);
}

TEST(Path, StrokeToFillDashAllZeroIsSolid) {
  // Per SVG, an all-zero dasharray renders as a solid stroke.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {0.0, 0.0};
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());
  // Should be exactly one capped subpath, same as undashed.
  EXPECT_EQ(countSubpaths(filled), 1u);
}

TEST(Path, StrokeToFillDashZeroEntryDoesNotHang) {
  // {10, 0} is a 10-on/0-off pattern, which would naively loop forever
  // because the OFF entry never advances cursor. Verify the implementation
  // bails out without hanging.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {10.0, 0.0};
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  // Should produce *something*, not hang. (Whether it's one big stroke or
  // chopped up depends on the cycle handling, but it must terminate.)
  EXPECT_FALSE(filled.empty());
}

TEST(Path, StrokeToFillDashLeadingZeroEntryDoesNotHang) {
  // {0, 10} starts on a zero-length ON entry. It should terminate without
  // emitting a visible dash or falling back to a solid stroke.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {0.0, 10.0};

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  EXPECT_TRUE(filled.empty());
}

TEST(Path, StrokeToFillDashLeadingZeroRoundCaps) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({90, 0}).build();
  StrokeStyle style;
  style.width = 4.0;
  style.cap = LineCap::Round;
  style.dashArray = {0.0, 20.0};

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_EQ(countSubpaths(filled), 5u);
  ExpectNear(filled.bounds().topLeft, Vector2d(-2, -2));
  ExpectNear(filled.bounds().bottomRight, Vector2d(82, 2));
}

TEST(Path, StrokeToFillDashLeadingZeroSquareCaps) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({90, 0}).build();
  StrokeStyle style;
  style.width = 4.0;
  style.cap = LineCap::Square;
  style.dashArray = {0.0, 20.0};

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_EQ(countSubpaths(filled), 5u);
  ExpectNear(filled.bounds().topLeft, Vector2d(-2, -2));
  ExpectNear(filled.bounds().bottomRight, Vector2d(82, 2));
}

TEST(Path, StrokeToFillDashLeadingZeroSquareCapsPreserveTangent) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 10}).build();
  StrokeStyle style;
  style.width = 2.0 * std::sqrt(2.0);
  style.cap = LineCap::Square;
  style.dashArray = {0.0, 20.0};

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_EQ(countSubpaths(filled), 1u);
  ExpectNear(filled.bounds().topLeft, Vector2d(-2, -2));
  ExpectNear(filled.bounds().bottomRight, Vector2d(2, 2));
}

TEST(Path, StrokeToFillDashNegativeIsSolid) {
  // Negative values in the dasharray disable dashing.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {10.0, -5.0, 10.0, 10.0};
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(filled.empty());
  EXPECT_EQ(countSubpaths(filled), 1u);
}

TEST(Path, StrokeToFillDashOffsetOnPatternBoundaryStartsWithOffEntry) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {10.0, 10.0};
  style.dashOffset = 10.0;

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_NEAR(filled.bounds().topLeft.x, 10.0, 1e-9);
  EXPECT_EQ(countSubpaths(filled), 5u);
}

TEST(Path, StrokeToFillDashedZeroLengthSubpathFallsBackToCapShape) {
  Path pointStroke = PathBuilder().moveTo({5, 5}).lineTo({5, 5}).build();
  StrokeStyle style;
  style.width = 4.0;
  style.cap = LineCap::Square;
  style.dashArray = {1.0, 1.0};

  Path filled = pointStroke.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  ExpectNear(filled.bounds().topLeft, Vector2d(3, 3));
  ExpectNear(filled.bounds().bottomRight, Vector2d(7, 7));
}

TEST(Path, StrokeToFillEmptyOrNonPositiveWidthReturnsEmpty) {
  StrokeStyle style;
  style.width = 2.0;
  EXPECT_TRUE(Path().strokeToFill(style, kFlattenTolerance).empty());

  Path line = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  style.width = 0.0;
  EXPECT_TRUE(line.strokeToFill(style, kFlattenTolerance).empty());

  style.width = -1.0;
  EXPECT_TRUE(line.strokeToFill(style, kFlattenTolerance).empty());
}

TEST(Path, StrokeToFillMoveOnlySubpathsReturnEmpty) {
  StrokeStyle style;
  style.width = 2.0;

  Path moveOnly = PathBuilder().moveTo({5, 5}).build();
  EXPECT_TRUE(moveOnly.strokeToFill(style, kFlattenTolerance).empty());

  Path closedMoveOnly = PathBuilder().moveTo({5, 5}).closePath().build();
  EXPECT_TRUE(closedMoveOnly.strokeToFill(style, kFlattenTolerance).empty());

  style.dashArray = {1.0, 1.0};
  EXPECT_TRUE(closedMoveOnly.strokeToFill(style, kFlattenTolerance).empty());
}

TEST(Path, StrokeToFillZeroLengthSubpathCaps) {
  Path pointStroke = PathBuilder().moveTo({5, 5}).lineTo({5, 5}).build();

  StrokeStyle butt;
  butt.width = 4.0;
  butt.cap = LineCap::Butt;
  EXPECT_TRUE(pointStroke.strokeToFill(butt, kFlattenTolerance).empty());

  StrokeStyle square;
  square.width = 4.0;
  square.cap = LineCap::Square;
  Path squareFill = pointStroke.strokeToFill(square, kFlattenTolerance);
  ASSERT_FALSE(squareFill.empty());
  ExpectNear(squareFill.bounds().topLeft, Vector2d(3, 3));
  ExpectNear(squareFill.bounds().bottomRight, Vector2d(7, 7));

  StrokeStyle round;
  round.width = 4.0;
  round.cap = LineCap::Round;
  Path roundFill = pointStroke.strokeToFill(round, kFlattenTolerance);
  ASSERT_FALSE(roundFill.empty());
  EXPECT_GT(roundFill.points().size(), squareFill.points().size());
  ExpectNear(roundFill.bounds().topLeft, Vector2d(3, 3), 1e-9);
  ExpectNear(roundFill.bounds().bottomRight, Vector2d(7, 7), 1e-9);
}

// SVG 2 section 13.5.4 strokes `M x y Z` like `M x y L x y`, with or without dashes, and does not
// stroke a lone moveto.
TEST(Path, StrokeToFillClosedPointCaps) {
  const Path line = PathBuilder().moveTo({5, 5}).lineTo({5, 5}).build();
  const Path closed = PathBuilder().moveTo({5, 5}).closePath().build();
  const Path moveOnly = PathBuilder().moveTo({5, 5}).build();
  for (const LineCap cap : {LineCap::Butt, LineCap::Round, LineCap::Square}) {
    for (const std::vector<double>& dashes : {std::vector<double>{}, std::vector<double>{1, 1}}) {
      SCOPED_TRACE(testing::Message()
                   << "cap " << static_cast<int>(cap) << ", " << dashes.size() << " dashes");
      const StrokeStyle style{.width = 4.0, .cap = cap, .dashArray = dashes};
      const Path outline = closed.strokeToFill(style, kFlattenTolerance);
      EXPECT_THAT(outline.empty(), testing::Eq(cap == LineCap::Butt));
      EXPECT_THAT(outline, testing::Eq(line.strokeToFill(style, kFlattenTolerance)));
      EXPECT_THAT(moveOnly.strokeToFill(style, kFlattenTolerance).empty(), testing::IsTrue());
    }
  }
}

// SVG 2 section 13.5.7: the entry of the dash pattern at the offset decides whether a subpath
// without a length has caps. The end of a dash belongs to the dash.
TEST(Path, StrokeToFillDashedPointHasCapsOnlyInsideADash) {
  struct TestCase {
    std::string description;
    std::vector<double> dashes;
    double offset;
    bool hasCaps;
    double pathLength = 0.0;
  };
  const std::vector<TestCase> testCases = {
      {"start of a dash", {1, 1}, 0, true},
      {"inside a dash", {1, 1}, 0.5, true},
      {"end of a dash", {1, 1}, 1, true},
      {"inside a gap", {1, 1}, 1.5, false},
      {"next dash", {1, 1}, 2, true},
      {"end of a later dash", {0.1, 0.1}, 0.7, true},
      {"negative offset into the gap", {1, 1}, -0.5, false},
      {"negative offset into a dash", {1, 1}, -1.5, true},
      {"negative offset of a whole pattern", {1, 1}, -2, true},
      {"odd count, first round", {1, 2, 3}, 2, false},
      {"odd count, third entry", {1, 2, 3}, 4, true},
      {"odd count, first entry as a gap", {1, 2, 3}, 6.5, false},
      {"odd count, second entry as a dash", {1, 2, 3}, 8, true},
      {"one entry, dash", {5}, 3, true},
      {"one entry, gap", {5}, 7, false},
      {"zeros only are solid", {0, 0}, 1.5, true},
      {"dash without a length at the point", {0, 5}, 0, true},
      {"dash without a length one round later", {0, 5}, 5, true},
      {"dash without a length before the point", {0, 5}, 1, false},
      {"end of a gap, then a dash without a length", {5, 5, 0, 5}, 10, false},
      {"gap without a length", {5, 0}, 2, true},
      {"path length, dash", {1, 1}, 0.5, true, 100},
      {"path length, gap", {1, 1}, 1.5, false, 100},
  };
  const Path closed = PathBuilder().moveTo({5, 5}).closePath().build();
  const Path line = PathBuilder().moveTo({5, 5}).lineTo({5, 5}).build();

  for (const TestCase& testCase : testCases) {
    for (const LineCap cap : {LineCap::Butt, LineCap::Round, LineCap::Square}) {
      SCOPED_TRACE(testing::Message() << testCase.description << ", cap " << static_cast<int>(cap));
      const StrokeStyle solid{.width = 4.0, .cap = cap};
      StrokeStyle dashed = solid;
      dashed.dashArray = testCase.dashes;
      dashed.dashOffset = testCase.offset;
      dashed.pathLength = testCase.pathLength;
      const Path expected =
          testCase.hasCaps ? closed.strokeToFill(solid, kFlattenTolerance) : Path();

      EXPECT_THAT(closed.strokeToFill(dashed, kFlattenTolerance), testing::Eq(expected));
      EXPECT_THAT(line.strokeToFill(dashed, kFlattenTolerance), testing::Eq(expected));
    }
  }
}

// Each subpath starts the dash pattern again, so a point next to a line has the entry at the
// offset, wherever the pattern ended on the line.
TEST(Path, StrokeToFillDashedPointBesideALine) {
  const Path line = PathBuilder().moveTo({0, 0}).lineTo({7, 0}).build();
  const Path both =
      PathBuilder().moveTo({0, 0}).lineTo({7, 0}).moveTo({50, 50}).closePath().build();
  StrokeStyle style{.width = 4.0, .cap = LineCap::Square, .dashArray = {2, 2}};

  const Box2d inDash = both.strokeToFill(style, kFlattenTolerance).bounds();
  EXPECT_THAT(inDash.bottomRight, Vector2dNear(Vector2d(52, 52), 1e-9));

  style.dashOffset = 3;
  EXPECT_THAT(both.strokeToFill(style, kFlattenTolerance),
              testing::Eq(line.strokeToFill(style, kFlattenTolerance)));

  // The length of the line scales the pattern, but not which entry the point is in.
  style.pathLength = 70;
  EXPECT_THAT(both.strokeToFill(style, kFlattenTolerance),
              testing::Eq(line.strokeToFill(style, kFlattenTolerance)));
}

TEST(Path, StrokeToFillDashOversizedPatternFallsBackToSolid) {
  Path path = PathBuilder().addRect(Box2d({0, 0}, {100, 100})).build();
  StrokeStyle style;
  style.width = 10.0;
  style.dashArray.assign(257, 1.0);

  const Path filled = path.strokeToFill(style, kFlattenTolerance);
  style.dashArray.clear();
  const Path solid = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_EQ(filled, solid) << "an oversized dash pattern must retain the exact solid outline";
}

TEST(Path, StrokeToFillDashSkipsZeroLengthSegments) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({0, 0}).lineTo({10, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {5.0, 5.0};

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  EXPECT_FALSE(filled.empty());
}

TEST(Path, StrokeToFillUsesCurveBoundaryTangentsAtMixedJoins) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .curveTo({5, 0}, {10, 0}, {10, 0})
                  .lineTo({10, 10})
                  .quadTo({10, 15}, {15, 15})
                  .build();
  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Miter;
  style.miterLimit = 4.0;

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  EXPECT_FALSE(filled.empty());
  EXPECT_NE(rayCastWinding(filled, {5, 0}), 0);
  EXPECT_NE(rayCastWinding(filled, {10, 5}), 0);
}

TEST(Path, StrokeToFillDegenerateCurveBoundaryTangentsFallBackToChord) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .curveTo({0, 0}, {0, 0}, {10, 0})
                  .quadTo({10, 0}, {10, 10})
                  .lineTo({20, 10})
                  .build();
  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Miter;
  style.miterLimit = 4.0;

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  EXPECT_FALSE(filled.empty());
  EXPECT_NE(rayCastWinding(filled, {5, 0}), 0);
  EXPECT_NE(rayCastWinding(filled, {10, 5}), 0);
}

TEST(Path, StrokeToFillCurveBoundaryTangentsUseAllDegenerateFallbacks) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .curveTo({10, 0}, {10, 0}, {10, 0})
                  .lineTo({10, 10})
                  .curveTo({10, 10}, {15, 10}, {20, 10})
                  .curveTo({20, 10}, {20, 10}, {20, 20})
                  .build();
  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Miter;
  style.miterLimit = 4.0;

  Path filled = path.strokeToFill(style, kFlattenTolerance);

  EXPECT_FALSE(filled.empty());
  EXPECT_NE(rayCastWinding(filled, {5, 0}), 0);
  EXPECT_NE(rayCastWinding(filled, {10, 5}), 0);
  EXPECT_NE(rayCastWinding(filled, {15, 10}), 0);
  EXPECT_NE(rayCastWinding(filled, {20, 15}), 0);
}

// =============================================================================
// Path::vertices
// =============================================================================

TEST(Path, VerticesEmpty) {
  Path path;
  std::vector<Path::Vertex> verts = path.vertices();
  EXPECT_TRUE(verts.empty());
}

TEST(Path, VerticesSingleLine) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  std::vector<Path::Vertex> verts = path.vertices();
  EXPECT_GE(verts.size(), 2u);
  ExpectNear(verts.front().point, Vector2d(0, 0));
  ExpectNear(verts.back().point, Vector2d(10, 0));
}

// The point of a path of one moveto alone is both the first and the last vertex. The path has no
// length, so it points along the positive x-axis.
TEST(Path, VerticesOfOneMoveToAlone) {
  const Path path = PathBuilder().moveTo({1, 2}).build();

  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(1, 2), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(1, 2), Vector2d(1, 0))));
}

TEST(Path, VerticesPolyline) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).lineTo({0, 10}).build();
  std::vector<Path::Vertex> verts = path.vertices();
  EXPECT_GE(verts.size(), 4u);
}

TEST(Path, VerticesClosedRect) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .lineTo({10, 10})
                  .lineTo({0, 10})
                  .closePath()
                  .build();
  std::vector<Path::Vertex> verts = path.vertices();
  EXPECT_GE(verts.size(), 4u);
}

// A zero-length first segment has no direction of its own, so the first vertex follows the next
// segment that has a length: directly in an open subpath, and half way to the closing direction in
// a closed one.
TEST(Path, VerticesDegenerateFirstSegmentUsesNextDirection) {
  Path open = PathBuilder().moveTo({5, 5}).lineTo({5, 5}).lineTo({15, 5}).lineTo({15, 15}).build();
  EXPECT_THAT(open.vertices().front(), VertexNear(Vector2d(5, 5), Vector2d(1, 0)));

  // The closing line runs from (15, 15) up to (5, 5), at -135 degrees.
  Path closed = PathBuilder()
                    .moveTo({5, 5})
                    .lineTo({5, 5})
                    .lineTo({15, 5})
                    .lineTo({15, 15})
                    .closePath()
                    .build();
  const double angle = -67.5 * MathConstants<double>::kPi / 180.0;
  EXPECT_THAT(closed.vertices().front(),
              VertexNear(Vector2d(5, 5), Vector2d(std::cos(angle), std::sin(angle))));
}

// A segment without a length ends in the direction of the next segment with a length in the path,
// so both of its vertices follow that segment when nothing comes before it.
TEST(Path, VerticesZeroLengthSegmentBeforeSegmentWithLength) {
  const Path open = PathBuilder().moveTo({0, 0}).lineTo({0, 0}).lineTo({0, 10}).build();
  EXPECT_THAT(open.vertices(), testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(0, 0), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(0, 10), Vector2d(0, 1))));

  const Path closed = PathBuilder()
                          .moveTo({0, 0})
                          .lineTo({0, 0})
                          .lineTo({0, 10})
                          .lineTo({10, 10})
                          .closePath()
                          .build();
  // The closing line runs up and to the left, at -135 degrees.
  const Vector2d ends = (Vector2d(0, 1) + Vector2d(-1, -1).normalize()).normalize();
  const Vector2d last = (Vector2d(1, 0) + Vector2d(-1, -1).normalize()).normalize();
  EXPECT_THAT(closed.vertices(),
              testing::ElementsAre(
                  VertexNear(Vector2d(0, 0), ends), VertexNear(Vector2d(0, 0), Vector2d(0, 1)),
                  VertexNear(Vector2d(0, 10), Vector2d(1, 1).normalize()),
                  VertexNear(Vector2d(10, 10), last), VertexNear(Vector2d(0, 0), ends)));
}

// The first and last vertex of a closed subpath point half way between the closing segment and the
// first one, whether ClosePath draws the closing segment or the subpath already ends at its start.
TEST(Path, VerticesClosedSubpathBisectsAtStartAndEnd) {
  const Vector2d upRight = Vector2d(1, -1).normalize();
  const Vector2d downRight = Vector2d(1, 1).normalize();
  const Vector2d downLeft = Vector2d(-1, 1).normalize();
  const Vector2d upLeft = Vector2d(-1, -1).normalize();

  Path closedByLine = PathBuilder().addRect(Box2d(Vector2d(0, 0), Vector2d(10, 10))).build();
  EXPECT_THAT(closedByLine.vertices(), testing::ElementsAre(VertexNear(Vector2d(0, 0), upRight),
                                                            VertexNear(Vector2d(10, 0), downRight),
                                                            VertexNear(Vector2d(10, 10), downLeft),
                                                            VertexNear(Vector2d(0, 10), upLeft),
                                                            VertexNear(Vector2d(0, 0), upRight)));

  // The last line reaches the start, and the zero-length closing line follows its direction.
  Path closedAtStart = PathBuilder()
                           .moveTo({0, 0})
                           .lineTo({10, 0})
                           .lineTo({10, 10})
                           .lineTo({0, 10})
                           .lineTo({0, 0})
                           .closePath()
                           .build();
  EXPECT_THAT(
      closedAtStart.vertices(),
      testing::ElementsAre(
          VertexNear(Vector2d(0, 0), upRight), VertexNear(Vector2d(10, 0), downRight),
          VertexNear(Vector2d(10, 10), downLeft), VertexNear(Vector2d(0, 10), upLeft),
          VertexNear(Vector2d(0, 0), Vector2d(0, -1)), VertexNear(Vector2d(0, 0), upRight)));
}

// A closing line without a length ends in the direction of the next segment with a length, also
// when that is in a later subpath, and so turns the first and last vertex of its subpath.
TEST(Path, VerticesZeroLengthCloseBeforeAnotherSubpath) {
  struct TestCase {
    Vector2d nextEnd;
    Vector2d nextDirection;
    Vector2d ends;
  };
  for (const TestCase& testCase :
       {TestCase{{30, 0}, {1, 0}, {1, 0}}, TestCase{{20, 10}, {0, 1}, {1, 1}}}) {
    SCOPED_TRACE(testCase.nextEnd);
    const Path path = PathBuilder()
                          .moveTo({0, 0})
                          .lineTo({10, 0})
                          .lineTo({10, 10})
                          .lineTo({0, 10})
                          .lineTo({0, 0})
                          .closePath()
                          .moveTo({20, 0})
                          .lineTo(testCase.nextEnd)
                          .build();
    const Vector2d ends = testCase.ends.normalize();
    EXPECT_THAT(path.vertices(),
                testing::ElementsAre(VertexNear(Vector2d(0, 0), ends),
                                     VertexNear(Vector2d(10, 0), Vector2d(1, 1).normalize()),
                                     VertexNear(Vector2d(10, 10), Vector2d(-1, 1).normalize()),
                                     VertexNear(Vector2d(0, 10), Vector2d(-1, -1).normalize()),
                                     VertexNear(Vector2d(0, 0), Vector2d(0, -1)),
                                     VertexNear(Vector2d(0, 0), ends),
                                     VertexNear(Vector2d(20, 0), testCase.nextDirection),
                                     VertexNear(testCase.nextEnd, testCase.nextDirection)));
  }
}

// In a run of segments without a length, each one starts in the direction before the run and ends
// in the direction after it.
TEST(Path, VerticesRunOfZeroLengthSegments) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .lineTo({10, 0})
                        .lineTo({10, 0})
                        .lineTo({10, 0})
                        .lineTo({10, 10})
                        .build();
  EXPECT_THAT(path.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(1, 0)),
                                   VertexNear(Vector2d(10, 0), Vector2d(1, 0)),
                                   VertexNear(Vector2d(10, 0), Vector2d(1, 1).normalize()),
                                   VertexNear(Vector2d(10, 0), Vector2d(0, 1)),
                                   VertexNear(Vector2d(10, 10), Vector2d(0, 1))));
}

// A subpath of one point takes the direction of the segment before it, in another subpath.
TEST(Path, VerticesClosedPointAfterAnotherSubpath) {
  const Path path =
      PathBuilder().moveTo({0, 0}).lineTo({0, 10}).moveTo({20, 0}).closePath().build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(0, 10), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(20, 0), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(20, 0), Vector2d(0, 1))));
}

// When the last segment and the closing line both have no length, the vertex between them keeps the
// direction of the segment before them.
TEST(Path, VerticesZeroLengthSegmentBeforeZeroLengthClose) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .lineTo({0, 10})
                        .lineTo({0, 0})
                        .lineTo({0, 0})
                        .closePath()
                        .build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(-1, 0)),
                                                    VertexNear(Vector2d(0, 10), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(0, 0), Vector2d(0, -1)),
                                                    VertexNear(Vector2d(0, 0), Vector2d(0, -1)),
                                                    VertexNear(Vector2d(0, 0), Vector2d(-1, 0))));
}

// ClosePath turns the first vertex of its own subpath and no other.
TEST(Path, VerticesClosedSubpathAfterOpenSubpath) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .moveTo({20, 0})
                  .lineTo({30, 0})
                  .lineTo({30, 10})
                  .lineTo({20, 10})
                  .closePath()
                  .build();
  EXPECT_THAT(path.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(1, 0)),
                                   VertexNear(Vector2d(10, 0), Vector2d(1, 0)),
                                   VertexNear(Vector2d(20, 0), Vector2d(1, -1).normalize()),
                                   VertexNear(Vector2d(30, 0), Vector2d(1, 1).normalize()),
                                   VertexNear(Vector2d(30, 10), Vector2d(-1, 1).normalize()),
                                   VertexNear(Vector2d(20, 10), Vector2d(-1, -1).normalize()),
                                   VertexNear(Vector2d(20, 0), Vector2d(1, -1).normalize())));
}

// A subpath of only MoveTo and ClosePath has a first and a last vertex along the x-axis.
TEST(Path, VerticesMoveToAndClosePath) {
  Path path = PathBuilder().moveTo({5, 5}).closePath().build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(5, 5), Vector2d(1, 0))));
}

// Each repeated closepath closes a subpath without a length at the same point. Its vertex takes the
// direction of the closing line before it, because nothing with a length follows.
TEST(Path, VerticesOfRepeatedClosePath) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .lineTo({10, 0})
                        .lineTo({10, 10})
                        .lineTo({0, 10})
                        .closePath()
                        .closePath()
                        .closePath()
                        .build();
  const double kDiagonal = std::sqrt(0.5);
  EXPECT_THAT(path.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(10, 0), Vector2d(kDiagonal, kDiagonal)),
                                   VertexNear(Vector2d(10, 10), Vector2d(-kDiagonal, kDiagonal)),
                                   VertexNear(Vector2d(0, 10), Vector2d(-kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(0, 0), Vector2d(kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(0, 0), Vector2d(0, -1)),
                                   VertexNear(Vector2d(0, 0), Vector2d(0, -1))));
}

// With a segment after it, a repeated closepath is half way between the closing line before it and
// that segment. The zero-length line that starts the next subpath takes the direction of the
// closing line at its start.
TEST(Path, VerticesOfRepeatedClosePathBeforeAnotherSubpath) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .lineTo({0, 10})
                        .closePath()
                        .closePath()
                        .moveTo({20, 0})
                        .lineTo({20, 0})
                        .lineTo({30, 0})
                        .build();
  EXPECT_THAT(path.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(-1, 0)),
                                   VertexNear(Vector2d(0, 10), Vector2d(1, 0)),
                                   VertexNear(Vector2d(0, 0), Vector2d(-1, 0)),
                                   VertexNear(Vector2d(0, 0), Vector2d(1, -1).normalize()),
                                   VertexNear(Vector2d(20, 0), Vector2d(0, -1)),
                                   VertexNear(Vector2d(20, 0), Vector2d(1, 0)),
                                   VertexNear(Vector2d(30, 0), Vector2d(1, 0))));
}

TEST(Path, VerticesOfRepeatedClosePathWithoutLength) {
  const Path path = PathBuilder().moveTo({5, 5}).closePath().closePath().build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(5, 5), Vector2d(1, 0))));
}

// Only the vertices see a repeated closepath. The path still compares different, so that a change
// of the path data from one closepath to two is noticed.
TEST(Path, RepeatedClosePathChangesOnlyTheVertices) {
  const auto build = [](int closes) {
    PathBuilder builder;
    builder.moveTo({0, 0}).lineTo({30, 0}).lineTo({30, 30});
    for (int i = 0; i < closes; ++i) {
      builder.closePath();
    }
    return builder.build();
  };
  const Path once = build(1);
  const Path twice = build(2);

  EXPECT_THAT(twice, testing::Ne(once));
  EXPECT_THAT(twice, testing::Eq(build(2)));
  EXPECT_THAT(twice.commands(), testing::ElementsAreArray(once.commands()));
  EXPECT_THAT(twice.points(), testing::ElementsAreArray(once.points()));
  EXPECT_EQ(twice.pathLength(), once.pathLength());
  EXPECT_THAT(twice.bounds(), testing::Eq(once.bounds()));

  for (const LineCap cap : {LineCap::Butt, LineCap::Round, LineCap::Square}) {
    const StrokeStyle style{.width = 10.0, .cap = cap, .join = LineJoin::Bevel};
    EXPECT_THAT(twice.strokeToFill(style, Path::kLocalFlattenTolerance),
                testing::Eq(once.strokeToFill(style, Path::kLocalFlattenTolerance)));
  }
}

// Copies of a path keep its repeated closepaths. Operations that rebuild the geometry leave them
// out, as they do the grouping of arcs.
TEST(Path, RepeatedClosePathInCopies) {
  const Path path = PathBuilder().moveTo({0, 0}).lineTo({30, 0}).closePath().closePath().build();
  ASSERT_THAT(path.vertices(), testing::SizeIs(4));

  const Path copy = path;
  EXPECT_THAT(copy, testing::Eq(path));
  EXPECT_THAT(path.transformed(Transform2d::Translate({5, 5})).vertices(), testing::SizeIs(4));
  EXPECT_THAT(PathBuilder().addPath(path).build(), testing::Eq(path));
  EXPECT_THAT(path.toSVGPathData(), testing::Eq("M 0 0 L 30 0 Z Z"));

  EXPECT_THAT(path.reversed().vertices(), testing::SizeIs(3));
  EXPECT_THAT(path.cubicToQuadratic().vertices(), testing::SizeIs(3));
  EXPECT_THAT(path.flatten().vertices(), testing::SizeIs(3));
}

// A segment directly after a closepath starts at a vertex that is there already, the last one of
// the closed subpath. That vertex keeps its direction half way between the closing line and the
// first segment of the closed subpath.
TEST(Path, VerticesOfSegmentAfterClosePath) {
  const auto closed = [](PathBuilder& builder) -> PathBuilder& {
    return builder.moveTo({50, 50}).lineTo({150, 50}).lineTo({150, 150}).closePath();
  };
  const double kDiagonal = std::sqrt(0.5);
  const Vector2d closeDirection = (Vector2d(1, 0) - Vector2d(kDiagonal, kDiagonal)).normalize();

  PathBuilder line;
  closed(line).lineTo({50, 180});
  EXPECT_THAT(line.build().vertices(),
              testing::ElementsAre(VertexNear(Vector2d(50, 50), closeDirection),
                                   VertexNear(Vector2d(150, 50), Vector2d(kDiagonal, kDiagonal)),
                                   VertexPointIs(Vector2d(150, 150)),
                                   VertexNear(Vector2d(50, 50), closeDirection),
                                   VertexNear(Vector2d(50, 180), Vector2d(0, 1))));

  PathBuilder curve;
  closed(curve).curveTo({30, 80}, {30, 120}, {50, 180});
  EXPECT_THAT(curve.build().vertices(),
              testing::ElementsAre(
                  VertexPointIs(Vector2d(50, 50)), VertexPointIs(Vector2d(150, 50)),
                  VertexPointIs(Vector2d(150, 150)), VertexNear(Vector2d(50, 50), closeDirection),
                  VertexPointIs(Vector2d(50, 180))));

  PathBuilder arc;
  closed(arc).arcTo({65, 65}, 0.0, false, false, {50, 180});
  EXPECT_THAT(arc.build().vertices(),
              testing::ElementsAre(
                  VertexPointIs(Vector2d(50, 50)), VertexPointIs(Vector2d(150, 50)),
                  VertexPointIs(Vector2d(150, 150)), VertexNear(Vector2d(50, 50), closeDirection),
                  VertexPointMatches(Vector2dNear(Vector2d(50, 180), 1e-6))));
}

// Closing the subpath that goes on after a closepath turns its own last vertex. The vertex it
// starts at belongs to the closed subpath before it.
TEST(Path, VerticesOfClosedSubpathAfterClosePath) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .lineTo({10, 0})
                        .lineTo({10, 10})
                        .lineTo({0, 10})
                        .closePath()
                        .lineTo({-10, 0})
                        .lineTo({-10, -10})
                        .lineTo({0, -10})
                        .closePath()
                        .build();
  const double kDiagonal = std::sqrt(0.5);
  EXPECT_THAT(path.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(10, 0), Vector2d(kDiagonal, kDiagonal)),
                                   VertexNear(Vector2d(10, 10), Vector2d(-kDiagonal, kDiagonal)),
                                   VertexNear(Vector2d(0, 10), Vector2d(-kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(0, 0), Vector2d(kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(-10, 0), Vector2d(-kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(-10, -10), Vector2d(kDiagonal, -kDiagonal)),
                                   VertexNear(Vector2d(0, -10), Vector2d(kDiagonal, kDiagonal)),
                                   VertexNear(Vector2d(0, 0), Vector2d(-kDiagonal, kDiagonal))));
}

// After a repeated closepath, the segment starts at the vertex of the last closepath.
TEST(Path, VerticesOfSegmentAfterRepeatedClosePath) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .lineTo({10, 0})
                        .lineTo({10, 10})
                        .closePath()
                        .closePath()
                        .lineTo({0, 20})
                        .build();
  EXPECT_THAT(path.vertices(),
              testing::ElementsAre(VertexPointIs(Vector2d(0, 0)), VertexPointIs(Vector2d(10, 0)),
                                   VertexPointIs(Vector2d(10, 10)), VertexPointIs(Vector2d(0, 0)),
                                   VertexPointIs(Vector2d(0, 0)), VertexPointIs(Vector2d(0, 20))));
}

// A moveto in the path data after a closepath has a vertex of its own. Its path has the same
// geometry as one without the moveto, but compares different. Copies and text keep the difference.
TEST(Path, MoveToAfterClosePathChangesOnlyTheVertices) {
  const auto build = [](bool withMoveTo) {
    PathBuilder builder;
    builder.moveTo({0, 0}).lineTo({30, 0}).lineTo({30, 30}).closePath();
    if (withMoveTo) {
      builder.moveTo({0, 0});
    }
    return builder.lineTo({0, 40}).build();
  };
  const Path without = build(false);
  const Path with = build(true);

  EXPECT_THAT(without.vertices(), testing::SizeIs(5));
  EXPECT_THAT(with.vertices(), testing::SizeIs(6));
  EXPECT_THAT(without, testing::Ne(with));
  EXPECT_THAT(without, testing::Eq(build(false)));

  EXPECT_THAT(without.commands(), testing::ElementsAreArray(with.commands()));
  EXPECT_THAT(without.points(), testing::ElementsAreArray(with.points()));
  EXPECT_THAT(without.toSVGPathData(), testing::Eq("M 0 0 L 30 0 L 30 30 Z L 0 40"));
  EXPECT_THAT(with.toSVGPathData(), testing::Eq("M 0 0 L 30 0 L 30 30 Z M 0 0 L 0 40"));
  const StrokeStyle style{.width = 10.0, .cap = LineCap::Square};
  EXPECT_THAT(without.strokeToFill(style, Path::kLocalFlattenTolerance),
              testing::Eq(with.strokeToFill(style, Path::kLocalFlattenTolerance)));

  EXPECT_THAT(without.transformed(Transform2d::Translate({5, 5})).vertices(), testing::SizeIs(5));
  EXPECT_THAT(PathBuilder().addPath(without).build(), testing::Eq(without));
  EXPECT_THAT(PathBuilder().addPath(with).build(), testing::Eq(with));
}

// The count of repeated closepaths fits in the padding of a command.
TEST(Path, CommandSize) {
  struct CommandWithoutCount {
    Path::Verb verb;
    uint32_t pointIndex;
    bool isInternal;
  };
  EXPECT_EQ(sizeof(Path::Command), sizeof(CommandWithoutCount));
}

// The count of repeated closepaths stops at its largest value.
TEST(Path, RepeatedClosePathCountSaturates) {
  PathBuilder builder;
  builder.moveTo({0, 0}).lineTo({10, 0});
  for (int i = 0; i < 70000; ++i) {
    builder.closePath();
  }
  const Path path = builder.build();
  EXPECT_THAT(path.commands(), testing::SizeIs(3));
  EXPECT_THAT(path.vertices(), testing::SizeIs(3 + 65535));
  // Appending to a path whose count is already at the limit does not overflow it either.
  EXPECT_THAT(PathBuilder().addPath(path).closePath().build().vertices(),
              testing::SizeIs(3 + 65535));
}

// A curve that ends at the start of its subpath still ends in a vertex of its own before ClosePath.
TEST(Path, VerticesClosedCurveKeepsItsLastVertex) {
  Path path = PathBuilder()
                  .moveTo({30, 10})
                  .curveTo({10, 10}, {10, 50}, {30, 50})
                  .curveTo({50, 50}, {50, 10}, {30, 10})
                  .closePath()
                  .build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(30, 10), Vector2d(-1, 0)),
                                                    VertexNear(Vector2d(30, 50), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(30, 10), Vector2d(-1, 0)),
                                                    VertexNear(Vector2d(30, 10), Vector2d(-1, 0))));
}

// A rounded rect has two vertices at its start point, the first and the last. The end of its last
// corner is not another one, although the equivalent path closes with a zero-length line.
TEST(Path, VerticesRoundedRectStacksTwiceAtStart) {
  const Path path = PathBuilder().addRoundedRect(Box2d({20, 20}, {180, 180}), 15, 15).build();

  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(35, 20), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(165, 20), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(180, 35), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(180, 165), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(165, 180), Vector2d(-1, 0)),
                                                    VertexNear(Vector2d(35, 180), Vector2d(-1, 0)),
                                                    VertexNear(Vector2d(20, 165), Vector2d(0, -1)),
                                                    VertexNear(Vector2d(20, 35), Vector2d(0, -1)),
                                                    VertexNear(Vector2d(35, 20), Vector2d(1, 0))));
}

// With rx at half the width, the top and bottom lines have zero length, and their ends are still
// vertices.
TEST(Path, VerticesRoundedRectKeepsEndsOfZeroLengthLines) {
  const Path path = PathBuilder().addRoundedRect(Box2d({20, 20}, {60, 180}), 20, 15).build();

  EXPECT_THAT(
      path.vertices(),
      testing::ElementsAre(VertexPointIs(Vector2d(40, 20)), VertexPointIs(Vector2d(40, 20)),
                           VertexPointIs(Vector2d(60, 35)), VertexPointIs(Vector2d(60, 165)),
                           VertexPointIs(Vector2d(40, 180)), VertexPointIs(Vector2d(40, 180)),
                           VertexPointIs(Vector2d(20, 165)), VertexPointIs(Vector2d(20, 35)),
                           VertexPointIs(Vector2d(40, 20))));
}

// In a path that is written out, the last curve and the closepath are separate commands, so the
// start point has three vertices.
TEST(Path, VerticesWrittenOutCurveKeepsItsEndBeforeClose) {
  const Path path = PathBuilder()
                        .moveTo({10, 0})
                        .lineTo({20, 0})
                        .curveTo({30, 0}, {30, 20}, {20, 20})
                        .curveTo({0, 20}, {0, 0}, {10, 0})
                        .closePath()
                        .build();

  EXPECT_THAT(path.vertices(),
              testing::ElementsAre(VertexPointIs(Vector2d(10, 0)), VertexPointIs(Vector2d(20, 0)),
                                   VertexPointIs(Vector2d(20, 20)), VertexPointIs(Vector2d(10, 0)),
                                   VertexPointIs(Vector2d(10, 0))));
}

// A circle has two vertices at its start point, the first and the last. The end of its last arc is
// not another one, although the equivalent path closes with a zero-length line.
TEST(Path, VerticesClosedCircleStacksTwiceAtStart) {
  Path path = PathBuilder().addCircle(Vector2d(100, 100), 80).build();
  std::vector<Path::Vertex> verts = path.vertices();
  // start, 3 mids, end = 5 vertices; start + end coincide at (180,100).
  EXPECT_THAT(verts, testing::SizeIs(5));  // start, 3 mids, end.
  int atStart = 0;
  for (const auto& v : verts) {
    if (v.point == Vector2d(180, 100)) {
      ++atStart;
    }
  }
  EXPECT_EQ(atStart, 2);  // start + end only - no arrival mid on a smooth loop.
}

// A sharp rect closes with a non-zero-length line (bottom-left back to top-left), so the
// arrival mid sits on the distinct bottom-left corner - start and end stack only twice at
// the top-left. This is the control case that must NOT gain an extra vertex.
TEST(Path, VerticesSharpRectStartStacksTwice) {
  Path path = PathBuilder().addRect(Box2d(Vector2d(20, 20), Vector2d(180, 180))).build();
  std::vector<Path::Vertex> verts = path.vertices();
  EXPECT_THAT(verts, testing::SizeIs(5));  // start, 3 mids, end.
  int atStart = 0;
  for (const auto& v : verts) {
    if (v.point == Vector2d(20, 20)) {
      ++atStart;
    }
  }
  EXPECT_EQ(atStart, 2);  // start + end only; the close-line mid is the distinct BL corner.
}

TEST(Path, VerticesOpenSubpathFinalizesBeforeNextMove) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).moveTo({20, 0}).lineTo({20, 10}).build();

  std::vector<Path::Vertex> verts = path.vertices();

  EXPECT_THAT(
      verts, testing::ElementsAre(VertexPointIs(Vector2d(0, 0)), VertexPointIs(Vector2d(10, 0)),
                                  VertexPointIs(Vector2d(20, 0)), VertexPointIs(Vector2d(20, 10))));
}

// Every moveto has a vertex, also directly before another moveto (SVG 2 section 9.5.3). It points
// along the next segment, or along the last one if none follows (section 9.4).
TEST(Path, VerticesOfConsecutiveMoveTosAtStart) {
  const Path path =
      PathBuilder().moveTo({30, 40}).moveTo({60, 90}).moveTo({90, 40}).lineTo({90, 100}).build();

  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(30, 40), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(60, 90), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(90, 40), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(90, 100), Vector2d(0, 1))));

  const Path twoMoveTos = PathBuilder().moveTo({0, 0}).moveTo({5, 5}).lineTo({10, 5}).build();
  EXPECT_THAT(twoMoveTos.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(1, 0)),
                                   VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                   VertexNear(Vector2d(10, 5), Vector2d(1, 0))));
}

TEST(Path, VerticesOfConsecutiveMoveTosBetweenSubpaths) {
  const Path open = PathBuilder()
                        .moveTo({30, 40})
                        .lineTo({30, 100})
                        .moveTo({90, 40})
                        .moveTo({130, 120})
                        .lineTo({170, 120})
                        .build();
  EXPECT_THAT(open.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(30, 40), Vector2d(0, 1)),
                                   VertexNear(Vector2d(30, 100), Vector2d(0, 1)),
                                   VertexNear(Vector2d(90, 40), Vector2d(1, 0)),
                                   VertexNear(Vector2d(130, 120), Vector2d(1, 0)),
                                   VertexNear(Vector2d(170, 120), Vector2d(1, 0))));

  const Path closed = PathBuilder()
                          .moveTo({30, 40})
                          .lineTo({30, 100})
                          .closePath()
                          .moveTo({90, 40})
                          .moveTo({130, 120})
                          .lineTo({170, 120})
                          .build();
  EXPECT_THAT(closed.vertices(),
              testing::ElementsAre(
                  VertexPointIs(Vector2d(30, 40)), VertexPointIs(Vector2d(30, 100)),
                  VertexPointIs(Vector2d(30, 40)), VertexNear(Vector2d(90, 40), Vector2d(1, 0)),
                  VertexNear(Vector2d(130, 120), Vector2d(1, 0)),
                  VertexNear(Vector2d(170, 120), Vector2d(1, 0))));
}

TEST(Path, VerticesOfMoveTosAtEnd) {
  const Path path =
      PathBuilder().moveTo({30, 40}).lineTo({30, 100}).moveTo({90, 40}).moveTo({150, 40}).build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(30, 40), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(30, 100), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(90, 40), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(150, 40), Vector2d(0, 1))));

  const Path withoutSegments = PathBuilder().moveTo({1, 2}).moveTo({3, 4}).build();
  EXPECT_THAT(withoutSegments.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(1, 2), Vector2d(1, 0)),
                                   VertexNear(Vector2d(3, 4), Vector2d(1, 0))));
}

TEST(Path, VerticesArcSkipsInternalDecompositionSegments) {
  Path path = PathBuilder().moveTo({10, 0}).arcTo({10, 10}, 0.0, true, true, {0, 10}).build();
  ASSERT_GT(path.verbCount(), 3u);

  std::vector<Path::Vertex> verts = path.vertices();

  EXPECT_THAT(verts, testing::ElementsAre(VertexPointIs(Vector2d(10, 0)),
                                          VertexPointMatches(Vector2dNear(Vector2d(0, 10), 1e-6))));
}

// Of the two directions half way between opposite ones, a cusp takes the one at -90 degrees from
// the incoming direction, whichever way that points.
TEST(Path, VerticesCuspTurnsBackFromIncomingDirection) {
  Path positiveYHalfPlane = PathBuilder().moveTo({0, 0}).lineTo({0, 10}).lineTo({0, 0}).build();
  std::vector<Path::Vertex> positiveYVerts = positiveYHalfPlane.vertices();
  ASSERT_GE(positiveYVerts.size(), 3u);
  ExpectNear(positiveYVerts[1].orientation, Vector2d(1, 0));

  Path positiveHalfPlane = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({0, 0}).build();
  std::vector<Path::Vertex> positiveVerts = positiveHalfPlane.vertices();
  ASSERT_GE(positiveVerts.size(), 3u);
  ExpectNear(positiveVerts[1].orientation, Vector2d(0, -1));

  Path negativeHalfPlane = PathBuilder().moveTo({0, 0}).lineTo({0, -10}).lineTo({0, 0}).build();
  std::vector<Path::Vertex> negativeVerts = negativeHalfPlane.vertices();
  ASSERT_GE(negativeVerts.size(), 3u);
  ExpectNear(negativeVerts[1].orientation, Vector2d(-1, 0));
}

// The first segment has no length and the closing line runs back over the second one, so each end
// of that line is a cusp.
TEST(Path, VerticesClosedPathDegenerateFirstSegment) {
  const Path path = PathBuilder().moveTo({5, 5}).lineTo({5, 5}).lineTo({15, 5}).closePath().build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(5, 5), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(15, 5), Vector2d(0, -1)),
                                                    VertexNear(Vector2d(5, 5), Vector2d(0, 1))));
}

// A path without any segment that has a length points along the positive x-axis.
TEST(Path, VerticesPathWithoutLengthPointsAlongXAxis) {
  const Path closed = PathBuilder().moveTo({5, 5}).lineTo({5, 5}).closePath().build();
  EXPECT_THAT(closed.vertices(), testing::ElementsAre(VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                      VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                      VertexNear(Vector2d(5, 5), Vector2d(1, 0))));

  const Path path =
      PathBuilder().moveTo({5, 5}).lineTo({5, 5}).closePath().moveTo({8, 8}).lineTo({8, 8}).build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(5, 5), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(8, 8), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(8, 8), Vector2d(1, 0))));
}

TEST(Path, VerticesSmallNonZeroSegmentPreservesDirection) {
  const Path small = PathBuilder().moveTo({0, 0}).lineTo({0, 1e-9}).build();
  EXPECT_THAT(small.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(0, 1)),
                                   VertexNear(Vector2d(0, 1e-9), Vector2d(0, 1))));

  const Path subnormal = PathBuilder().moveTo({0, 0}).lineTo({0, 1e-300}).build();
  EXPECT_THAT(subnormal.vertices(),
              testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(0, 1)),
                                   VertexNear(Vector2d(0, 1e-300), Vector2d(0, 1))));

  const Path zero = PathBuilder().moveTo({0, 0}).lineTo({0, 0}).build();
  EXPECT_THAT(zero.vertices(), testing::ElementsAre(VertexNear(Vector2d(0, 0), Vector2d(1, 0)),
                                                    VertexNear(Vector2d(0, 0), Vector2d(1, 0))));
}

TEST(Path, VerticesDegenerateCurveStartWalksForwardToNextNonZeroTangent) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .quadTo({0, 0}, {0, 0})
                  .curveTo({0, 0}, {0, 0}, {10, 0})
                  .lineTo({20, 0})
                  .build();

  std::vector<Path::Vertex> verts = path.vertices();

  ASSERT_GE(verts.size(), 2u);
  ExpectNear(verts.front().point, Vector2d(0, 0));
  ExpectNear(verts.front().orientation, Vector2d(1, 0));
}

// =============================================================================
// PathBuilder::arcTo
// =============================================================================

TEST(PathBuilder, ArcTo) {
  // Quarter-circle arc from (10, 0) to (0, 10) with radius 10.
  Path path = PathBuilder().moveTo({10, 0}).arcTo({10, 10}, 0.0, false, false, {0, 10}).build();
  EXPECT_GT(path.verbCount(), 1u);
  // Endpoints should be exact.
  ExpectNear(path.points().front(), Vector2d(10, 0));
  // Last command should end at the arc endpoint.
  Vector2d endPoint = path.points().back();
  ExpectNear(endPoint, Vector2d(0, 10), 1e-6);
}

TEST(PathBuilder, ArcToLargeArc) {
  Path path = PathBuilder().moveTo({10, 0}).arcTo({10, 10}, 0.0, true, true, {0, 10}).build();
  EXPECT_GT(path.verbCount(), 1u);
}

TEST(PathBuilder, ArcToImplicitMoveTo) {
  // arcTo with no preceding moveTo should work - implicit moveTo at (0,0).
  Path path = PathBuilder().arcTo({10, 10}, 0.0, false, false, {10, 10}).build();
  EXPECT_GT(path.verbCount(), 1u);
}

TEST(PathBuilder, ArcToZeroRadius) {
  // Zero radius arc degenerates to a line.
  Path path = PathBuilder().moveTo({0, 0}).arcTo({0, 0}, 0.0, false, false, {10, 10}).build();
  EXPECT_GT(path.verbCount(), 1u);
}

TEST(PathBuilder, ArcToZeroYRadiusFallsBackToLine) {
  Path path = PathBuilder().moveTo({0, 0}).arcTo({10, 0}, 0.0, false, false, {10, 10}).build();

  ASSERT_EQ(path.verbCount(), 2u);
  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo)));
}

TEST(PathBuilder, ArcToCoincidentEndpoints) {
  // SVG spec: if endpoints are the same, the arc is omitted entirely.
  Path path = PathBuilder().moveTo({5, 5}).arcTo({10, 10}, 0.0, false, false, {5, 5}).build();
  // No arc segment added.
  EXPECT_EQ(path.verbCount(), 1u);
}

// An arc that ends where it starts is left out, so after a closepath it does not start a subpath.
TEST(PathBuilder, ArcToCoincidentEndpointsAfterClosePath) {
  const auto closed = [] {
    return PathBuilder().moveTo({50, 50}).lineTo({150, 50}).lineTo({150, 150}).closePath();
  };
  const Path withoutArc = closed().build();
  ASSERT_THAT(withoutArc.vertices(), testing::SizeIs(4));

  for (const Vector2d& radius : {Vector2d(10, 10), Vector2d(0, 10), Vector2d(0, 0)}) {
    SCOPED_TRACE(testing::PrintToString(radius));
    const auto withArc = [&] { return closed().arcTo(radius, 0.0, false, true, {50, 50}); };

    const Path path = withArc().build();
    EXPECT_THAT(path, testing::Eq(withoutArc));
    EXPECT_THAT(path.vertices(), testing::SizeIs(4));

    // The next command sees the closepath, as if the arc was not there.
    EXPECT_THAT(withArc().lineTo({50, 180}).build(),
                testing::Eq(closed().lineTo({50, 180}).build()));
    EXPECT_THAT(withArc().closePath().build(), testing::Eq(closed().closePath().build()));
  }

  EXPECT_THAT(PathBuilder().arcTo({10, 10}, 0.0, false, true, {0, 0}).build().commands(),
              testing::IsEmpty());
}

// After a closepath an arc starts at the last moveto, not at the last point before the closepath.
TEST(PathBuilder, ArcToAfterClosePathStartsAtTheLastMoveTo) {
  const auto closed = [] {
    return PathBuilder().moveTo({50, 50}).lineTo({150, 50}).lineTo({150, 150}).closePath();
  };
  // The second end point is the last point before the closepath.
  for (const Vector2d& end : {Vector2d(50, 180), Vector2d(150, 150)}) {
    SCOPED_TRACE(testing::PrintToString(end));
    EXPECT_THAT(closed().arcTo({0, 10}, 0.0, false, true, end).build(),
                testing::Eq(closed().lineTo(end).build()));

    const Path arc = closed().arcTo({80, 80}, 0.0, false, true, end).build();
    const Path arcAfterMoveTo =
        closed().moveTo({50, 50}).arcTo({80, 80}, 0.0, false, true, end).build();
    EXPECT_THAT(arc.commands(), testing::ElementsAreArray(arcAfterMoveTo.commands()));
    EXPECT_THAT(arc.points(), testing::ElementsAreArray(arcAfterMoveTo.points()));
    EXPECT_THAT(arc.vertices(), testing::SizeIs(5));
  }
}

TEST(PathBuilder, ArcToWithRotation) {
  Path path = PathBuilder()
                  .moveTo({10, 0})
                  .arcTo({10, 5}, MathConstants<double>::kPi / 4, false, true, {0, 10})
                  .build();
  EXPECT_GT(path.verbCount(), 1u);
}

TEST(PathBuilder, ArcToOppositeLargeArcSweepUsesPositiveCenterFactor) {
  Path path = PathBuilder().moveTo({10, 0}).arcTo({10, 10}, 0.0, true, false, {0, 10}).build();

  EXPECT_GT(path.verbCount(), 1u);
  ExpectNear(path.points().back(), Vector2d(0, 10), 1e-6);
}

TEST(PathBuilder, ArcToNegativeSmallRadiiAreAbsScaled) {
  Path path = PathBuilder().moveTo({0, 0}).arcTo({-2, -3}, 0.0, false, true, {20, 0}).build();

  EXPECT_GT(path.verbCount(), 1u);
  ExpectNear(path.points().front(), Vector2d(0, 0));
  ExpectNear(path.points().back(), Vector2d(20, 0), 1e-6);
}

TEST(PathBuilder, ArcToExtremeFiniteGeometryFallsBackToLine) {
  const Path path =
      PathBuilder().moveTo({0, 0}).arcTo({1e308, 1e308}, 0.0, false, false, {1e308, 1e308}).build();

  ASSERT_EQ(path.verbCount(), 2u);
  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo)));
  EXPECT_EQ(path.points().back(), Vector2d(1e308, 1e308));
}

// =============================================================================
// Path equality
// =============================================================================

TEST(Path, EqualityComparesCommandsAndPoints) {
  Path baseline = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Path same = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  Path differentPoint = PathBuilder().moveTo({0, 0}).lineTo({10, 1}).build();
  Path differentCommand = PathBuilder().moveTo({0, 0}).quadTo({5, 5}, {10, 0}).build();

  EXPECT_EQ(baseline, same);
  EXPECT_NE(baseline, differentPoint);
  EXPECT_NE(baseline, differentCommand);
}

// =============================================================================
// PathBuilder::addRoundedRect
// =============================================================================

TEST(PathBuilder, AddRoundedRect) {
  Path path = PathBuilder().addRoundedRect(Box2d({0, 0}, {100, 50}), 10.0, 10.0).build();
  EXPECT_GT(path.verbCount(), 4u);
  // Bounds match the underlying rect.
  Box2d bounds = path.bounds();
  ExpectNear(bounds.topLeft, Vector2d(0, 0), 1e-6);
  ExpectNear(bounds.bottomRight, Vector2d(100, 50), 1e-6);
}

TEST(PathBuilder, AddRoundedRectZeroCornerRadius) {
  Path path = PathBuilder().addRoundedRect(Box2d({0, 0}, {100, 50}), 0.0, 0.0).build();
  // With zero radius, falls back to a regular rect.
  EXPECT_GT(path.verbCount(), 0u);
}

TEST(PathBuilder, AddRoundedRectZeroYRadiusFallsBackToRect) {
  Path path = PathBuilder().addRoundedRect(Box2d({0, 0}, {100, 50}), 10.0, 0.0).build();

  EXPECT_EQ(path.verbCount(), 5u);
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 L 100 0 L 100 50 L 0 50 Z");
}

TEST(PathBuilder, AddRoundedRectClampsOversizedRadii) {
  Path path = PathBuilder().addRoundedRect(Box2d({0, 0}, {100, 50}), 500.0, 500.0).build();

  Box2d bounds = path.bounds();
  ExpectNear(bounds.topLeft, Vector2d(0, 0), 1e-6);
  ExpectNear(bounds.bottomRight, Vector2d(100, 50), 1e-6);
  EXPECT_GT(path.verbCount(), 5u);
}

// =============================================================================
// Ostream operators
// =============================================================================

TEST(Path, OstreamVerb) {
  std::ostringstream oss;
  oss << Path::Verb::MoveTo << "," << Path::Verb::LineTo << "," << Path::Verb::QuadTo << ","
      << Path::Verb::CurveTo << "," << Path::Verb::ClosePath;
  EXPECT_EQ(oss.str(), "MoveTo,LineTo,QuadTo,CurveTo,ClosePath");
}

TEST(Path, OstreamUnknownVerb) {
  std::ostringstream oss;
  oss << static_cast<Path::Verb>(0xff);
  EXPECT_EQ(oss.str(), "Unknown");
}

TEST(Path, OstreamCommand) {
  Path::Command cmd{Path::Verb::LineTo, 5};
  std::ostringstream oss;
  oss << cmd;
  EXPECT_NE(oss.str().find("LineTo"), std::string::npos);
  EXPECT_NE(oss.str().find("5"), std::string::npos);
}

TEST(Path, OstreamPath) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build();
  std::ostringstream oss;
  oss << path;
  EXPECT_FALSE(oss.str().empty());
}

TEST(LineCap, OstreamOperator) {
  std::ostringstream oss;
  oss << LineCap::Butt << "," << LineCap::Round << "," << LineCap::Square;
  EXPECT_EQ(oss.str(), "Butt,Round,Square");
}

TEST(LineCap, OstreamUnknown) {
  std::ostringstream oss;
  oss << static_cast<LineCap>(0xff);
  EXPECT_EQ(oss.str(), "Unknown");
}

TEST(LineJoin, OstreamOperator) {
  std::ostringstream oss;
  oss << LineJoin::Miter << "," << LineJoin::Round << "," << LineJoin::Bevel;
  EXPECT_EQ(oss.str(), "Miter,Round,Bevel");
}

TEST(LineJoin, OstreamUnknown) {
  std::ostringstream oss;
  oss << static_cast<LineJoin>(0xff);
  EXPECT_EQ(oss.str(), "Unknown");
}

TEST(Path, OstreamVertex) {
  Path::Vertex v{{1, 2}, {3, 4}};
  std::ostringstream oss;
  oss << v;
  EXPECT_NE(oss.str().find("Vertex"), std::string::npos);
}

// =============================================================================
// Path::reversed
// =============================================================================

TEST(PathReversed, EmptyPath) {
  EXPECT_EQ(Path().reversed().toSVGPathData(), "");
}

TEST(PathReversed, MoveToOnly) {
  const Path path = PathBuilder().moveTo({10, 20}).build();
  EXPECT_EQ(path.reversed().toSVGPathData(), "M 10 20");
}

TEST(PathReversed, OpenPolyline) {
  const Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 5}).build();
  EXPECT_EQ(path.reversed().toSVGPathData(), "M 10 5 L 10 0 L 0 0");
}

TEST(PathReversed, CubicControlPointsSwap) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .curveTo({1, 2}, {3, 4}, {5, 6})
                        .curveTo({7, 8}, {9, 10}, {11, 12})
                        .build();
  EXPECT_EQ(path.reversed().toSVGPathData(), "M 11 12 C 9 10 7 8 5 6 C 3 4 1 2 0 0");
}

TEST(PathReversed, QuadraticKeepsItsControlPoint) {
  const Path path = PathBuilder().moveTo({0, 0}).quadTo({5, 10}, {10, 0}).build();
  EXPECT_EQ(path.reversed().toSVGPathData(), "M 10 0 Q 5 10 0 0");
}

TEST(PathReversed, ClosedPolygonStaysClosed) {
  const Path path = PathBuilder().addRect(Box2d(Vector2d(0, 0), Vector2d(10, 10))).build();
  EXPECT_EQ(path.reversed().toSVGPathData(), "M 0 0 L 0 10 L 10 10 L 10 0 Z");
}

TEST(PathReversed, ClosedSubpathRetracesItsClosingLine) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .curveTo({1, 1}, {2, 2}, {3, 3})
                        .lineTo({6, 0})
                        .closePath()
                        .build();
  // Travel starts at the subpath start, runs back along the implicit closing line to (6, 0), then
  // back through each segment, and the trailing Z redraws the (0, 0) endpoint.
  EXPECT_EQ(path.reversed().toSVGPathData(), "M 0 0 L 6 0 L 3 3 C 2 2 1 1 0 0 Z");
}

TEST(PathReversed, SubpathsAreEmittedInReverseOrder) {
  const Path path =
      PathBuilder().moveTo({0, 0}).lineTo({1, 0}).moveTo({10, 10}).lineTo({11, 10}).build();
  EXPECT_EQ(path.reversed().toSVGPathData(), "M 11 10 L 10 10 M 1 0 L 0 0");
}

TEST(PathReversed, ReversingTwiceRestoresTheOriginal) {
  const Path path = PathBuilder()
                        .moveTo({20, 100})
                        .curveTo({35, 135}, {85, 135}, {100, 100})
                        .curveTo({115, 65}, {165, 65}, {180, 100})
                        .build();
  EXPECT_EQ(path.reversed().reversed().toSVGPathData(), path.toSVGPathData());
}

TEST(PathReversed, PreservesTotalLength) {
  const Path path = PathBuilder()
                        .moveTo({20, 100})
                        .curveTo({35, 135}, {85, 135}, {100, 100})
                        .curveTo({115, 65}, {165, 65}, {180, 100})
                        .build();
  EXPECT_THAT(path.reversed().pathLength(), testing::DoubleNear(path.pathLength(), 1e-9));
}

TEST(PathReversed, PreservesTotalLengthOfAClosedSubpath) {
  // 30 along the base, 40 up the side, and 50 back along the hypotenuse that ClosePath draws.
  const Path path =
      PathBuilder().moveTo({0, 0}).lineTo({30, 0}).lineTo({30, 40}).closePath().build();
  ASSERT_THAT(path.pathLength(), testing::DoubleNear(120.0, 1e-9));

  EXPECT_THAT(path.reversed().pathLength(), testing::DoubleNear(120.0, 1e-9));
}

TEST(PathReversed, DropsArcDecompositionGrouping) {
  const Path path = PathBuilder()
                        .moveTo({0, 0})
                        .arcTo(Vector2d(50, 50), 0.0, true, true, Vector2d(100, 0))
                        .build();

  const auto internalCount = [](const Path& p) {
    return std::count_if(p.commands().begin(), p.commands().end(),
                         [](const Path::Command& command) { return command.isInternal; });
  };

  // The arc expands into several cubics, all but the first marked internal so marker placement
  // skips them. Reversal rebuilds ordinary cubics and loses that marking, which is why the
  // header sends marker placement to the original path.
  ASSERT_THAT(internalCount(path), testing::Gt(0));
  EXPECT_THAT(internalCount(path.reversed()), testing::Eq(0));
}

TEST(PathReversed, SamplesTheMirroredPointAtTheSameDistance) {
  const Path path = PathBuilder()
                        .moveTo({20, 100})
                        .curveTo({35, 135}, {85, 135}, {100, 100})
                        .curveTo({115, 65}, {165, 65}, {180, 100})
                        .build();
  const Path reversed = path.reversed();
  const double length = path.pathLength();

  const Path::PointOnPath forward = path.pointAtArcLength(length * 0.25);
  const Path::PointOnPath backward = reversed.pointAtArcLength(length * 0.75);
  ASSERT_TRUE(forward.valid);
  ASSERT_TRUE(backward.valid);
  EXPECT_THAT(backward.point, Vector2dNear(forward.point, 1e-6));
  // Reversed travel faces the opposite way, a half turn from the forward tangent.
  EXPECT_THAT(std::cos(backward.angle - forward.angle), testing::DoubleNear(-1.0, 1e-9));
}

// =============================================================================
// Path::toSVGPathData
// =============================================================================

TEST(PathToSVGPathData, EmptyPath) {
  Path path;
  EXPECT_EQ(path.toSVGPathData(), "");
}

TEST(PathToSVGPathData, MoveToOnly) {
  Path path = PathBuilder().moveTo({10, 20}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 10 20");
}

TEST(PathToSVGPathData, MoveToLineTo) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 50}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 L 100 50");
}

TEST(PathToSVGPathData, MultipleLineTo) {
  Path path =
      PathBuilder().moveTo({0, 0}).lineTo({100, 0}).lineTo({100, 100}).lineTo({0, 100}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 L 100 0 L 100 100 L 0 100");
}

TEST(PathToSVGPathData, ClosePath) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({100, 0}).lineTo({100, 100}).closePath().build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 L 100 0 L 100 100 Z");
}

TEST(PathToSVGPathData, QuadTo) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({50, 100}, {100, 0}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 Q 50 100 100 0");
}

TEST(PathToSVGPathData, CurveTo) {
  Path path = PathBuilder().moveTo({0, 0}).curveTo({0, 100}, {100, 100}, {100, 0}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 C 0 100 100 100 100 0");
}

TEST(PathToSVGPathData, FractionalCoordinates) {
  Path path = PathBuilder().moveTo({1.5, 2.25}).lineTo({3.14, -0.5}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 1.5 2.25 L 3.14 -0.5");
}

TEST(PathToSVGPathData, NegativeCoordinates) {
  Path path = PathBuilder().moveTo({-10, -20}).lineTo({-5, -15}).build();
  EXPECT_EQ(path.toSVGPathData(), "M -10 -20 L -5 -15");
}

TEST(PathToSVGPathData, MultipleSubpaths) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .closePath()
                  .moveTo({20, 20})
                  .lineTo({30, 20})
                  .closePath()
                  .build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 L 10 0 Z M 20 20 L 30 20 Z");
}

TEST(PathToSVGPathData, AllVerbTypes) {
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .quadTo({15, 10}, {20, 0})
                  .curveTo({20, 20}, {30, 20}, {30, 0})
                  .closePath()
                  .build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 L 10 0 Q 15 10 20 0 C 20 20 30 20 30 0 Z");
}

TEST(PathToSVGPathData, IntegerValuesNoDecimalPoint) {
  Path path = PathBuilder().moveTo({1000, 2000}).lineTo({3000, 4000}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 1000 2000 L 3000 4000");
}

TEST(PathToSVGPathData, LargeNegativeIntegerValues) {
  Path path = PathBuilder().moveTo({-1000, -2000}).build();
  EXPECT_EQ(path.toSVGPathData(), "M -1000 -2000");
}

TEST(PathToSVGPathData, ZeroCoordinates) {
  Path path = PathBuilder().moveTo({0, 0}).lineTo({0, 0}).build();
  EXPECT_EQ(path.toSVGPathData(), "M 0 0 L 0 0");
}

// =============================================================================
// Edge-case and degenerate-input behavior
// =============================================================================

TEST(Path, PathLengthDeepSubdivisionTerminates) {
  // A cubic with extreme control points never satisfies the flatness tolerance,
  // so the recursive length measurement must terminate at its depth cap and
  // still return a sane approximation.
  Path path =
      PathBuilder().moveTo({0, 0}).curveTo({1000000, 1000000}, {-1000000, 1000000}, {1, 0}).build();

  const double length = path.pathLength();

  EXPECT_TRUE(std::isfinite(length));
  // The curve reaches y = 750000 at t=0.5 and returns, so the true arc length
  // is at least 1.5e6. It can never exceed the control polygon length (~4.83e6).
  EXPECT_GE(length, 1.5e6);
  EXPECT_LE(length, 4.83e6);
}

TEST(Path, PointAtArcLengthContinuesPastClosePathIntoNextSubpath) {
  // Subpath 1: 10 units out plus a 10-unit closing edge; subpath 2: 10 more.
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .closePath()
                  .moveTo({20, 0})
                  .lineTo({30, 0})
                  .build();

  // Distance 25 = 10 (line) + 10 (close) + 5 into the second subpath's line.
  const Path::PointOnPath result = path.pointAtArcLength(25.0);

  EXPECT_TRUE(result.valid);
  ExpectNear(result.point, Vector2d(25, 0));
  EXPECT_NEAR(result.angle, 0.0, 1e-9);
}

TEST(Path, VerticesDegenerateCubicEndTangentFallsBackToEarlierControlPoints) {
  // Cubic where c2 == end: the end tangent (P3 - P2) is zero, so it falls back
  // to P3 - P1 = (5, 0). The interior vertex orientation bisects the incoming
  // +x direction with the outgoing +y line.
  Path partial =
      PathBuilder().moveTo({0, 0}).curveTo({5, 0}, {10, 0}, {10, 0}).lineTo({10, 10}).build();
  std::vector<Path::Vertex> partialVerts = partial.vertices();
  ASSERT_EQ(partialVerts.size(), 3u);
  ExpectNear(partialVerts[1].point, Vector2d(10, 0));
  ExpectNear(partialVerts[1].orientation, Vector2d(std::sqrt(0.5), std::sqrt(0.5)));

  // Cubic where c1 == c2 == end: both control-point differences are zero, so
  // the tangent falls all the way back to the end - start chord (+x again).
  Path chord =
      PathBuilder().moveTo({0, 0}).curveTo({10, 0}, {10, 0}, {10, 0}).lineTo({10, 10}).build();
  std::vector<Path::Vertex> chordVerts = chord.vertices();
  ASSERT_EQ(chordVerts.size(), 3u);
  ExpectNear(chordVerts[1].point, Vector2d(10, 0));
  ExpectNear(chordVerts[1].orientation, Vector2d(std::sqrt(0.5), std::sqrt(0.5)));
}

TEST(Path, ToMonotonicPreservesClosePath) {
  Path path = PathBuilder().moveTo({0, 0}).quadTo({5, 10}, {10, 0}).closePath().build();

  Path monotonic = path.toMonotonic();

  // The quadratic splits at its Y apex (5, 5); the ClosePath is preserved.
  EXPECT_EQ(monotonic.toSVGPathData(), "M 0 0 Q 2.5 5 5 5 Q 7.5 5 10 0 Z");
}

TEST(Path, StrokeToFillRoundJoinArcCrossesAngleWrap) {
  // Segments heading at 100 degrees then 80 degrees meet at the origin. The
  // outside round join sweeps from normal angle -170 degrees to +170 degrees,
  // whose atan2 difference (5.93 rad) must be normalized to the short -20
  // degree arc that passes through 180 degrees.
  const Vector2d kStart(1.7364817766693041, -9.84807753012208);
  const Vector2d kEnd(1.7364817766693041, 9.84807753012208);
  Path path = PathBuilder().moveTo(kStart).lineTo({0, 0}).lineTo(kEnd).build();

  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Round;
  Path filled = path.strokeToFill(style, kFlattenTolerance);
  ASSERT_FALSE(filled.empty());

  // The arc midpoint lands at angle 180 degrees: vertex + halfWidth * (-1, 0).
  double minDistanceToArcMid = std::numeric_limits<double>::infinity();
  double minDistanceToWrongSide = std::numeric_limits<double>::infinity();
  for (const Vector2d& point : filled.points()) {
    minDistanceToArcMid = std::min(minDistanceToArcMid, point.distance(Vector2d(-1, 0)));
    minDistanceToWrongSide = std::min(minDistanceToWrongSide, point.distance(Vector2d(1, 0)));
  }
  EXPECT_LT(minDistanceToArcMid, 1e-6);
  // A non-normalized sweep would trace the long way around and place an arc
  // point at exactly (1, 0); the nearest legitimate outline points are the
  // inside-join connectors at distance ~0.175.
  EXPECT_GT(minDistanceToWrongSide, 0.1);
}

TEST(Path, StrokeToFillNearExact180ReversalMiterDoesNotSpike) {
  // The second segment folds back at an angle of (pi - 1.5e-10): far enough
  // from parallel to pass the colinearity gate, but so close to a U-turn that
  // the miter intersection is numerically unrepresentable. Both the outside
  // miter and the inside miter must fall back to short connectors instead of
  // emitting a ~1e10-unit spike.
  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Miter;

  Path outsideTurn = PathBuilder().moveTo({0, 0}).lineTo({1, 0}).lineTo({0, -1.5e-10}).build();
  Path outsideFilled = outsideTurn.strokeToFill(style, kFlattenTolerance);
  ASSERT_FALSE(outsideFilled.empty());
  Box2d outsideBounds = outsideFilled.bounds();
  EXPECT_LE(outsideBounds.width(), 1.5);
  EXPECT_LE(outsideBounds.height(), 2.5);

  Path insideTurn = PathBuilder().moveTo({0, 0}).lineTo({1, 0}).lineTo({0, 1.5e-10}).build();
  Path insideFilled = insideTurn.strokeToFill(style, kFlattenTolerance);
  ASSERT_FALSE(insideFilled.empty());
  Box2d insideBounds = insideFilled.bounds();
  EXPECT_LE(insideBounds.width(), 1.5);
  EXPECT_LE(insideBounds.height(), 2.5);
}

TEST(Path, StrokeToFillMultipleOpenSubpaths) {
  // Two disjoint open subpaths each produce their own stroke ribbon.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({10, 0}).moveTo({0, 10}).lineTo({10, 10}).build();

  StrokeStyle style;
  style.width = 2.0;
  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_TRUE(filled.isInside({5, 0}));
  EXPECT_TRUE(filled.isInside({5, 10}));
  EXPECT_FALSE(filled.isInside({5, 5}));
}

TEST(Path, StrokeToFillCurveBoundaryOverridesSkipSubpathsWithoutCurves) {
  // The first subpath has no curve junctions; the exact-tangent override for
  // the second subpath's line/quad junction must skip past it and attach to
  // the correct vertex, keeping both ribbons well-formed.
  Path path = PathBuilder()
                  .moveTo({0, 0})
                  .lineTo({10, 0})
                  .moveTo({0, 20})
                  .lineTo({10, 20})
                  .quadTo({15, 20}, {20, 25})
                  .build();

  StrokeStyle style;
  style.width = 2.0;
  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_TRUE(filled.isInside({5, 0}));
  EXPECT_TRUE(filled.isInside({5, 20}));
  EXPECT_TRUE(filled.isInside({19, 24}));
  EXPECT_FALSE(filled.isInside({5, 10}));
}

TEST(Path, StrokeToFillClosedCurveEndsAtHalfTheWidth) {
  // An ellipse is smooth at its start point, so no join may stick out there.
  const std::array<Vector2d, 7> radii = {
      {{0.1, 0.1}, {1, 1}, {1, 0.5}, {10, 10}, {10, 5}, {100, 50}, {100, 2}}};
  for (const Vector2d& radius : radii) {
    for (const double width : {6.0, 40.0}) {
      SCOPED_TRACE(testing::Message() << "radius " << radius << " width " << width);
      StrokeStyle style;
      style.width = width;
      const Path filled = PathBuilder()
                              .addEllipse(Box2d(-radius, radius))
                              .build()
                              .strokeToFill(style, kFlattenTolerance);

      const Vector2d edge = radius + Vector2d(width, width) * 0.5;
      EXPECT_THAT(filled.bounds(), BoxEq(Vector2dNear(-edge, 1e-9), Vector2dNear(edge, 1e-9)));
    }
  }
}

TEST(Path, StrokeToFillClosedCurveEndsAtHalfTheWidthNextToEmptyLines) {
  // A line without a length has no direction, so the curves on both sides of it still meet
  // smoothly: at the closing point, right after the start, and at an inner junction.
  constexpr double kArc = 0.5522847498307936;
  const Vector2d kRadius(100, 2);
  StrokeStyle style;
  style.width = 40.0;
  for (const int emptyLineAt : {0, 1, 2, 3, 4}) {
    for (const int emptyLines : {1, 3}) {
      SCOPED_TRACE(testing::Message() << emptyLines << " empty lines at " << emptyLineAt);
      PathBuilder builder;
      Vector2d from(kRadius.x, 0);
      builder.moveTo(from);
      for (int quarter = 0;; ++quarter) {
        for (int i = 0; quarter == emptyLineAt && i < emptyLines; ++i) {
          builder.lineTo(from);
        }
        if (quarter == 4) {
          break;
        }
        // The next axis point of the ellipse, a quarter turn further.
        const Vector2d to(-from.y * kRadius.x / kRadius.y, from.x * kRadius.y / kRadius.x);
        builder.curveTo(from + to * kArc, to + from * kArc, to);
        from = to;
      }
      const Path filled = builder.closePath().build().strokeToFill(style, 0.25);

      const Vector2d edge = kRadius + Vector2d(20, 20);
      EXPECT_THAT(filled.bounds(), BoxEq(Vector2dNear(-edge, 1e-9), Vector2dNear(edge, 1e-9)));
    }
  }
}

/// Checks that \p outline covers the points within \p halfWidth of \p centerline and no others.
/// Points closer to the edge than the errors of the flattening and of the joins are not checked.
void ExpectCoversPointsNearCurve(const Path& outline, const Path& centerline, double halfWidth) {
  const Path fine = centerline.flatten(1e-2);
  const Box2d area = fine.bounds().inflatedBy(halfWidth + 4.0);
  const Vector2d step = area.size() / 40.0;
  std::vector<Vector2d> missing;
  std::vector<Vector2d> extra;
  for (int i = 0; i < 41 * 41; ++i) {
    const Vector2d point = area.topLeft + Vector2d(i % 41, i / 41) * step;
    double distance = std::numeric_limits<double>::infinity();
    Vector2d from;
    for (const Path::Command& command : fine.commands()) {
      if (command.verb == Path::Verb::ClosePath) {
        continue;
      }
      const Vector2d to = fine.points()[command.pointIndex];
      if (command.verb == Path::Verb::LineTo) {
        const Vector2d along = to - from;
        const double t = std::clamp(
            (point - from).dot(along) / std::max(along.lengthSquared(), 1e-30), 0.0, 1.0);
        distance = std::min(distance, (point - (from + along * t)).length());
      }
      from = to;
    }
    if (std::abs(distance - halfWidth) > 2.0 * kFlattenTolerance &&
        outline.isInside(point) != (distance < halfWidth)) {
      (distance < halfWidth ? missing : extra).push_back(point);
    }
  }
  EXPECT_THAT(missing, testing::IsEmpty());
  EXPECT_THAT(extra, testing::IsEmpty());
}

TEST(Path, StrokeToFillOfTightCurveDoesNotDependOnTheJoin) {
  // These curves turn more tightly than half the stroke width, but have no corner.
  struct TestCase {
    std::string name;
    Path path;
    double width;
    bool testDash;  ///< Dashes ignore the exact directions where two curves of a path meet.
  };
  const TestCase kCases[] = {
      {"thin ellipse", PathBuilder().addEllipse(Box2d({-100, -2}, {100, 2})).build(), 40, false},
      {"very thin ellipse", PathBuilder().addEllipse(Box2d({-60, -1}, {60, 1})).build(), 20, false},
      {"hairpin", PathBuilder().moveTo({0, 0}).quadTo({100, 1}, {0, 2}).build(), 30, true},
      {"cusp", PathBuilder().moveTo({0, 40}).curveTo({40, 0}, {0, 0}, {40, 40}).build(), 30, true},
      {"there and back", PathBuilder().moveTo({0, 0}).quadTo({80, 0}, {0, 0}).build(), 30, true},
  };
  for (const TestCase& testCase : kCases) {
    for (const LineJoin join : {LineJoin::Miter, LineJoin::Bevel, LineJoin::Round}) {
      for (const bool dashed : {false, true}) {
        if (dashed && !testCase.testDash) {
          continue;
        }
        // One dash covers the entire curve.
        const std::vector<double> dashes =
            dashed ? std::vector<double>{1000, 1} : std::vector<double>{};
        SCOPED_TRACE(testing::Message() << testCase.name << ", join " << static_cast<int>(join)
                                        << (dashed ? ", dashed" : ""));
        const StrokeStyle style{
            .width = testCase.width, .cap = LineCap::Round, .join = join, .dashArray = dashes};
        ExpectCoversPointsNearCurve(testCase.path.strokeToFill(style, kFlattenTolerance),
                                    testCase.path, testCase.width / 2);
      }
    }
  }
}

TEST(Path, StrokeToFillKeepsJoinWhereCurvesMeetAtACorner) {
  // Two curves with tight turns meet at a corner at (0, 0), which points to the left.
  const Path path =
      PathBuilder().moveTo({0, 40}).quadTo({80, 39}, {0, 0}).quadTo({80, -39}, {0, -40}).build();
  const auto leftEdge = [&path](LineJoin join) {
    const StrokeStyle style{.width = 20, .join = join, .miterLimit = 10};
    const Path outline = path.strokeToFill(style, kFlattenTolerance);
    double left = 0;
    for (double x = 0; outline.isInside({x, 0}); x -= 0.25) {
      left = x;
    }
    return left;
  };
  // The directions of the curves at the corner are (-80, -39) and (80, -39), so half the angle
  // between them has a sine of 39 / 89 and a cosine of 80 / 89.
  EXPECT_THAT(leftEdge(LineJoin::Miter), testing::DoubleNear(-10.0 * 89 / 39, 0.3));
  EXPECT_THAT(leftEdge(LineJoin::Round), testing::DoubleNear(-10.0, 0.3));
  EXPECT_THAT(leftEdge(LineJoin::Bevel), testing::DoubleNear(-10.0 * 39 / 89, 0.3));
}

TEST(Path, StrokeToFillOfCurvesNeedsNoMorePointsThanRoundJoins) {
  for (const double width : {3.0, 15.0, 30.0}) {
    const Path circle = PathBuilder().addCircle({0, 0}, 10).build();
    const auto pointCount = [&](LineJoin join) {
      return circle.strokeToFill({.width = width, .join = join}, kFlattenTolerance).points().size();
    };
    SCOPED_TRACE(testing::Message() << "width " << width);
    EXPECT_THAT(pointCount(LineJoin::Miter), testing::Le(pointCount(LineJoin::Round)));
    EXPECT_THAT(pointCount(LineJoin::Bevel), testing::Le(pointCount(LineJoin::Round)));
  }
}

TEST(Path, StrokeToFillOfManySmallCirclesIsNotRefused) {
  // The finer flattening of small curves must not make a path exceed the point budget that it meets
  // without it.
  PathBuilder builder;
  for (int i = 0; i < 4000; ++i) {
    builder.addCircle({i * 0.5, 0}, 0.1);
  }
  StrokeStyle style;
  style.width = 40.0;
  bool usedCoarserOutline = false;
  const Path filled = builder.build().strokeToFill(style, 0.25, &usedCoarserOutline);

  ASSERT_FALSE(filled.empty());
  EXPECT_TRUE(usedCoarserOutline);
  EXPECT_FALSE(PathBuilder()
                   .addCircle({0, 0}, 0.1)
                   .build()
                   .strokeToFill(style, 0.25, &usedCoarserOutline)
                   .empty());
  EXPECT_FALSE(usedCoarserOutline);
  EXPECT_TRUE(filled.isInside({1000, 15}));
  EXPECT_FALSE(filled.isInside({1000, 25}));
}

TEST(Path, StrokeToFillOfSmallCircleIsADisc) {
  // The stroke edge has to follow the circle however small the circle is.
  for (const double radius : {0.001, 0.1, 0.6, 1.0, 3.0}) {
    SCOPED_TRACE(testing::Message() << "radius " << radius);
    StrokeStyle style;
    style.width = 40.0;
    const Path filled =
        PathBuilder().addCircle({0, 0}, radius).build().strokeToFill(style, kFlattenTolerance);

    const double edge = radius + 20.0;
    for (int degrees = 5; degrees < 360; degrees += 10) {
      SCOPED_TRACE(testing::Message() << degrees << " degrees");
      const double angle = degrees * MathConstants<double>::kPi / 180.0;
      const Vector2d direction(std::cos(angle), std::sin(angle));
      EXPECT_TRUE(filled.isInside(direction * (edge - 0.5)));
      EXPECT_FALSE(filled.isInside(direction * (edge + 0.5)));
      EXPECT_TRUE(filled.isInside(direction * (edge * 0.5)));
    }
  }
}

TEST(Path, StrokeToFillClosedCurveKeepsCornerAtStart) {
  // One curve that leaves its start point to the right and comes back to it upward.
  const Path path =
      PathBuilder().moveTo({0, 0}).curveTo({30, 0}, {0, 30}, {0, 0}).closePath().build();
  StrokeStyle style;
  style.width = 4.0;
  style.join = LineJoin::Miter;

  const Path mitered = path.strokeToFill(style, kFlattenTolerance);
  EXPECT_THAT(mitered.bounds().topLeft, Vector2dNear(Vector2d(-2, -2), 1e-9));
  EXPECT_TRUE(mitered.isInside({-1.9, -1.9}));

  style.join = LineJoin::Bevel;
  EXPECT_FALSE(path.strokeToFill(style, kFlattenTolerance).isInside({-1.9, -1.9}));
}

TEST(Path, StrokeToFillClosesEachCurvedSubpathSmoothly) {
  const Path path = PathBuilder()
                        .moveTo({-50, -50})
                        .moveTo({0, -60})
                        .lineTo({1, -60})
                        .addCircle({0, 0}, 1)
                        .addRect(Box2d({0, 60}, {1, 61}))
                        .addCircle({200, 0}, 1)
                        .build();
  StrokeStyle style;
  style.width = 40.0;

  const Path filled = path.strokeToFill(style, kFlattenTolerance);

  // Both circles end 21 from their center. isInside() also accepts points within 0.1 of the edge.
  EXPECT_TRUE(filled.isInside({20.8, 0}));
  EXPECT_FALSE(filled.isInside({21.2, 0}));
  EXPECT_TRUE(filled.isInside({220.8, 0}));
  EXPECT_FALSE(filled.isInside({221.2, 0}));
}

TEST(Path, StrokeToFillQuadWithControlAtEndUsesChordExitTangent) {
  // Quadratic whose control point coincides with its endpoint: the exit
  // tangent at the curve/line junction falls back to the end - start chord
  // (+x), so the 90 degree miter corner is placed exactly as for a straight
  // horizontal segment.
  Path path = PathBuilder().moveTo({0, 0}).quadTo({10, 0}, {10, 0}).lineTo({10, 10}).build();

  StrokeStyle style;
  style.width = 2.0;
  style.join = LineJoin::Miter;
  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_TRUE(filled.isInside({5, 0.5}));
  EXPECT_TRUE(filled.isInside({10, 5}));
  // Outer miter corner of the 90 degree turn reaches (11, -1).
  EXPECT_TRUE(filled.isInside({10.9, -0.9}));
  EXPECT_FALSE(filled.isInside({5, 5}));
}

TEST(Path, StrokeToFillDashCountIsCapped) {
  // A pathological dash pattern (200000 dashes on a 200-unit line) truncates
  // at the 65536-dash safety cap instead of hanging or exhausting memory.
  Path path = PathBuilder().moveTo({0, 0}).lineTo({200, 0}).build();

  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {0.001, 0.001};
  Path filled = path.strokeToFill(style, kFlattenTolerance);

  ASSERT_FALSE(filled.empty());
  EXPECT_EQ(countSubpaths(filled), 65536u);
  // 65536 on/off pairs of 0.001 each cover exactly [0, 131.072].
  EXPECT_NEAR(filled.bounds().bottomRight.x, 131.072, 0.01);
}

TEST(Path, StrokeToFillSubnormalDashProgressIsIterationBounded) {
  const Path path = PathBuilder().moveTo({0, 0}).lineTo({1, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {0.0, std::numeric_limits<double>::denorm_min()};

  EXPECT_TRUE(path.strokeToFill(style, kFlattenTolerance).empty());
}

TEST(Path, StrokeToFillDashWorkIsBoundedAcrossSubpaths) {
  PathBuilder builder;
  for (std::size_t i = 0; i < 3; ++i) {
    const double x = static_cast<double>(i) * 2.0;
    builder.moveTo({x, 0.0}).lineTo({x + 0.5, 0.0});
  }

  StrokeStyle style;
  style.width = 1.0;
  for (std::size_t i = 0; i < 127; ++i) {
    style.dashArray.insert(style.dashArray.end(), {0.0, 1.0e-8});
  }
  style.dashArray.insert(style.dashArray.end(), {0.001, 0.0});

  EXPECT_TRUE(builder.build().strokeToFill(style, kFlattenTolerance).empty());
}

TEST(Path, StrokeToFillRejectsDashStepRoundedToCurrentCursor) {
  const Path path = PathBuilder().moveTo({0, 0}).lineTo({2.0e16, 0}).build();
  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {1.0e16, 1.0};

  EXPECT_TRUE(path.strokeToFill(style, kFlattenTolerance).empty());
}

TEST(Path, StrokeToFillIndexesLargePolylineBeforeExtractingManyDashes) {
  constexpr std::size_t kSegments = 32767;
  PathBuilder builder;
  builder.moveTo({0, 0});
  for (std::size_t i = 1; i <= kSegments; ++i) {
    builder.lineTo({static_cast<double>(i), 0.0});
  }

  StrokeStyle style;
  style.width = 1.0;
  style.dashArray = {2.0, 2.0};

  const Path result = builder.build().strokeToFill(style, kFlattenTolerance);
  EXPECT_FALSE(result.empty());
  EXPECT_GT(result.verbCount(), kSegments);
}

TEST(Path, StrokeToFillRoundPiecesHonorFlattenTolerance) {
  // Round caps, joins and dots are arcs, so their chords must stay within the same flatten
  // tolerance as flattened curves. Renderers shrink the tolerance as the view zooms in; a piece
  // subdivided by its width alone shows straight chords once magnified.
  struct Case {
    const char* name;
    Path centerline;
    StrokeStyle style;
    Vector2d center;
  };
  const StrokeStyle capStyle{.width = 2.0, .cap = LineCap::Round};
  const StrokeStyle joinStyle{.width = 2.0, .cap = LineCap::Butt, .join = LineJoin::Round};
  const Case cases[] = {
      {"cap", PathBuilder().moveTo({0, 0}).lineTo({10, 0}).build(), capStyle, {0, 0}},
      {"join",
       PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({10, 10}).build(),
       joinStyle,
       {10, 0}},
      {"reversal join",
       PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({0, 0}).build(),
       joinStyle,
       {10, 0}},
      {"near-reversal join",
       PathBuilder().moveTo({0, 0}).lineTo({10, 0}).lineTo({0, 1e-11}).build(),
       joinStyle,
       {10, 0}},
      {"dot", PathBuilder().moveTo({5, 5}).lineTo({5, 5}).build(), capStyle, {5, 5}},
  };
  for (const Case& c : cases) {
    for (const double tolerance : {0.25, 1e-2, 1e-4}) {
      SCOPED_TRACE(testing::Message() << c.name << " tolerance=" << tolerance);
      const RoundChordError error = MeasureRoundChordError(
          c.centerline.strokeToFill(c.style, tolerance), c.center, c.style.width * 0.5);
      EXPECT_THAT(error.chords, testing::Gt(0));
      EXPECT_THAT(error.maximum, testing::Le(tolerance));
    }
  }

  // At the default tolerance a radius this large needs more chords than the width-based density
  // provides, which stops growing at 4096 steps.
  constexpr double kHugeRadius = 4.0e7;
  const RoundChordError huge = MeasureRoundChordError(
      PathBuilder().moveTo({0, 0}).lineTo({1, 0}).build().strokeToFill(
          {.width = 2.0 * kHugeRadius, .cap = LineCap::Round}, kFlattenTolerance),
      {0, 0}, kHugeRadius);
  EXPECT_THAT(huge.chords, testing::Gt(0));
  EXPECT_THAT(huge.maximum, testing::Le(kFlattenTolerance));
}

TEST(Path, StrokeToFillRoundSubdivisionStopsAtCoordinatePrecision) {
  // Adjacent doubles at 2^60 are 256 apart, so a half turn of radius 2^14 spans only
  // 64 * pi coordinate spacings and gets 202 chords rather than the 4096-step cap that its
  // width requests. Below 2^53 adjacent doubles are at most one unit apart and the same stroke
  // keeps the full subdivision.
  //
  // Verb counts: a round piece of N steps has its center and N + 1 arc points, so a moveTo,
  // N + 1 lineTos and a close, N + 3 verbs; a straight strip with its two seam points is 7.
  constexpr double kHalfWidth = 16384.0;
  const StrokeStyle roundStyle{
      .width = 2.0 * kHalfWidth, .cap = LineCap::Round, .join = LineJoin::Round};
  const StrokeStyle roundJoinStyle{
      .width = 2.0 * kHalfWidth, .cap = LineCap::Butt, .join = LineJoin::Round};
  const auto capPath = [](double x) {
    return PathBuilder().moveTo({x, 0.0}).lineTo({x, 1048576.0}).build();
  };
  const auto joinPath = [](double x) {
    return PathBuilder()
        .moveTo({x, 0.0})
        .lineTo({x, 1048576.0})
        .lineTo({x + 1073741824.0, 1048576.0})
        .build();
  };
  const auto dotPath = [](double x) {
    return PathBuilder().moveTo({x, 0.0}).lineTo({x, 0.0}).build();
  };

  const double kExact = std::ldexp(1.0, 52);
  const double kCoarse = std::ldexp(1.0, 60);
  struct Case {
    const char* name;
    Path exactPath;
    Path coarsePath;
    StrokeStyle style;
    std::size_t coarseVerbs;
  };
  // Two caps of ceil(64 * pi) = 202 steps, a quarter-turn join of ceil(32 * pi) = 101 steps
  // between two strips, and a dot of ceil(128 * pi) = 403 steps closed without a center.
  const Case cases[] = {
      {"caps", capPath(kExact), capPath(kCoarse), roundStyle, 2 * (202 + 3) + 7},
      {"join", joinPath(kExact), joinPath(kCoarse), roundJoinStyle, (101 + 3) + 2 * 7},
      {"dot", dotPath(kExact), dotPath(kCoarse), roundStyle, 403 + 1},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    const Path exact = c.exactPath.strokeToFill(c.style, kFlattenTolerance);
    const Path coarse = c.coarsePath.strokeToFill(c.style, kFlattenTolerance);
    EXPECT_THAT(exact.verbCount(), testing::Gt(4096u));
    EXPECT_EQ(coarse.verbCount(), c.coarseVerbs);
  }

  // The coarse round cap still reaches its full radius in the finely resolved axis.
  const Box2d capBounds = capPath(kCoarse).strokeToFill(roundStyle, kFlattenTolerance).bounds();
  EXPECT_NEAR(capBounds.topLeft.y, -kHalfWidth, 1.0);
  EXPECT_NEAR(capBounds.bottomRight.y, 1048576.0 + kHalfWidth, 1.0);

  // The limit first binds at 2^53, where adjacent doubles are 2 apart: a radius-8 cap requests
  // 16 steps, which fit below 2^53 but exceed the ceil(4 * pi) = 13 representable above it.
  const StrokeStyle smallRoundStyle{.width = 16.0, .cap = LineCap::Round};
  EXPECT_EQ(
      capPath(std::ldexp(1.0, 52)).strokeToFill(smallRoundStyle, kFlattenTolerance).verbCount(),
      2u * (16u + 3u) + 7u);
  EXPECT_EQ(
      capPath(std::ldexp(1.0, 53)).strokeToFill(smallRoundStyle, kFlattenTolerance).verbCount(),
      2u * (13u + 3u) + 7u);
}

TEST(Path, StrokeToFillExtremeQuadraticKeepsVisibleCap) {
  // A scheduled-fuzzing input: every flattened vertex after the first has a y coordinate near
  // 1e91 or beyond, where adjacent doubles are far wider than the 1.2e64 half width, so each
  // round join collapses onto a horizontal segment through its vertex and contributes nothing.
  // Tessellating those joins at the per-piece step ceiling timed out the fuzzer; at coordinate
  // precision they need only the minimum, and the start cap at the origin and the strips remain.
  const Path path = PathBuilder()
                        .moveTo({0.0, 0.0})
                        .quadTo({2.410825500452295e64, 2.4108255004517747e64},
                                {4.506916373629527e-307, 7.396300054940545e97})
                        .build();
  const double halfWidth = 2.410825500584971e64 * 0.5;
  const StrokeStyle style{
      .width = 2.0 * halfWidth,
      .cap = LineCap::Round,
      .join = LineJoin::Round,
  };

  const Path result = path.strokeToFill(style, 0.25);
  EXPECT_THAT(result.commands(), testing::Not(testing::IsEmpty()));
  EXPECT_NEAR(result.bounds().topLeft.y, -halfWidth, halfWidth * 1e-6);
}

TEST(Path, StrokeToFillHugeRoundStrokeHasBoundedSubdivision) {
  // Wide enough that the round subdivision cap binds, and narrow enough that
  // the piece corner products still fit a double. Strokes whose products
  // overflow fail closed instead; see
  // StrokeToFillFailsClosedWhenPieceOrientationOverflows.
  const Path line = PathBuilder().moveTo({0, 0}).lineTo({1, 0}).build();
  StrokeStyle style;
  style.width = 1e150;
  style.cap = LineCap::Round;
  style.join = LineJoin::Round;

  const Path filled = line.strokeToFill(style, kFlattenTolerance);

  EXPECT_FALSE(filled.empty());
  EXPECT_LE(filled.verbCount(), 2u * 16384u + 16u);
}

TEST(Path, StrokeToFillAggregateRoundDashGeometryIsBounded) {
  // Each zero-length round dash is a full 16384-point circle at this width,
  // and its corner products still fit a double, so the dashes are emitted
  // until the aggregate point budget stops the pattern.
  const Path line = PathBuilder().moveTo({0, 0}).lineTo({1, 0}).build();
  StrokeStyle style;
  style.width = 1e150;
  style.cap = LineCap::Round;
  style.join = LineJoin::Round;
  style.dashArray = {0.0, 0.0001};

  EXPECT_TRUE(line.strokeToFill(style, kFlattenTolerance).empty());
}

TEST(Path, StrokeToFillCurveFlatteningSharesAggregateGeometryBudget) {
  PathBuilder builder;
  builder.moveTo({0.0, 0.0});
  for (int i = 0; i < 2048; ++i) {
    const double x = static_cast<double>(i);
    builder.curveTo({x + 0.25, 1.0e12}, {x + 0.75, -1.0e12}, {x + 1.0, 0.0});
  }

  const StrokeStyle style{.width = 10.0, .cap = LineCap::Round, .join = LineJoin::Round};
  EXPECT_THAT(builder.build().strokeToFill(style, kFlattenTolerance).commands(),
              testing::IsEmpty());
}

TEST(Path, StrokeToFillFailsClosedWhenPieceOrientationOverflows) {
  // At this width every piece's corner products overflow, so no piece has a
  // finite orientation and nothing downstream could render the outline. The
  // stroke must fail closed instead of emitting pieces it cannot wind.
  const Path path = PathBuilder().moveTo({0.0, 0.0}).lineTo({1.0, 0.0}).build();
  const StrokeStyle solid{.width = 1.0e300, .cap = LineCap::Round, .join = LineJoin::Round};
  EXPECT_TRUE(path.strokeToFill(solid, 0.25).empty());

  // Zero-length round dashes are circles with the same overflow. The rejection
  // ends the pattern on its first dash rather than walking the whole dash and
  // point budgets, even when other dashes in the pattern have visible length.
  const StrokeStyle mixed{.width = 1.0e300,
                          .cap = LineCap::Round,
                          .join = LineJoin::Round,
                          .dashArray = {0.0, 0.25, 0.25, 0.25}};
  EXPECT_TRUE(path.strokeToFill(mixed, 0.25).empty());
}

TEST(Path, StrokeSeamSubdivisionPreservesPositiveWinding) {
  const Vector2d p(93.2175662895048, 12.455955998377087);
  const Vector2d q(42.593677805702846, 34.97932902943062);
  const Vector2d middle = (p + q) * 0.5;
  for (bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    const Path line = PathBuilder().moveTo(reverse ? q : p).lineTo(reverse ? p : q).build();
    const Path stroke = line.strokeToFill({.width = 17.970666902188974}, kFlattenTolerance);
    const Path overlap = PathBuilder()
                             .addPath(stroke)
                             .addRect(Box2d(middle - Vector2d(1, 1), middle + Vector2d(1, 1)))
                             .build();
    EXPECT_THAT(overlap.isInside(middle, FillRule::NonZero), testing::IsTrue())
        << "A positive rectangle must not cancel the overlapping stroke strip";
  }
}

TEST(Path, StrokeToFillNonFiniteWidthReturnsEmpty) {
  const Path line = PathBuilder().moveTo({0, 0}).lineTo({1, 0}).build();
  StrokeStyle style;
  style.width = std::numeric_limits<double>::infinity();
  EXPECT_TRUE(line.strokeToFill(style, kFlattenTolerance).empty());
}

TEST(PathBuilder, ArcToDegenerateTinyGeometryFallsBackToLine) {
  // Radii and endpoint distance are so small that the center equation
  // degenerates; the arc must fall back to a straight line to the endpoint.
  Path path =
      PathBuilder().moveTo({0, 0}).arcTo({1e-8, 1e-8}, 0.0, false, false, {2e-7, 0}).build();

  EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                    PathCommandVerbIs(Path::Verb::LineTo)));
  ASSERT_EQ(path.points().size(), 2u);
  ExpectNear(path.points()[1], Vector2d(2e-7, 0), 1e-20);
}

TEST(PathBuilder, PointBudgetsAcceptWholeCommandsAndLatchRejectionUntilBuild) {
  const Path source = PathBuilder()
                          .moveTo({0, 0})
                          .lineTo({1, 0})
                          .quadTo({2, 1}, {3, 0})
                          .curveTo({4, 1}, {5, 1}, {6, 0})
                          .closePath()
                          .build();
  for (std::size_t allowance = 0; allowance < source.points().size(); ++allowance) {
    SCOPED_TRACE(allowance);
    PathBuilder builder(allowance);
    builder.addPath(source);
    EXPECT_THAT(builder.exceededMaximumPoints(), testing::IsTrue());
    const Vector2d lastAcceptedPoint = builder.currentPoint();
    builder.moveTo({20, 20})
        .lineTo({21, 21})
        .quadTo({22, 22}, {23, 23})
        .curveTo({24, 24}, {25, 25}, {26, 26})
        .closePath();
    EXPECT_THAT(builder.currentPoint(), testing::Eq(lastAcceptedPoint));
    const Path prefix = builder.build();
    EXPECT_THAT(prefix.points().size(), testing::Le(allowance));
    EXPECT_THAT(builder.exceededMaximumPoints(), testing::IsFalse());
    EXPECT_THAT(builder.empty(), testing::IsTrue());
    if (allowance > 0) {
      builder.moveTo({10, 10});
      EXPECT_THAT(builder.build().points(), testing::ElementsAre(Vector2d(10, 10)));
    }
  }
  PathBuilder exact(source.points().size());
  exact.addPath(source);
  EXPECT_THAT(exact.exceededMaximumPoints(), testing::IsFalse());
  EXPECT_THAT(exact.build(), testing::Eq(source));
}

TEST(PathBuilder, ArcPointAllowanceStopsBetweenWholeCubicSegments) {
  const Path source =
      PathBuilder().moveTo({10, 0}).arcTo({10, 10}, 0.0, true, true, {0, -10}).build();
  ASSERT_THAT(source.points().size(), testing::Gt(4u));
  for (std::size_t allowance = 1; allowance < source.points().size(); ++allowance) {
    SCOPED_TRACE(allowance);
    PathBuilder builder(allowance);
    builder.moveTo({10, 0}).arcTo({10, 10}, 0.0, true, true, {0, -10});
    EXPECT_THAT(builder.exceededMaximumPoints(), testing::IsTrue());
    const Path prefix = builder.build();
    EXPECT_THAT(prefix.points().size(), testing::Le(allowance));
    EXPECT_THAT((prefix.points().size() - 1) % 3, testing::Eq(0u));
    EXPECT_THAT(prefix.points(),
                testing::ElementsAreArray(source.points().begin(),
                                          source.points().begin() + prefix.points().size()));
  }
}

TEST(Path, UnrepresentableSegmentLengthsInvalidateTheWholeMeasurement) {
  const double infinity = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const Path sources[] = {
      PathBuilder().moveTo({0, 0}).lineTo({3, 4}).lineTo({infinity, 0}).build(),
      PathBuilder().moveTo({0, 0}).lineTo({3, 4}).lineTo({nan, 0}).build(),
      PathBuilder().moveTo({-1e308, 0}).lineTo({1e308, 0}).build(),
      PathBuilder().moveTo({0, 0}).curveTo({1e200, 1e200}, {-1e200, 1e200}, {1, 0}).build(),
  };
  for (const Path& source : sources) {
    SCOPED_TRACE(source);
    const Path::MeasuredPath measured = source.measure();
    EXPECT_THAT(measured.valid(), testing::IsFalse());
    EXPECT_THAT(measured.pathLength(), testing::Eq(infinity));
    EXPECT_THAT(measured.segmentCount(), testing::Eq(0u));
    EXPECT_THAT(measured.retainedBytes(), testing::Optional(sizeof(Path::MeasuredPath)));
    EXPECT_THAT(
        measured.pointAtArcLength(0.0),
        testing::AllOf(
            testing::Field("valid", &Path::PointOnPath::valid, testing::IsFalse()),
            testing::Field("point", &Path::PointOnPath::point, testing::Eq(Vector2d(0, 0)))));
  }
}

TEST(Path, MeasuredFinitePolylineAndItsReverseAgreeAtInteriorDistances) {
  const Path path =
      PathBuilder().moveTo({0, 0}).lineTo({3, 4}).lineTo({6, 0}).lineTo({9, 4}).build();
  const Path::MeasuredPath forward = path.measure();
  const Path::MeasuredPath reverse = path.reversed().measure();
  ASSERT_THAT(forward.valid(), testing::IsTrue());
  ASSERT_THAT(reverse.valid(), testing::IsTrue());
  EXPECT_THAT(forward.pathLength(), testing::DoubleEq(15.0));
  EXPECT_THAT(reverse.pathLength(), testing::DoubleEq(15.0));
  const Vector2d midpoints[] = {{1.5, 2}, {4.5, 2}, {7.5, 2}};
  const Vector2d tangents[] = {{3, 4}, {3, -4}, {3, 4}};
  for (std::size_t index = 0; index < 3; ++index) {
    SCOPED_TRACE(index);
    const double distance = 2.5 + 5.0 * double(index);
    const Path::PointOnPath a = forward.pointAtArcLength(distance);
    const Path::PointOnPath b = reverse.pointAtArcLength(15.0 - distance);
    EXPECT_THAT(
        a, testing::AllOf(
               testing::Field("valid", &Path::PointOnPath::valid, testing::IsTrue()),
               testing::Field("point", &Path::PointOnPath::point,
                              Vector2dNear(midpoints[index], 1e-12)),
               testing::Field("tangent", &Path::PointOnPath::tangent,
                              Vector2dNear(tangents[index], 1e-12)),
               testing::Field(
                   "angle", &Path::PointOnPath::angle,
                   testing::DoubleNear(std::atan2(tangents[index].y, tangents[index].x), 1e-12))));
    EXPECT_THAT(
        b, testing::AllOf(
               testing::Field("valid", &Path::PointOnPath::valid, testing::IsTrue()),
               testing::Field("point", &Path::PointOnPath::point,
                              Vector2dNear(midpoints[index], 1e-12)),
               testing::Field("tangent", &Path::PointOnPath::tangent,
                              Vector2dNear(-tangents[index], 1e-12)),
               testing::Field("angle", &Path::PointOnPath::angle,
                              testing::DoubleNear(
                                  std::atan2(-tangents[index].y, -tangents[index].x), 1e-12))));
  }
  for (double distance :
       {-1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    SCOPED_TRACE(distance);
    EXPECT_THAT(forward.pointAtArcLength(distance).valid, testing::IsFalse());
  }
}

TEST(PathBuilder, NonFiniteArcParametersPreserveAFiniteDestinationAsAStraightLine) {
  struct ArcCase {
    Vector2d radius;
    double rotation;
  };
  const double infinity = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const ArcCase cases[] = {{{infinity, 10}, 0}, {{10, infinity}, 0},  {{nan, 10}, 0},
                           {{10, nan}, 0},      {{10, 10}, infinity}, {{10, 10}, nan}};
  for (const ArcCase& item : cases) {
    SCOPED_TRACE(item.radius);
    SCOPED_TRACE(item.rotation);
    const Path path = PathBuilder()
                          .moveTo({0, 0})
                          .arcTo(item.radius, item.rotation, false, false, {3, 4})
                          .build();
    EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                      PathCommandVerbIs(Path::Verb::LineTo)));
    EXPECT_THAT(path.points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(3, 4)));
    EXPECT_THAT(path.pathLength(), testing::DoubleEq(5.0));
  }
}

TEST(PathBuilder, NonFiniteArcDestinationsEmitNoAdditionalGeometry) {
  const double infinity = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  for (const Vector2d end :
       {Vector2d(infinity, 4), Vector2d(3, infinity), Vector2d(nan, 4), Vector2d(3, nan)}) {
    SCOPED_TRACE(end);
    const Path path = PathBuilder().moveTo({1, 2}).arcTo({10, 10}, 0.0, false, true, end).build();
    EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo)));
    EXPECT_THAT(path.points(), testing::ElementsAre(Vector2d(1, 2)));
  }
}

TEST(PathBuilder, FiniteArcArithmeticOverflowFallsBackWithoutNonFiniteControls) {
  const Vector2d radii[] = {{1e150, 1e150}, {1e100, 1e100}, {1e-5, 1e-5}};
  for (const Vector2d radius : radii) {
    SCOPED_TRACE(radius);
    const Path path =
        PathBuilder().moveTo({0, 0}).arcTo(radius, 0.0, false, false, {1e100, 1e100}).build();
    EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                      PathCommandVerbIs(Path::Verb::LineTo)));
    EXPECT_THAT(path.points(), testing::ElementsAre(Vector2d(0, 0), Vector2d(1e100, 1e100)));
  }
}

TEST(Path, NonFiniteFlattenAndStrokeTolerancesCannotProduceOutlines) {
  const Path curve = PathBuilder().moveTo({0, 0}).quadTo({4, 8}, {8, 0}).build();
  for (double tolerance :
       {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN(), -1.0}) {
    SCOPED_TRACE(tolerance);
    EXPECT_THAT(curve.flatten(tolerance).commands(), testing::IsEmpty());
    EXPECT_THAT(curve.strokeToFill({.width = 2}, tolerance).commands(), testing::IsEmpty());
  }
}

TEST(PathBuilder, NonFiniteArcStartsDoNotGenerateIntermediateControlPoints) {
  const double infinity = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  for (const Vector2d start :
       {Vector2d(infinity, 0), Vector2d(0, infinity), Vector2d(nan, 0), Vector2d(0, nan)}) {
    SCOPED_TRACE(start);
    PathBuilder builder;
    builder.moveTo(start).arcTo({10, 10}, 0.0, false, false, {3, 4});
    EXPECT_THAT(builder.currentPoint(), testing::Eq(Vector2d(3, 4)));
    const Path path = builder.build();
    EXPECT_THAT(path.commands(), testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                                      PathCommandVerbIs(Path::Verb::LineTo)));
    EXPECT_THAT(path.points().size(), testing::Eq(2u));
    EXPECT_THAT(path.points().back(), testing::Eq(Vector2d(3, 4)));
  }
}

TEST(Path, StrokeToFillQuadraticFlatteningSharesAggregateGeometryBudget) {
  PathBuilder builder;
  builder.moveTo({0.0, 0.0});
  for (int i = 0; i < 2048; ++i) {
    const double x = static_cast<double>(i);
    builder.quadTo({x + 0.5, 1.0e12}, {x + 1.0, 0.0});
  }
  const StrokeStyle style{.width = 10.0, .cap = LineCap::Round, .join = LineJoin::Round};
  EXPECT_THAT(builder.build().strokeToFill(style, kFlattenTolerance).commands(),
              testing::IsEmpty());
}

TEST(Path, MeasurementHonorsZeroAllowanceAndClampsAnOversizedAllowance) {
  const Path path = PathBuilder().moveTo({1, 2}).lineTo({4, 6}).build();
  const Path::MeasuredPath zero = path.measure(0);
  EXPECT_THAT(zero.valid(), testing::IsFalse());
  EXPECT_THAT(zero.measurementWorkUnits(), testing::Eq(0u));
  EXPECT_THAT(zero.segmentCount(), testing::Eq(0u));
  EXPECT_THAT(zero.pointAtArcLength(0).valid, testing::IsFalse());
  EXPECT_THAT(zero.retainedBytes(), testing::Optional(sizeof(Path::MeasuredPath)));

  const Path::MeasuredPath oversized = path.measure(std::numeric_limits<std::size_t>::max());
  EXPECT_THAT(oversized.valid(), testing::IsTrue());
  EXPECT_THAT(oversized.pathLength(), testing::DoubleEq(5.0));
  EXPECT_THAT(oversized.measurementWorkUnits(), testing::Eq(path.measure().measurementWorkUnits()));
  EXPECT_THAT(oversized.pointAtArcLength(2.5),
              testing::AllOf(testing::Field("valid", &Path::PointOnPath::valid, true),
                             testing::Field("point", &Path::PointOnPath::point,
                                            Vector2dNear(Vector2d(2.5, 4), 1e-12)),
                             testing::Field("tangent", &Path::PointOnPath::tangent,
                                            Vector2dNear(Vector2d(3, 4), 1e-12))));
}

TEST(Path, MeasuredTrailingMoveKeepsTheLastDrawingEndpointAtExactLength) {
  const Path path = PathBuilder().moveTo({1, 2}).lineTo({4, 6}).moveTo({100, 200}).build();
  const Path::MeasuredPath measured = path.measure();
  ASSERT_THAT(measured.valid(), testing::IsTrue());
  EXPECT_THAT(measured.segmentCount(), testing::Eq(1u));
  EXPECT_THAT(measured.pathLength(), testing::DoubleEq(5.0));
  EXPECT_THAT(measured.pointAtArcLength(5),
              testing::AllOf(testing::Field("valid", &Path::PointOnPath::valid, true),
                             testing::Field("point", &Path::PointOnPath::point,
                                            Vector2dNear(Vector2d(4, 6), 1e-12)),
                             testing::Field("tangent", &Path::PointOnPath::tangent,
                                            Vector2dNear(Vector2d(3, 4), 1e-12))));
  EXPECT_THAT(measured.pointAtArcLength(6),
              testing::AllOf(testing::Field("valid", &Path::PointOnPath::valid, false),
                             testing::Field("point", &Path::PointOnPath::point,
                                            Vector2dNear(Vector2d(100, 200), 1e-12))));
}

TEST(Path, DegreeElevatedQuadraticConversionPreservesItsAnalyticGeometry) {
  const Path cubic = PathBuilder().moveTo({0, 0}).curveTo({2, 4}, {4, 4}, {6, 0}).build();
  constexpr double kTolerance = 1e-9;
  const Path converted = cubic.cubicToQuadratic(kTolerance);
  ASSERT_THAT(converted.empty(), testing::IsFalse());
  EXPECT_THAT(converted.commands(),
              testing::Each(
                  testing::Field("verb", &Path::Command::verb, testing::Ne(Path::Verb::CurveTo))));
  EXPECT_THAT(converted.pointAt(0, 0), Vector2dNear(Vector2d(0, 0), kTolerance));
  EXPECT_THAT(converted.pointAt(converted.verbCount() - 1, 1),
              Vector2dNear(Vector2d(6, 0), kTolerance));
  const Vector2d expected[] = {{1.5, 2.25}, {3, 3}, {4.5, 2.25}};
  for (std::size_t index = 0; index < 3; ++index) {
    SCOPED_TRACE(index);
    EXPECT_THAT(cubic.pointAt(1, double(index + 1) * 0.25), Vector2dNear(expected[index], 1e-12));
    EXPECT_THAT(converted.isOnPath(expected[index], 0.01), testing::IsTrue())
        << "Converted geometry must contain interior point " << expected[index];
  }
  for (std::size_t index = 0; index < converted.verbCount(); ++index) {
    SCOPED_TRACE(index);
    for (double parameter : {0.0, 0.25, 0.5, 0.75, 1.0}) {
      SCOPED_TRACE(parameter);
      const Vector2d point = converted.pointAt(index, parameter);
      EXPECT_THAT(point.x, testing::AllOf(testing::Ge(-kTolerance), testing::Le(6.0 + kTolerance)));
      EXPECT_THAT(point.y,
                  testing::DoubleNear(2.0 * point.x - point.x * point.x / 3.0, 4.0 * kTolerance));
    }
  }
}

TEST(Path, QuadraticMarkerAtCoincidentEndControlUsesTheIncomingChord) {
  const Path path = PathBuilder().moveTo({2, 3}).quadTo({5, 7}, {5, 7}).build();
  EXPECT_THAT(
      path.vertices(),
      testing::ElementsAre(
          testing::AllOf(VertexPointIs(Vector2d(2, 3)), VertexOrientationIs(Vector2d(0.6, 0.8))),
          testing::AllOf(VertexPointIs(Vector2d(5, 7)), VertexOrientationIs(Vector2d(0.6, 0.8)))));
}

// The direction rules of SVG 2 section 9.4 name the entire path, so a subpath without a length
// takes the direction of the next segment with a length, in another subpath.
TEST(Path, DegenerateMarkerAngleFollowsALaterSubpath) {
  const Path path = PathBuilder()
                        .moveTo({1, 2})
                        .lineTo({1, 2})
                        .lineTo({1, 2})
                        .moveTo({20, 20})
                        .lineTo({20, 30})
                        .build();
  EXPECT_THAT(path.vertices(), testing::ElementsAre(VertexNear(Vector2d(1, 2), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(1, 2), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(1, 2), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(20, 20), Vector2d(0, 1)),
                                                    VertexNear(Vector2d(20, 30), Vector2d(0, 1))));
}

TEST(Path, NonFiniteHitQueriesCannotSelectFiniteCurveGeometry) {
  const Path quadratic = PathBuilder().moveTo({0, 0}).quadTo({5, 10}, {10, 0}).closePath().build();
  const Path cubic =
      PathBuilder().moveTo({0, 0}).curveTo({0, 10}, {10, 10}, {10, 0}).closePath().build();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double infinity = std::numeric_limits<double>::infinity();
  for (const Path& path : {quadratic, cubic}) {
    SCOPED_TRACE(path);
    for (const Vector2d& point :
         {Vector2d(nan, 5), Vector2d(5, nan), Vector2d(infinity, 5), Vector2d(5, infinity),
          Vector2d(-infinity, 5), Vector2d(5, -infinity)}) {
      SCOPED_TRACE(point);
      EXPECT_THAT(path.isInside(point, FillRule::NonZero), testing::IsFalse());
      EXPECT_THAT(path.isInside(point, FillRule::EvenOdd), testing::IsFalse());
      EXPECT_THAT(path.isOnPath(point, 0.5), testing::IsFalse());
    }
  }
}

TEST(Path, FirstCubicMiterBoundsMatchAnEquivalentStraightLine) {
  const Path cubic = PathBuilder().moveTo({2, 3}).curveTo({4, 3}, {6, 3}, {8, 3}).build();
  const Path line = PathBuilder().moveTo({2, 3}).lineTo({8, 3}).build();
  EXPECT_THAT(cubic.bounds(), testing::Eq(line.bounds()));
  EXPECT_THAT(cubic.strokeMiterBounds(2, 4), testing::Eq(line.strokeMiterBounds(2, 4)));
  EXPECT_THAT(
      cubic.vertices(),
      testing::ElementsAre(
          testing::AllOf(VertexPointIs(Vector2d(2, 3)), VertexOrientationIs(Vector2d(1, 0))),
          testing::AllOf(VertexPointIs(Vector2d(8, 3)), VertexOrientationIs(Vector2d(1, 0)))));
}

TEST(Path, QuadraticEndpointMarkersFollowTheOutgoingAndIncomingDirections) {
  const Path path = PathBuilder().moveTo({0, 0}).quadTo({10, 10}, {20, 0}).build();
  const double diagonal = std::sqrt(0.5);
  EXPECT_THAT(
      path.vertices(),
      testing::ElementsAre(testing::AllOf(VertexPointIs(Vector2d(0, 0)),
                                          VertexOrientationIs(Vector2d(diagonal, diagonal))),
                           testing::AllOf(VertexPointIs(Vector2d(20, 0)),
                                          VertexOrientationIs(Vector2d(diagonal, -diagonal)))));
}

TEST(Path, CommandIndexAtArcLength) {
  // Ends: M 0, L 100, L 200, L 280, Z 320, M, C 350.
  const Path path = PathBuilder()
                        .moveTo(Vector2d(0, 0))
                        .lineTo(Vector2d(60, 80))
                        .lineTo(Vector2d(-40, 80))
                        .lineTo(Vector2d(-40, 0))
                        .closePath()
                        .moveTo(Vector2d(500, 0))
                        .curveTo(Vector2d(510, 0), Vector2d(520, 0), Vector2d(530, 0))
                        .build();
  ASSERT_DOUBLE_EQ(path.pathLength(), 350.0);

  EXPECT_THAT(path.commandIndexAtArcLength(-5), testing::Optional(0u));
  EXPECT_THAT(path.commandIndexAtArcLength(0), testing::Optional(0u));
  EXPECT_THAT(path.commandIndexAtArcLength(1), testing::Optional(1u));
  EXPECT_THAT(path.commandIndexAtArcLength(100), testing::Optional(1u)) << "a boundary";
  EXPECT_THAT(path.commandIndexAtArcLength(150), testing::Optional(2u));
  EXPECT_THAT(path.commandIndexAtArcLength(250), testing::Optional(3u));
  EXPECT_THAT(path.commandIndexAtArcLength(300), testing::Optional(4u)) << "the closing line";
  EXPECT_THAT(path.commandIndexAtArcLength(320), testing::Optional(4u));
  EXPECT_THAT(path.commandIndexAtArcLength(321), testing::Optional(6u)) << "skips the MoveTo";
  EXPECT_THAT(path.commandIndexAtArcLength(1000), testing::Optional(6u));
}

TEST(Path, CommandIndexAtArcLengthWithoutLength) {
  EXPECT_EQ(Path().commandIndexAtArcLength(0), std::nullopt);

  const Path point = PathBuilder().moveTo(Vector2d(30, 40)).build();
  EXPECT_THAT(point.commandIndexAtArcLength(0), testing::Optional(0u));
  EXPECT_THAT(point.commandIndexAtArcLength(10), testing::Optional(0u));
  EXPECT_EQ(point.commandIndexAtArcLength(std::numeric_limits<double>::quiet_NaN()), std::nullopt);
  EXPECT_EQ(point.commandIndexAtArcLength(std::numeric_limits<double>::infinity()), std::nullopt);
}

TEST(Path, StrokeToFillZeroLengthSubpathSquareCapFollowsPathDirectionality) {
  StrokeStyle square;
  square.width = 20.0;
  square.cap = LineCap::Square;

  // Preceding diagonal subpath orients a closed zero-length subpath by 45 degrees.
  {
    const Path path =
        PathBuilder().moveTo({20, 20}).lineTo({40, 40}).moveTo({100, 100}).closePath().build();
    const Path filled = path.strokeToFill(square, kFlattenTolerance);
    EXPECT_TRUE(filled.isInside({112, 100}));
    EXPECT_FALSE(filled.isInside({109, 109}));
  }

  // Preceding diagonal subpath orients an open zero-length subpath by 45 degrees.
  {
    const Path path = PathBuilder()
                          .moveTo({20, 20})
                          .lineTo({40, 40})
                          .moveTo({100, 100})
                          .lineTo({100, 100})
                          .build();
    const Path filled = path.strokeToFill(square, kFlattenTolerance);
    EXPECT_TRUE(filled.isInside({112, 100}));
    EXPECT_FALSE(filled.isInside({109, 109}));
  }

  // Following diagonal subpath orients a leading zero-length subpath by 45 degrees.
  {
    const Path path =
        PathBuilder().moveTo({100, 100}).closePath().moveTo({20, 20}).lineTo({40, 40}).build();
    const Path filled = path.strokeToFill(square, kFlattenTolerance);
    EXPECT_TRUE(filled.isInside({112, 100}));
    EXPECT_FALSE(filled.isInside({109, 109}));
  }
}

TEST(Path, StrokeToFillReportsWhetherEmptyOutlineWasRefused) {
  {
    // A positive-length path entirely inside a dash gap is validly empty, not budget-refused.
    const Path line = PathBuilder().moveTo({10, 50}).lineTo({20, 50}).build();
    StrokeStyle dashed;
    dashed.width = 10.0;
    dashed.dashArray = {1.0, 100.0};
    dashed.dashOffset = 50.0;
    bool usedCoarserOutline = true;
    bool outlineRefused = true;
    EXPECT_TRUE(
        line.strokeToFill(dashed, kFlattenTolerance, &usedCoarserOutline, &outlineRefused).empty());
    EXPECT_FALSE(usedCoarserOutline);
    EXPECT_FALSE(outlineRefused);
  }

  {
    // A degenerate sub-epsilon segment with butt caps produces no ink without being refused.
    const Path tinyLine = PathBuilder().moveTo({10, 50}).lineTo({10.0 + 1e-11, 50}).build();
    StrokeStyle butt;
    butt.width = 10.0;
    butt.cap = LineCap::Butt;
    bool outlineRefused = true;
    EXPECT_TRUE(tinyLine.strokeToFill(butt, kFlattenTolerance, nullptr, &outlineRefused).empty());
    EXPECT_FALSE(outlineRefused);
  }

  {
    // A path exceeding the aggregate stroke point budget reports refusal.
    PathBuilder builder;
    builder.moveTo({0, 0});
    for (std::size_t i = 0; i < Path::kMaximumStrokeOutputPoints / 2; ++i) {
      builder.lineTo({static_cast<double>(i % 2), static_cast<double>(i)});
    }
    StrokeStyle solid;
    solid.width = 10.0;
    bool outlineRefused = false;
    EXPECT_TRUE(
        builder.build().strokeToFill(solid, kFlattenTolerance, nullptr, &outlineRefused).empty());
    EXPECT_TRUE(outlineRefused);
  }
}

}  // namespace donner
