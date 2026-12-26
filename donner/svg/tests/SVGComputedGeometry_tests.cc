/// @file
/// Computed geometry getters of rect, circle, ellipse and image, for lengths and viewports whose
/// size depends on the font.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGEllipseElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

using testing::Eq;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

using Unit = Lengthd::Unit;

SVGDocument ParseDocument(const std::string& content) {
  ParseWarningSink warnings;
  auto result = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200" font-size="20">)svg" +
          content + "</svg>",
      warnings);
  EXPECT_THAT(result, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  return std::move(result).result();
}

template <typename ElementType>
ElementType Query(SVGDocument& document, std::string_view selector) {
  return document.querySelector(selector)->cast<ElementType>();
}

/// A template, because SVGRectElement hides the getter of the base class.
template <typename ElementType>
double SplineWidth(const ElementType& element) {
  const std::optional<Path> spline = element.computedSpline();
  return spline ? spline->bounds().width() : 0.0;
}

double RectWidth(SVGDocument& document, std::string_view selector) {
  return SplineWidth(Query<SVGRectElement>(document, selector));
}

double CircleWidth(SVGDocument& document, std::string_view selector) {
  const auto circle = Query<SVGCircleElement>(document, selector);
  (void)circle.computedR();
  return SplineWidth(circle);
}

double EllipseWidth(SVGDocument& document, std::string_view selector) {
  const auto ellipse = Query<SVGEllipseElement>(document, selector);
  (void)ellipse.computedCx();
  return SplineWidth(ellipse);
}

double ImageWidth(SVGDocument& document, std::string_view selector) {
  const std::optional<Box2d> bounds = Query<SVGImageElement>(document, selector).computedBounds();
  return bounds ? bounds->width() : 0.0;
}

/// All views refer to string literals.
struct GeometryCase {
  std::string_view name;
  std::string_view inEm;       ///< Attributes that make the element two `em` wide.
  std::string_view inPercent;  ///< Attributes with a size relative to the viewport.
  double (*width)(SVGDocument& document, std::string_view selector);
};

void PrintTo(const GeometryCase& testCase, std::ostream* os) {
  *os << testCase.name;
}

class SVGComputedGeometryTest : public testing::TestWithParam<GeometryCase> {
protected:
  static std::string Element(std::string_view id, std::string_view attributes) {
    return "<" + std::string(GetParam().name) + " id=\"" + std::string(id) + "\" " +
           std::string(attributes) + "/>";
  }

  static double Width(SVGDocument& document, std::string_view selector) {
    return GetParam().width(document, selector);
  }
};

TEST_P(SVGComputedGeometryTest, EmUsesTheFontSizeOfTheElement) {
  for (const bool drawFirst : {false, true}) {
    SCOPED_TRACE(drawFirst);
    SVGDocument document = ParseDocument(Element("a", GetParam().inEm));
    if (drawFirst) {
      Renderer().draw(document);
    }
    EXPECT_THAT(Width(document, "#a"), testing::DoubleNear(40, 1e-3));

    document.querySelector("#a")->setStyle("font-size: 10px");
    EXPECT_THAT(Width(document, "#a"), testing::DoubleNear(20, 1e-3));
  }
}

