#include "donner/svg/SVGGeometryElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <numbers>
#include <ostream>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::Not;
using testing::Optional;

namespace donner::svg {

/// Names the element in matcher failures instead of dumping its bytes.
void PrintTo(const SVGGeometryElement& element, std::ostream* os) {
  *os << "<" << element.tagName() << " id=\"" << element.id() << "\">";
}

namespace {

MATCHER_P(InFill, point, "") {
  return arg.isPointInFill(point);
}

MATCHER_P(InStroke, point, "") {
  return arg.isPointInStroke(point);
}

/// Parses \p svg as the children of a root `<svg>` and returns the geometry element with id `g`.
struct GeometryFixture {
  SVGDocument document;
  SVGGeometryElement element;
};

GeometryFixture ParseGeometry(std::string_view svg) {
  SVGDocument document = instantiateSubtree(svg);
  std::optional<SVGElement> element = document.querySelector("#g");
  UTILS_RELEASE_ASSERT_MSG(element.has_value(), "fixture has no element with id g");
  return GeometryFixture{std::move(document), element->cast<SVGGeometryElement>()};
}

/// Parses \p svg as a whole document drawn on a \p width by \p height canvas and returns the
/// geometry element with id `g`.
GeometryFixture ParseDocumentGeometry(std::string_view svg, int width, int height) {
  ParseWarningSink warnings;
  auto maybeResult = parser::SVGParser::ParseSVG(svg, warnings);
  UTILS_RELEASE_ASSERT_MSG(!maybeResult.hasError(), "fixture does not parse");
  SVGDocument document = std::move(maybeResult).result();
  document.setCanvasSize(width, height);
  std::optional<SVGElement> element = document.querySelector("#g");
  UTILS_RELEASE_ASSERT_MSG(element.has_value(), "fixture has no element with id g");
  return GeometryFixture{std::move(document), element->cast<SVGGeometryElement>()};
}

/// The point at \p radius from (\p cx, \p cy) at 45 degrees, between the four points where a
/// circle's equivalent path joins its curves.
Vector2d DiagonalPoint(double cx, double cy, double radius) {
  const double offset = radius * std::numbers::sqrt2 / 2.0;
  return Vector2d(cx + offset, cy + offset);
}

}  // namespace

TEST(SVGGeometryElementTests, FillRect) {
  auto rect = ParseGeometry(R"(<rect id="g" x="10" y="20" width="30" height="40" />)");

  EXPECT_THAT(rect.element, InFill(Vector2d(25, 40)));
  EXPECT_THAT(rect.element, InFill(Vector2d(10, 40))) << "points on the outline are inside";
  EXPECT_THAT(rect.element, InFill(Vector2d(40, 60))) << "corner is on the outline";
  EXPECT_THAT(rect.element, Not(InFill(Vector2d(9.99, 40))));
  EXPECT_THAT(rect.element, Not(InFill(Vector2d(25, 60.01))));
}

TEST(SVGGeometryElementTests, FillIgnoresFillPaint) {
  auto rect = ParseGeometry(R"(<rect id="g" width="10" height="10" fill="none" stroke="none" />)");

  EXPECT_THAT(rect.element, InFill(Vector2d(5, 5)));
}

TEST(SVGGeometryElementTests, FillNonFiniteIsFalse) {
  auto rect = ParseGeometry(R"(<rect id="g" width="10" height="10" />)");
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  constexpr double kInfinity = std::numeric_limits<double>::infinity();

  EXPECT_THAT(rect.element, Not(InFill(Vector2d(kNaN, 5))));
  EXPECT_THAT(rect.element, Not(InFill(Vector2d(5, kInfinity))));
  EXPECT_THAT(rect.element, Not(InStroke(Vector2d(kNaN, 0))));
  EXPECT_THAT(rect.element, Not(InStroke(Vector2d(0, -kInfinity))));
}

TEST(SVGGeometryElementTests, FillCircleEdgeIsExact) {
  auto circle = ParseGeometry(R"(<circle id="g" cx="50" cy="50" r="40" />)");

  EXPECT_THAT(circle.element, InFill(DiagonalPoint(50, 50, 39.99)));
  EXPECT_THAT(circle.element, InFill(Vector2d(90, 50))) << "on the outline";
  EXPECT_THAT(circle.element, Not(InFill(DiagonalPoint(50, 50, 40.01))));
  EXPECT_THAT(circle.element, Not(InFill(Vector2d(90.01, 50))));
}

TEST(SVGGeometryElementTests, FillSmallUserUnitsIsExact) {
  // The answer must not depend on a tolerance in absolute user units.
  auto rect = ParseGeometry(R"(<rect id="g" x="0.1" y="0.1" width="0.1" height="0.1" />)");

  EXPECT_THAT(rect.element, InFill(Vector2d(0.15, 0.15)));
  EXPECT_THAT(rect.element, Not(InFill(Vector2d(0.15, 0.09))));
  EXPECT_THAT(rect.element, Not(InFill(Vector2d(0.05, 0.05))));
}

TEST(SVGGeometryElementTests, FillRuleWithHole) {
  // Two squares wound the same way: the inner one is a hole only under evenodd.
  constexpr std::string_view kSquares = "M 0 0 H 100 V 100 H 0 Z M 25 25 H 75 V 75 H 25 Z";
  auto nonzero = ParseGeometry(std::string(R"(<path id="g" fill-rule="nonzero" d=")") +
                               std::string(kSquares) + R"(" />)");
  auto evenodd = ParseGeometry(std::string(R"(<path id="g" fill-rule="evenodd" d=")") +
                               std::string(kSquares) + R"(" />)");

  EXPECT_THAT(nonzero.element, InFill(Vector2d(50, 50)));
  EXPECT_THAT(nonzero.element, InFill(Vector2d(10, 50)));
  EXPECT_THAT(evenodd.element, Not(InFill(Vector2d(50, 50))));
  EXPECT_THAT(evenodd.element, InFill(Vector2d(10, 50)));
  EXPECT_THAT(evenodd.element, InFill(Vector2d(25, 50))) << "the hole's outline is on the path";
}

TEST(SVGGeometryElementTests, FillRuleIsComputed) {
  auto inherited = ParseGeometry(R"(
    <g fill-rule="evenodd">
      <path id="g" d="M 0 0 H 100 V 100 H 0 Z M 25 25 H 75 V 75 H 25 Z" />
    </g>
  )");

  EXPECT_THAT(inherited.element, Not(InFill(Vector2d(50, 50))));
}

TEST(SVGGeometryElementTests, FillClosesOpenSubpaths) {
  auto open =
      ParseGeometry(R"(<path id="g" d="M 0 0 L 100 0 L 100 100 M 200 0 L 300 0 L 300 100" />)");

  EXPECT_THAT(open.element, InFill(Vector2d(75, 25)));
  EXPECT_THAT(open.element, Not(InFill(Vector2d(25, 75))));
  EXPECT_THAT(open.element, InFill(Vector2d(275, 25)));
  EXPECT_THAT(open.element, Not(InFill(Vector2d(225, 75))));
  EXPECT_THAT(open.element, Not(InFill(Vector2d(150, 50))));
}

TEST(SVGGeometryElementTests, NonRenderedElementsStillAnswer) {
  auto inDefs = ParseGeometry(R"(<defs><rect id="g" width="10" height="10" /></defs>)");
  auto hidden = ParseGeometry(
      R"(<rect id="g" width="10" height="10" stroke-width="2" style="display: none" />)");

  EXPECT_THAT(inDefs.element, InFill(Vector2d(5, 5)));
  EXPECT_THAT(inDefs.element, InStroke(Vector2d(0, 5)));
  EXPECT_THAT(hidden.element, InFill(Vector2d(5, 5)));
  EXPECT_THAT(hidden.element, InStroke(Vector2d(10.9, 5)));
  EXPECT_THAT(hidden.element.getPointAtLength(15), Optional(Vector2Near(10, 5)));
}

TEST(SVGGeometryElementTests, EmptyPathHasNoGeometry) {
  auto empty = ParseGeometry(R"(<path id="g" stroke-width="10" />)");

  EXPECT_THAT(empty.element, Not(InFill(Vector2d(0, 0))));
  EXPECT_THAT(empty.element, Not(InStroke(Vector2d(0, 0))));
  EXPECT_THAT(empty.element.getPointAtLength(0), IsDomError(DomErrorType::InvalidStateError));
}

TEST(SVGGeometryElementTests, StrokeIgnoresStrokePaint) {
  auto line =
      ParseGeometry(R"(<path id="g" d="M 10 50 L 90 50" stroke="none" stroke-width="10" />)");

  EXPECT_THAT(line.element, InStroke(Vector2d(50, 54)));
  EXPECT_THAT(line.element, InStroke(Vector2d(50, 55))) << "on the outline";
  EXPECT_THAT(line.element, Not(InStroke(Vector2d(50, 55.1))));
}

TEST(SVGGeometryElementTests, StrokeZeroWidthIsEmpty) {
  auto line = ParseGeometry(R"(<path id="g" d="M 10 50 L 90 50" stroke-width="0" />)");

  EXPECT_THAT(line.element, Not(InStroke(Vector2d(50, 50))));
}

TEST(SVGGeometryElementTests, StrokeButtCap) {
  auto line = ParseGeometry(
      R"(<path id="g" d="M 10 50 L 90 50" stroke-width="10" stroke-linecap="butt" />)");

  EXPECT_THAT(line.element, InStroke(Vector2d(10, 54)));
  EXPECT_THAT(line.element, Not(InStroke(Vector2d(7, 50))));
  EXPECT_THAT(line.element, Not(InStroke(Vector2d(93, 50))));
}

TEST(SVGGeometryElementTests, StrokeRoundCap) {
  auto line = ParseGeometry(
      R"(<path id="g" d="M 10 50 L 90 50" stroke-width="10" stroke-linecap="round" />)");

  EXPECT_THAT(line.element, InStroke(Vector2d(7, 50)));
  EXPECT_THAT(line.element, InStroke(Vector2d(6.5, 53.5))) << "4.95 from the end point";
  EXPECT_THAT(line.element, Not(InStroke(Vector2d(7, 54.5)))) << "5.41 from the end point";
  EXPECT_THAT(line.element, Not(InStroke(Vector2d(4.9, 50))));
}

TEST(SVGGeometryElementTests, StrokeSquareCap) {
  auto line = ParseGeometry(
      R"(<path id="g" d="M 10 50 L 90 50" stroke-width="10" stroke-linecap="square" />)");

  EXPECT_THAT(line.element, InStroke(Vector2d(7, 50)));
  EXPECT_THAT(line.element, InStroke(Vector2d(7, 54.5))) << "inside the square's corner";
  EXPECT_THAT(line.element, InStroke(Vector2d(94.9, 54.9)));
  EXPECT_THAT(line.element, Not(InStroke(Vector2d(4.9, 50))));
}

// A right-angle corner at (50, 50): the outer corner of the stroke is toward (55, 45).
constexpr std::string_view kCorner = R"(d="M 10 50 L 50 50 L 50 90" stroke-width="10")";

GeometryFixture ParseCorner(std::string_view joinAttributes) {
  return ParseGeometry(std::string(R"(<path id="g" )") + std::string(kCorner) + " " +
                       std::string(joinAttributes) + " />");
}

TEST(SVGGeometryElementTests, StrokeMiterJoin) {
  auto corner = ParseCorner(R"(stroke-linejoin="miter")");

  EXPECT_THAT(corner.element, InStroke(Vector2d(54, 46)));
  EXPECT_THAT(corner.element, InStroke(Vector2d(54.99, 45.01))) << "at the miter's corner";
  EXPECT_THAT(corner.element, InStroke(Vector2d(55, 45))) << "the miter's corner itself";
  EXPECT_THAT(corner.element, Not(InStroke(Vector2d(55.1, 44.9))));
}

TEST(SVGGeometryElementTests, StrokeMiterLimitFallsBackToBevel) {
  // The miter length ratio of a right angle is sqrt(2), above a limit of 1.
  auto corner = ParseCorner(R"(stroke-linejoin="miter" stroke-miterlimit="1")");

  EXPECT_THAT(corner.element, InStroke(Vector2d(52, 48)));
  EXPECT_THAT(corner.element, Not(InStroke(Vector2d(54, 46))));
}

TEST(SVGGeometryElementTests, StrokeBevelJoin) {
  // The bevel is the line from (50, 45) to (55, 50).
  auto corner = ParseCorner(R"(stroke-linejoin="bevel")");

  EXPECT_THAT(corner.element, InStroke(Vector2d(52, 48)));
  EXPECT_THAT(corner.element, Not(InStroke(Vector2d(53, 46.5))));
  EXPECT_THAT(corner.element, Not(InStroke(Vector2d(54, 46))));
}

TEST(SVGGeometryElementTests, StrokeRoundJoin) {
  // The round join is a circle of radius 5 around (50, 50).
  auto corner = ParseCorner(R"(stroke-linejoin="round")");

  EXPECT_THAT(corner.element, InStroke(Vector2d(53, 46.5))) << "4.61 from the corner";
  EXPECT_THAT(corner.element, InStroke(Vector2d(53.5, 46.5))) << "4.95 from the corner";
  EXPECT_THAT(corner.element, Not(InStroke(Vector2d(53.571, 46.429)))) << "5.05 from the corner";
  EXPECT_THAT(corner.element, Not(InStroke(Vector2d(54, 46)))) << "5.66 from the corner";
}

TEST(SVGGeometryElementTests, StrokeDashes) {
  // Dashes cover [0, 20], [30, 50], [60, 80] and [90, 100] along the line.
  auto dashed = ParseGeometry(
      R"(<path id="g" d="M 0 50 L 100 50" stroke-width="10" stroke-dasharray="20 10" />)");

  EXPECT_THAT(dashed.element, InStroke(Vector2d(10, 50)));
  EXPECT_THAT(dashed.element, InStroke(Vector2d(35, 53)));
  EXPECT_THAT(dashed.element, InStroke(Vector2d(95, 50)));
  EXPECT_THAT(dashed.element, Not(InStroke(Vector2d(25, 50)))) << "in a gap";
  EXPECT_THAT(dashed.element, Not(InStroke(Vector2d(55, 53)))) << "in a gap";
}

TEST(SVGGeometryElementTests, StrokeDashOffset) {
  // An offset of 10 moves the dashes to [0, 10], [20, 40], [50, 70] and [80, 100].
  auto dashed = ParseGeometry(R"(<path id="g" d="M 0 50 L 100 50" stroke-width="10"
                                    stroke-dasharray="20 10" stroke-dashoffset="10" />)");

  EXPECT_THAT(dashed.element, InStroke(Vector2d(5, 50)));
  EXPECT_THAT(dashed.element, InStroke(Vector2d(25, 50)));
  EXPECT_THAT(dashed.element, Not(InStroke(Vector2d(15, 50)))) << "in a gap";
  EXPECT_THAT(dashed.element, Not(InStroke(Vector2d(45, 50)))) << "in a gap";
}

TEST(SVGGeometryElementTests, StrokeDashesScaleWithPathLength) {
  // pathLength="50" on a line 100 long doubles the dash lengths to 20 10.
  auto dashed = ParseGeometry(R"(<path id="g" d="M 0 50 L 100 50" pathLength="50"
                                    stroke-width="10" stroke-dasharray="10 5" />)");

  EXPECT_THAT(dashed.element, InStroke(Vector2d(15, 50)));
  EXPECT_THAT(dashed.element, Not(InStroke(Vector2d(25, 50)))) << "in a gap";
  EXPECT_THAT(dashed.element, InStroke(Vector2d(35, 50)));
}

TEST(SVGGeometryElementTests, StrokeDashesWithRoundCaps) {
  // Dashes cover [0, 20] and [40, 60]; their caps reach 5 past each end.
  auto dashed = ParseGeometry(R"(<path id="g" d="M 0 50 L 100 50" stroke-width="10"
                                    stroke-dasharray="20 20" stroke-linecap="round" />)");

  EXPECT_THAT(dashed.element, InStroke(Vector2d(24, 50))) << "inside the dash's round cap";
  EXPECT_THAT(dashed.element, InStroke(Vector2d(36, 50))) << "inside the next dash's cap";
  EXPECT_THAT(dashed.element, Not(InStroke(Vector2d(24, 54)))) << "outside the round cap";
  EXPECT_THAT(dashed.element, Not(InStroke(Vector2d(30, 50)))) << "between the caps";
}

TEST(SVGGeometryElementTests, StrokeOfClosedPoint) {
  // The square cap covers 5 on each side of the point, but only if the point is in a dash.
  const auto parsePoint = [](std::string_view dashes) {
    return ParseGeometry(
        "<path id=\"g\" d=\"M50 50Z\" stroke-width=\"10\" stroke-linecap=\"square\" " +
        std::string(dashes) + "/>");
  };
  auto solid = parsePoint("");
  EXPECT_THAT(solid.element, InStroke(Vector2d(50, 50)));
  EXPECT_THAT(solid.element, InStroke(Vector2d(54.9, 45.1)));
  EXPECT_THAT(solid.element, Not(InStroke(Vector2d(55.1, 50))));

  auto dash = parsePoint(R"(stroke-dasharray="1 1")");
  EXPECT_THAT(dash.element, InStroke(Vector2d(54.9, 45.1)));

  auto gap = parsePoint(R"(stroke-dasharray="1 1" stroke-dashoffset="1.5")");
  EXPECT_THAT(gap.element, Not(InStroke(Vector2d(50, 50))));
  EXPECT_THAT(gap.element, Not(InStroke(Vector2d(54.9, 45.1))));
}

TEST(SVGGeometryElementTests, StrokeCurveIsExact) {
  auto circle = ParseGeometry(R"(<circle id="g" cx="50" cy="50" r="40" stroke-width="2" />)");

  EXPECT_THAT(circle.element, InStroke(DiagonalPoint(50, 50, 40.99)));
  EXPECT_THAT(circle.element, InStroke(DiagonalPoint(50, 50, 39.01)));
  EXPECT_THAT(circle.element, Not(InStroke(DiagonalPoint(50, 50, 41.01))));
  EXPECT_THAT(circle.element, Not(InStroke(DiagonalPoint(50, 50, 38.99))));
  EXPECT_THAT(circle.element, Not(InStroke(Vector2d(50, 50))));
}

TEST(SVGGeometryElementTests, FillLargeCircle) {
  auto circle = ParseGeometry(R"(<circle id="g" cx="0" cy="0" r="10000" />)");

  EXPECT_THAT(circle.element, InFill(Vector2d(0, 0)));
  EXPECT_THAT(circle.element, InFill(DiagonalPoint(0, 0, 9999)));
  EXPECT_THAT(circle.element, Not(InFill(DiagonalPoint(0, 0, 10001))));
}

TEST(SVGGeometryElementTests, StrokeLargeCurveIsNotFlattenedCoarsely) {
  // A 0.25 unit flattening tolerance would move this stroke's edges by more than its width.
  auto circle = ParseGeometry(R"(<circle id="g" cx="0" cy="0" r="1000" stroke-width="0.2" />)");

  EXPECT_THAT(circle.element, InStroke(DiagonalPoint(0, 0, 1000)));
  EXPECT_THAT(circle.element, InStroke(DiagonalPoint(0, 0, 1000.09)));
  EXPECT_THAT(circle.element, InStroke(DiagonalPoint(0, 0, 999.91)));
  EXPECT_THAT(circle.element, Not(InStroke(DiagonalPoint(0, 0, 1000.11))));
  EXPECT_THAT(circle.element, Not(InStroke(DiagonalPoint(0, 0, 999.89))));
}

TEST(SVGGeometryElementTests, StrokeNonScalingUnderUniformScale) {
  // The stroke is 10 wide on the canvas, so 5 wide in the element's user space.
  auto scaled = ParseGeometry(R"svg(<path id="g" transform="scale(2)" d="M 0 25 L 50 25"
                                    stroke-width="10" vector-effect="non-scaling-stroke" />)svg");
  auto scaling = ParseGeometry(
      R"svg(<path id="g" transform="scale(2)" d="M 0 25 L 50 25" stroke-width="10" />)svg");

  EXPECT_THAT(scaled.element, InStroke(Vector2d(25, 27)));
  EXPECT_THAT(scaled.element, Not(InStroke(Vector2d(25, 28))));
  EXPECT_THAT(scaling.element, InStroke(Vector2d(25, 28)));
}

TEST(SVGGeometryElementTests, StrokeNonScalingUnderRootViewBox) {
  // The root viewBox doubles user units on the canvas, so the 10 unit wide stroke is 5 user units
  // wide, as it is drawn.
  constexpr std::string_view kDocument = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100" width="200" height="200">
      <path id="g" d="M 0 25 L 100 25" stroke-width="10" vector-effect="non-scaling-stroke" />
    </svg>)svg";
  auto scaled = ParseDocumentGeometry(kDocument, 200, 200);

