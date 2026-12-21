#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/core/tests/PathTestUtils.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::ElementsAre;
using testing::Ne;

namespace donner::svg {
namespace {

using Command = Path::Command;
using CommandType = Path::Verb;

MATCHER_P(ComputedSplineIs, matchers, "") {
  const auto maybeSpline = arg.element.computedSpline();
  if (!maybeSpline) {
    *result_listener << "spline is empty";
    return false;
  }
  return testing::ExplainMatchResult(matchers, *maybeSpline, result_listener);
}

TEST(SVGPolygonPolylineElementTests, PolygonDefaultsAndSetPoints) {
  SVGDocument document;
  SVGPolygonElement polygon = SVGPolygonElement::Create(document);

  EXPECT_TRUE(polygon.points().empty());
  polygon.setPoints({Vector2d(1, 2), Vector2d(3, 4), Vector2d(5, 6)});
  EXPECT_THAT(polygon.points(), ElementsAre(Vector2d(1, 2), Vector2d(3, 4), Vector2d(5, 6)));
  EXPECT_THAT(polygon.tryCast<SVGGeometryElement>(), Ne(std::nullopt));
}

TEST(SVGPolygonPolylineElementTests, PolylineDefaultsAndSetPoints) {
  SVGDocument document;
  SVGPolylineElement polyline = SVGPolylineElement::Create(document);

  EXPECT_TRUE(polyline.points().empty());
  polyline.setPoints({Vector2d(1, 2), Vector2d(3, 4), Vector2d(5, 6)});
  EXPECT_THAT(polyline.points(), ElementsAre(Vector2d(1, 2), Vector2d(3, 4), Vector2d(5, 6)));
  EXPECT_THAT(polyline.tryCast<SVGGeometryElement>(), Ne(std::nullopt));
}

TEST(SVGPolygonPolylineElementTests, PolygonComputedSplineClosesPath) {
  EXPECT_THAT(
      instantiateSubtreeElementAs<SVGPolygonElement>(R"(<polygon points="10,10 20,20 30,10"/>)"),
      ComputedSplineIs(PointsAndCommandsAre(
          ElementsAre(Vector2d(10, 10), Vector2d(20, 20), Vector2d(30, 10)),
          ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1},
                      Command{CommandType::LineTo, 2}, Command{CommandType::ClosePath, 0}))));
}

TEST(SVGPolygonPolylineElementTests, PolylineComputedSplineStaysOpen) {
  EXPECT_THAT(
      instantiateSubtreeElementAs<SVGPolylineElement>(R"(<polyline points="10,10 20,20 30,10"/>)"),
      ComputedSplineIs(PointsAndCommandsAre(
          ElementsAre(Vector2d(10, 10), Vector2d(20, 20), Vector2d(30, 10)),
          ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1},
                      Command{CommandType::LineTo, 2}))));
}

}  // namespace

namespace {

/// Advances \p document to \p seconds and prepares it for rendering, which applies animation.
void PrepareAtTime(SVGDocument& document, double seconds) {
  document.setTime(seconds);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
}

}  // namespace

/// Computed points apply the `points` animation of the last render.
TEST(SVGPolylineElementTests, ComputedPointsApplyAnimation) {
  SVGDocument document = instantiateSubtree(R"(
    <polyline id="p" points="0,0 4,0 4,4">
      <set attributeName="points" to="0,0 8,0 8,8" dur="2s"/>
    </polyline>)");
  const auto polyline = document.querySelector("#p")->cast<SVGPolylineElement>();
  EXPECT_THAT(polyline.computedPoints(),
              ElementsAre(Vector2d(0, 0), Vector2d(4, 0), Vector2d(4, 4)));

  PrepareAtTime(document, 1);
  EXPECT_THAT(polyline.computedPoints(),
              ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 8)));

  PrepareAtTime(document, 3);
  EXPECT_THAT(polyline.computedPoints(),
              ElementsAre(Vector2d(0, 0), Vector2d(4, 0), Vector2d(4, 4)));
}

/// Computed points apply an interpolated `points` animation of the last render.
TEST(SVGPolygonElementTests, ComputedPointsApplyAnimation) {
  SVGDocument document = instantiateSubtree(R"(
    <polygon id="p" points="0,0 4,0 4,4">
      <animate attributeName="points" from="0,0 4,0 4,4" to="0,0 12,0 12,8" dur="2s"/>
    </polygon>)");
  const auto polygon = document.querySelector("#p")->cast<SVGPolygonElement>();

  PrepareAtTime(document, 1);
  EXPECT_THAT(polygon.computedPoints(),
              ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 6)));

  PrepareAtTime(document, 3);
  EXPECT_THAT(polygon.computedPoints(),
              ElementsAre(Vector2d(0, 0), Vector2d(4, 0), Vector2d(4, 4)));
}

}  // namespace donner::svg