TEST_P(SVGComputedGeometryTest, ViewportInFontUnitsHasTheSameSizeInEveryOrder) {
  const std::string content = "<svg width=\"10ex\" height=\"30\">" +
                              Element("a", GetParam().inPercent) +
                              Element("b", GetParam().inPercent) + "</svg>";
  SVGDocument renderedFirst = ParseDocument(content);
  Renderer().draw(renderedFirst);
  const double expected = Width(renderedFirst, "#a");
  ASSERT_THAT(expected, testing::Gt(0));

  SVGDocument document = ParseDocument(content);
  EXPECT_THAT(Width(document, "#a"), testing::DoubleNear(expected, 1e-6));
  EXPECT_THAT(document.querySelector("#b")->cast<SVGGraphicsElement>().getBBox().width(),
              testing::DoubleNear(expected, 1e-3));
  Renderer().draw(document);
  EXPECT_THAT(Width(document, "#b"), testing::DoubleNear(expected, 1e-6));

  // A transform getter computes layout without loading the fonts.
  for (const bool draw : {false, true}) {
    SCOPED_TRACE(draw);
    SVGDocument transformFirst = ParseDocument(content);
    EXPECT_THAT(transformFirst.querySelector("#a")->cast<SVGGraphicsElement>().getCTM(),
                testing::Ne(std::nullopt));
    if (draw) {
      Renderer().draw(transformFirst);
    }
    EXPECT_THAT(Width(transformFirst, "#a"), testing::DoubleNear(expected, 1e-6));
  }
}

INSTANTIATE_TEST_SUITE_P(
    Elements, SVGComputedGeometryTest,
    testing::Values(
        GeometryCase{"rect", R"(width="2em" height="1")", R"(width="50%" height="1")", &RectWidth},
        GeometryCase{"circle", R"(r="1em")", R"(r="50%")", &CircleWidth},
        GeometryCase{"ellipse", R"(rx="1em" ry="1")", R"(rx="50%" ry="1")", &EllipseWidth},
        GeometryCase{"image", R"(width="2em" height="1")", R"(width="50%" height="1")",
                     &ImageWidth}),
    [](const testing::TestParamInfo<GeometryCase>& info) { return std::string(info.param.name); });

/// At font size 20 these radii are 5 and -5. At the default size of 16 they would be -3 and 3. A
/// negative result counts as zero.
TEST(SVGComputedGeometryTests, RadiiInEmUseTheFontSizeOfTheElement) {
  SVGDocument document = ParseDocument(R"svg(
    <rect id="rect-rx" width="50" height="50" rx="calc(2em - 35px)" ry="7"/>
    <rect id="rect-rx-px" width="50" height="50" rx="5" ry="7"/>
    <rect id="rect-ry" width="50" height="50" rx="7" ry="calc(2em - 35px)"/>
    <rect id="rect-ry-px" width="50" height="50" rx="7" ry="5"/>
    <rect id="rect-negative-rx" width="50" height="50" rx="calc(35px - 2em)" ry="7"/>
    <rect id="rect-negative-ry" width="50" height="50" rx="7" ry="calc(35px - 2em)"/>
    <ellipse id="ellipse-rx" rx="calc(2em - 35px)" ry="7"/>
    <ellipse id="ellipse-ry" rx="7" ry="calc(2em - 35px)"/>
    <ellipse id="ellipse-negative-rx" rx="calc(35px - 2em)" ry="7"/>
    <ellipse id="ellipse-negative-ry" rx="7" ry="calc(35px - 2em)"/>
  )svg");
  const auto points = [&](std::string_view id) {
    const std::optional<Path> spline = Query<SVGRectElement>(document, id).computedSpline();
    return spline ? std::vector<Vector2d>(spline->points().begin(), spline->points().end())
                  : std::vector<Vector2d>();
  };
  EXPECT_THAT(points("#rect-rx"),
              testing::AllOf(Ne(points("#rect-ry")), Eq(points("#rect-rx-px"))));
  EXPECT_THAT(points("#rect-ry"), Eq(points("#rect-ry-px")));

  const auto bounds = [&](std::string_view id) {
    return Query<SVGEllipseElement>(document, id).worldBounds();
  };
  EXPECT_THAT(bounds("#ellipse-rx"), Optional(Eq(Box2d(Vector2d(-5, -7), Vector2d(5, 7)))));
  EXPECT_THAT(bounds("#ellipse-ry"), Optional(Eq(Box2d(Vector2d(-7, -5), Vector2d(7, 5)))));
  EXPECT_THAT(bounds("#ellipse-negative-rx"), Eq(std::nullopt));
  EXPECT_THAT(bounds("#ellipse-negative-ry"), Eq(std::nullopt));

  // The getters return the expression itself, and not the other radius of 7.
  FontMetrics metrics;
  metrics.fontSize = 20;
  const auto pixels = [&](const Lengthd& length) { return length.toPixels(Box2d(), metrics); };
  EXPECT_THAT(pixels(Query<SVGRectElement>(document, "#rect-rx").computedRx()), Eq(5));
  EXPECT_THAT(pixels(Query<SVGRectElement>(document, "#rect-ry").computedRy()), Eq(5));
  EXPECT_THAT(pixels(Query<SVGRectElement>(document, "#rect-negative-rx").computedRx()), Eq(0));
  EXPECT_THAT(pixels(Query<SVGRectElement>(document, "#rect-negative-ry").computedRy()), Eq(0));
  EXPECT_THAT(pixels(Query<SVGEllipseElement>(document, "#ellipse-rx").computedRx()), Eq(5));
  EXPECT_THAT(pixels(Query<SVGEllipseElement>(document, "#ellipse-ry").computedRy()), Eq(5));
  EXPECT_THAT(pixels(Query<SVGEllipseElement>(document, "#ellipse-negative-rx").computedRx()),
              Eq(0));
  EXPECT_THAT(pixels(Query<SVGEllipseElement>(document, "#ellipse-negative-ry").computedRy()),
              Eq(0));
}

