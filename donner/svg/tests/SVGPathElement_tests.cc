#include "donner/svg/SVGPathElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <string_view>

#include "donner/base/Path.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/core/tests/PathTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::ElementsAre;
using testing::Eq;
using testing::Optional;

namespace donner::svg {

using Command = Path::Command;
using CommandType = Path::Verb;

namespace {

MATCHER(ComputedSplineIsEmpty, "") {
  return !arg.element.computedSpline().has_value();
}

MATCHER_P(ComputedSplineIs, matchers, "") {
  const auto maybeSpline = arg.element.computedSpline();
  if (maybeSpline) {
    return testing::ExplainMatchResult(matchers, maybeSpline.value(), result_listener);
  } else {
    *result_listener << "spline is empty";
    return false;
  }
}

}  // namespace

TEST(SVGPathElementTests, Defaults) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(  //
                  "<path />"),
              ComputedSplineIsEmpty());
  EXPECT_EQ(instantiateSubtreeElementAs<SVGPathElement>("<path />")->d(), "");
  EXPECT_DOUBLE_EQ(instantiateSubtreeElementAs<SVGPathElement>("<path />")->computedPathLength(),
                   0.0);
}

TEST(SVGPathElementTests, Simple) {
  EXPECT_THAT(
      instantiateSubtreeElementAs<SVGPathElement>(  //
          R"(<path d="M 0 0 z" />)"),
      ComputedSplineIs(PointsAndCommandsAre(
          ElementsAre(Vector2d::Zero()),  //
          ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::ClosePath, 0}))));
}

TEST(SVGPathElementTests, PresentationAttributes) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path />
      <style>
        path {
          d: none;
        }
      </style>
    )"),
              ComputedSplineIsEmpty());

  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path />
      <style d="M 0 0 z">
        path {
          d: none;
        }
      </style>
    )"),
              ComputedSplineIsEmpty())
      << "CSS should override presentation attributes.";

  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path />
      <style>
        path {
          d: "M 1 1 L 2 3";
        }
      </style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 1), Vector2d(2, 3)),  //
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));
}

TEST(SVGPathElementTests, DAttributeAndSetters) {
  auto fragment = instantiateSubtreeElementAs<SVGPathElement>(R"(<path d="M 0 0 L 3 4" />)");

  EXPECT_EQ(fragment->d(), "M 0 0 L 3 4");
  EXPECT_DOUBLE_EQ(fragment->computedPathLength(), 5.0);
  EXPECT_EQ(fragment->pathLength(), std::nullopt);

  fragment->setPathLength(42.0);
  EXPECT_THAT(fragment->pathLength(), Optional(42.0));
  fragment->setPathLength(std::nullopt);
  EXPECT_EQ(fragment->pathLength(), std::nullopt);

  fragment->setD("M 1 1 L 2 2");
  EXPECT_EQ(fragment->d(), "M 1 1 L 2 2");
  ASSERT_TRUE(fragment->computedSpline().has_value());

  const Path spline = PathBuilder().moveTo(Vector2d(10, 20)).lineTo(Vector2d(30, 40)).build();
  fragment->setSpline(spline);
  EXPECT_EQ(fragment->d(), spline.toSVGPathData());
  ASSERT_TRUE(fragment->computedSpline().has_value());
  EXPECT_THAT(fragment->computedSpline().value(),
              PointsAndCommandsAre(
                  ElementsAre(Vector2d(10, 20), Vector2d(30, 40)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1})));
}

TEST(SVGPathElementTests, SetAttributeDInvalidatesComputedSpline) {
  auto fragment = instantiateSubtreeElementAs<SVGPathElement>(R"(<path d="M 0 0 L 3 4" />)");

  // Instantiate the computed spline from the original path data.
  ASSERT_TRUE(fragment->computedSpline().has_value());
  EXPECT_THAT(fragment->computedSpline().value(),
              PointsAndCommandsAre(
                  ElementsAre(Vector2d(0, 0), Vector2d(3, 4)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1})));

  // Setting "d" through the generic attribute path - the same route the editor's
  // structured-editing commands use - must invalidate the cached computed spline,
  // matching setD(). A stale spline here is what made editor overlay chrome lag one
  // gesture behind the live path.
  fragment->setAttribute("d", "M 1 1 L 2 2");
  ASSERT_TRUE(fragment->computedSpline().has_value());
  EXPECT_THAT(fragment->computedSpline().value(),
              PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 1), Vector2d(2, 2)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1})));

  ASSERT_TRUE(fragment->worldBounds().has_value());
  EXPECT_EQ(fragment->worldBounds()->topLeft, Vector2d(1, 1));
  EXPECT_EQ(fragment->worldBounds()->bottomRight, Vector2d(2, 2));
}

TEST(SVGPathElementTests, DReturnsEmptyWhenPathComponentRemoved) {
  SVGDocument document;
  SVGPathElement path = SVGPathElement::Create(document);
  path.entityHandle().remove<components::PathComponent>();
  EXPECT_EQ(path.d(), "");
}

TEST(SVGPathElementTests, WorldBounds) {
  auto fragment = instantiateSubtreeElementAs<SVGPathElement>(R"(<path d="M 1 2 L 5 8" />)");

  ASSERT_TRUE(fragment->worldBounds().has_value());
  const Box2d bounds = fragment->worldBounds().value();
  EXPECT_EQ(bounds.topLeft, Vector2d(1, 2));
  EXPECT_EQ(bounds.bottomRight, Vector2d(5, 8));
}