  EXPECT_THAT(scaled.element, InStroke(Vector2d(50, 27)));
  EXPECT_THAT(scaled.element, Not(InStroke(Vector2d(50, 28))));
}

TEST(SVGGeometryElementTests, StrokeNonScalingUnderNonUniformScale) {
  // Horizontal scaling does not change the vertical extent of a horizontal line's stroke.
  auto scaled = ParseGeometry(R"svg(<path id="g" transform="scale(2, 1)" d="M 0 25 L 50 25"
                                    stroke-width="10" vector-effect="non-scaling-stroke" />)svg");

  EXPECT_THAT(scaled.element, InStroke(Vector2d(25, 29)));
  EXPECT_THAT(scaled.element, Not(InStroke(Vector2d(25, 30.1))));
  EXPECT_THAT(scaled.element, Not(InStroke(Vector2d(-2, 25)))) << "butt cap, 4 canvas units out";
}

TEST(SVGGeometryElementTests, PointAtLengthOnLine) {
  auto line = ParseGeometry(R"(<path id="g" d="M 10 20 L 110 20" />)");

  EXPECT_THAT(line.element.getPointAtLength(-1), Optional(Vector2Near(10, 20)));
  EXPECT_THAT(line.element.getPointAtLength(0), Optional(Vector2Near(10, 20)));
  EXPECT_THAT(line.element.getPointAtLength(50), Optional(Vector2Near(60, 20)));
  EXPECT_THAT(line.element.getPointAtLength(100), Optional(Vector2Near(110, 20)));
  EXPECT_THAT(line.element.getPointAtLength(150), Optional(Vector2Near(110, 20)));
}