TEST(SVGComputedGeometryTests, ImageWorldBoundsFollowTheFontSizeAfterADraw) {
  SVGDocument document = ParseDocument(R"svg(<image id="a" width="2em" height="1"/>)svg");
  Renderer().draw(document);
  const auto image = Query<SVGImageElement>(document, "#a");
  EXPECT_THAT(image.worldBounds(), Optional(Eq(Box2d::FromXYWH(0, 0, 40, 1))));

  document.querySelector("#a")->setStyle("font-size: 10px");
  EXPECT_THAT(image.worldBounds(), Optional(Eq(Box2d::FromXYWH(0, 0, 20, 1))));
}

/// A `<use>` instance is first sized before the first render loads the fonts.
TEST(SVGComputedGeometryTests, InstanceInFontUnitsHasTheSameSizeInEveryOrder) {
  constexpr std::string_view kContents[] = {
      R"svg(<symbol id="s"><rect width="100%" height="10"/></symbol>
            <svg width="10ex" height="30"><use id="a" href="#s" width="50%" height="10"/></svg>)svg",
      R"svg(<symbol id="s"><rect width="100%" height="10"/></symbol>
            <use id="a" href="#s" width="5ex" height="10"/>)svg",
      R"svg(<symbol id="s"><rect width="100%" height="10"/></symbol>
            <use id="a" href="#s" width="calc(4ex + 1ex)" height="10"/>)svg",
      R"svg(<symbol id="s"><rect width="100%" height="10"/></symbol>
            <use id="a" href="#s" width="var(--w)" height="10" style="--w: calc(4ex + 1ex)"/>)svg",
      R"svg(<symbol id="s" width="5ex" height="10"><rect width="100%" height="10"/></symbol>
            <use id="a" href="#s"/>)svg",
      R"svg(<defs><svg id="s" width="5ex" height="10"><rect width="100%" height="10"/></svg></defs>
            <use id="a" href="#s"/>)svg",
  };
  for (const std::string_view content : kContents) {
    SCOPED_TRACE(content);
    const std::string withReference =
        std::string(content) + R"svg(<rect id="reference" width="5ex" height="1"/>)svg";
    SVGDocument drawnFirst = ParseDocument(withReference);
    Renderer().draw(drawnFirst);
    const double expected = RectWidth(drawnFirst, "#reference");
    EXPECT_THAT(expected, testing::Not(testing::DoubleNear(50, 0.5)))
        << "The font has the x-height of the fallback, so this test cannot fail";
    EXPECT_THAT(Query<SVGGraphicsElement>(drawnFirst, "#a").getBBox().width(),
                testing::DoubleNear(expected, 1e-3));

    SVGDocument fontsFirst = ParseDocument(withReference);
    (void)RectWidth(fontsFirst, "#reference");
    Renderer().draw(fontsFirst);
    EXPECT_THAT(Query<SVGGraphicsElement>(fontsFirst, "#a").getBBox().width(),
                testing::DoubleNear(expected, 1e-3));

    // Each size is relative to the font size, so half the font size gives half the size.
    drawnFirst.svgElement().setAttribute("font-size", "10");
    Renderer().draw(drawnFirst);
    EXPECT_THAT(Query<SVGGraphicsElement>(drawnFirst, "#a").getBBox().width(),
                testing::DoubleNear(expected / 2, 1e-3));
  }
}