TEST(SVGPathElementTests, CssPathDataCascadeOrderAndInvalidFallback) {
  // Invalid CSS `d` falls back to the presentation attribute.
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" />
      <style>
        path { d: invalid; }
      </style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(0, 0), Vector2d(5, 5)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  // Valid then invalid CSS `d`: invalid declaration is discarded so earlier valid CSS `d` wins.
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" />
      <style>
        path { d: "M 1 1 L 2 3"; }
        path { d: invalid; }
      </style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 1), Vector2d(2, 3)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  // Invalid then valid CSS `d`: valid declaration wins.
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" />
      <style>
        path { d: invalid; }
        path { d: "M 1 1 L 2 3"; }
      </style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 1), Vector2d(2, 3)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  // Later valid CSS `d` across two <style> elements overrides earlier valid CSS `d`.
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" />
      <style>path { d: "M 1 1 L 2 3"; }</style>
      <style>path { d: "M 4 4 L 8 8"; }</style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(4, 4), Vector2d(8, 8)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  // Invalid CSS `d` in a later <style> element falls back to a valid CSS `d` in an earlier sheet.
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" />
      <style>path { d: "M 1 1 L 2 3"; }</style>
      <style>path { d: invalid; }</style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 1), Vector2d(2, 3)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  // Inline `style` beats a normal stylesheet rule, while an invalid inline `style` falls back to
  // the stylesheet rule, and an `!important` stylesheet rule beats normal inline `style`.
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" style="d: 'M 7 7 L 9 9'" />
      <style>path { d: "M 1 1 L 2 3"; }</style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(7, 7), Vector2d(9, 9)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" style="d: invalid" />
      <style>path { d: "M 1 1 L 2 3"; }</style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 1), Vector2d(2, 3)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" style="d: 'M 7 7 L 9 9'" />
      <style>path { d: "M 1 1 L 2 3" !important; }</style>
    )"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 1), Vector2d(2, 3)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  // A var() substitution that fails at computed-value time (IACVT) must NOT fall back to an
  // earlier stylesheet rule or presentation attribute.
  EXPECT_THAT(instantiateSubtreeElementAs<SVGPathElement>(R"(
      <path d="M 0 0 L 5 5" />
      <style>
        path { --bad: invalid; d: "M 1 1 L 2 3"; }
        path { d: var(--bad); }
      </style>
    )"),
              ComputedSplineIsEmpty());
}

TEST(SVGPathElementTests, PathSegmentAtLength) {
  auto path = instantiateSubtreeElementAs<SVGPathElement>(
      R"(<path d="M 0 0 h 100 v 100 Q 50 50 0 100" pathLength="1"/>)");

  EXPECT_THAT(path->getPathSegmentAtLength(-10), HoldsValue(Optional(0u)));
  EXPECT_THAT(path->getPathSegmentAtLength(0), HoldsValue(Optional(0u)));
  EXPECT_THAT(path->getPathSegmentAtLength(50), HoldsValue(Optional(1u)));
  EXPECT_THAT(path->getPathSegmentAtLength(100), HoldsValue(Optional(1u)));
  EXPECT_THAT(path->getPathSegmentAtLength(150), HoldsValue(Optional(2u)));
  EXPECT_THAT(path->getPathSegmentAtLength(1000), HoldsValue(Optional(3u)));

  path->setD("M 0 0 L 10 0");
  EXPECT_THAT(path->getPathSegmentAtLength(150), HoldsValue(Optional(1u)));

  path->setD("M 3 4");
  EXPECT_THAT(path->getPathSegmentAtLength(10), HoldsValue(Optional(0u)));
}

TEST(SVGPathElementTests, PathSegmentAtLengthWithoutGeometryIsNotAnError) {
  for (const std::string_view source : {"<path/>", "<path d=\"none\"/>", "<path d=\"L 1 1\"/>"}) {
    SCOPED_TRACE(source);
    auto path = instantiateSubtreeElementAs<SVGPathElement>(source);
    EXPECT_THAT(path->getPathSegmentAtLength(0), HoldsValue(Eq(std::nullopt)));
  }
}

TEST(SVGPathElementTests, PathSegmentAtLengthErrors) {
  // The arguments are checked first, so the geometry makes no difference.
  for (const std::string_view source : {"<path/>", "<path d=\"M 0 0 L 10 0\"/>"}) {
    SCOPED_TRACE(source);
    auto path = instantiateSubtreeElementAs<SVGPathElement>(source);
    for (const double distance :
         {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
          -std::numeric_limits<double>::infinity()}) {
      SCOPED_TRACE(distance);
      EXPECT_THAT(path->getPathSegmentAtLength(distance), IsDomError(DomErrorType::TypeError));
    }
  }

  // The length of this line is larger than the largest double.
  auto tooLong = instantiateSubtreeElementAs<SVGPathElement>("<path/>");
  tooLong->setSpline(PathBuilder().moveTo({-1e308, 0}).lineTo({1e308, 0}).build());
  EXPECT_THAT(tooLong->getPathSegmentAtLength(0), IsDomError(DomErrorType::InvalidStateError));
}

}  // namespace donner::svg