TEST(SVGGeometryElementTests, PointAtLengthNonFiniteIsATypeError) {
  auto line = ParseGeometry(R"(<path id="g" d="M 10 20 L 110 20" />)");

  EXPECT_THAT(line.element.getPointAtLength(std::numeric_limits<double>::quiet_NaN()),
              IsDomError(DomErrorType::TypeError));
  EXPECT_THAT(line.element.getPointAtLength(std::numeric_limits<double>::infinity()),
              IsDomError(DomErrorType::TypeError));
}

TEST(SVGGeometryElementTests, PointAtLengthIgnoresPathLength) {
  auto line = ParseGeometry(R"(<path id="g" d="M 10 20 L 110 20" pathLength="10" />)");

  EXPECT_THAT(line.element.getPointAtLength(5), Optional(Vector2Near(15, 20)));
  EXPECT_THAT(line.element.getPointAtLength(50), Optional(Vector2Near(60, 20)));
}

TEST(SVGGeometryElementTests, PointAtLengthOnRect) {
  // The rect's path starts at (x, y) and runs clockwise.
  auto rect = ParseGeometry(R"(<rect id="g" x="0" y="0" width="10" height="20" />)");

  EXPECT_THAT(rect.element.getPointAtLength(5), Optional(Vector2Near(5, 0)));
  EXPECT_THAT(rect.element.getPointAtLength(15), Optional(Vector2Near(10, 5)));
  EXPECT_THAT(rect.element.getPointAtLength(60), Optional(Vector2Near(0, 0)));
  EXPECT_THAT(rect.element.getPointAtLength(1000), Optional(Vector2Near(0, 0)));
}

TEST(SVGGeometryElementTests, PointAtLengthOnCircle) {
  // The circle's path starts at (cx + r, cy) and runs clockwise.
  auto circle = ParseGeometry(R"(<circle id="g" cx="0" cy="0" r="10" />)");
  const double circumference = circle.element.computedPathLength();
  ASSERT_THAT(circumference, testing::DoubleNear(2.0 * std::numbers::pi * 10.0, 0.01));

  EXPECT_THAT(circle.element.getPointAtLength(0), Optional(Vector2Near(10, 0)));
  EXPECT_THAT(circle.element.getPointAtLength(circumference / 4.0), Optional(Vector2Near(0, 10)));
  EXPECT_THAT(circle.element.getPointAtLength(circumference / 2.0), Optional(Vector2Near(-10, 0)));
  EXPECT_THAT(circle.element.getPointAtLength(circumference * 2.0), Optional(Vector2Near(10, 0)));
}

}  // namespace donner::svg