TEST(SVGComputedGeometryTests, NestedViewportFollowsAFontSizeEditInTheNextDraw) {
  SVGDocument document = ParseDocument(
      R"svg(<svg width="4em" height="30"><rect id="a" width="50%" height="1"/></svg>)svg");
  Renderer().draw(document);
  EXPECT_THAT(RectWidth(document, "#a"), testing::DoubleNear(40, 1e-3));
  document.svgElement().setAttribute("font-size", "10");
  Renderer().draw(document);
  EXPECT_THAT(RectWidth(document, "#a"), testing::DoubleNear(20, 1e-3));
}

/// Each getter runs on a new document, because the first one stores the new path.
TEST(SVGComputedGeometryTests, GeometryQueriesFollowAStyleEditAfterADraw) {
  for (const std::string_view style : {"font-size: 10px", "r: 10px"}) {
    SCOPED_TRACE(style);
    const auto editedDocument = [&] {
      SVGDocument document = ParseDocument(R"svg(<circle id="a" cx="50" cy="50" r="1em"/>)svg");
      Renderer().draw(document);
      EXPECT_THAT(SplineWidth(Query<SVGGeometryElement>(document, "#a")),
                  testing::DoubleNear(40, 1e-3));
      document.querySelector("#a")->setStyle(style);
      return document;
    };
    SVGDocument splineDocument = editedDocument();
    EXPECT_THAT(SplineWidth(Query<SVGGeometryElement>(splineDocument, "#a")),
                testing::DoubleNear(20, 1e-3));
    SVGDocument lengthDocument = editedDocument();
    EXPECT_THAT(Query<SVGGeometryElement>(lengthDocument, "#a").computedPathLength(),
                testing::DoubleNear(62.8, 0.1));
    SVGDocument boundsDocument = editedDocument();
    EXPECT_THAT(Query<SVGGeometryElement>(boundsDocument, "#a").worldBounds(),
                Optional(testing::Property(&Box2d::width, testing::DoubleNear(20, 1e-3))));
    SVGDocument fillDocument = editedDocument();
    EXPECT_FALSE(Query<SVGGeometryElement>(fillDocument, "#a").isPointInFill(Vector2d(65, 50)));
  }
}

TEST(SVGComputedGeometryTests, GeometryQueriesFollowAnInheritedStyleEditAfterADraw) {
  SVGDocument document =
      ParseDocument(R"svg(<g id="g"><rect id="a" width="2em" height="1"/></g>)svg");
  Renderer().draw(document);
  document.querySelector("#g")->setStyle("font-size: 10px");
  EXPECT_THAT(SplineWidth(Query<SVGGeometryElement>(document, "#a")),
              testing::DoubleNear(20, 1e-3));
}

TEST(SVGComputedGeometryTests, RectSizedOnlyByCssHasASpline) {
  SVGDocument document = ParseDocument(R"svg(<rect id="a" style="width: 40px; height: 5px"/>)svg");
  EXPECT_THAT(RectWidth(document, "#a"), testing::DoubleNear(40, 1e-6));
}

}  // namespace
}  // namespace donner::svg
