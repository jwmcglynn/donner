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

#include "donner/base/ParseWarningSink.h"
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

/// A negative radius is ignored, and the other one is used. At font size 20 this radius is -5; it
/// would be positive at the default size of 16.
TEST(SVGComputedGeometryTests, RadiiInEmUseTheFontSizeOfTheElement) {
  SVGDocument document = ParseDocument(R"svg(
    <rect id="rect-rx" width="50" height="50" rx="calc(35px - 2em)" ry="7"/>
    <rect id="rect-ry" width="50" height="50" rx="7" ry="calc(35px - 2em)"/>
    <ellipse id="ellipse-rx" rx="calc(35px - 2em)" ry="7"/>
    <ellipse id="ellipse-ry" rx="7" ry="calc(35px - 2em)"/>
  )svg");
  EXPECT_THAT(Query<SVGRectElement>(document, "#rect-rx").computedRx(), LengthIs(7, Unit::None));
  EXPECT_THAT(Query<SVGRectElement>(document, "#rect-ry").computedRy(), LengthIs(7, Unit::None));
  EXPECT_THAT(Query<SVGEllipseElement>(document, "#ellipse-rx").computedRx(),
              LengthIs(7, Unit::None));
  EXPECT_THAT(Query<SVGEllipseElement>(document, "#ellipse-ry").computedRy(),
              LengthIs(7, Unit::None));
}

TEST(SVGComputedGeometryTests, ImageWorldBoundsFollowTheFontSizeAfterADraw) {
  SVGDocument document = ParseDocument(R"svg(<image id="a" width="2em" height="1"/>)svg");
  Renderer().draw(document);
  const auto image = Query<SVGImageElement>(document, "#a");
  EXPECT_THAT(image.worldBounds(), Optional(Eq(Box2d::FromXYWH(0, 0, 40, 1))));

  document.querySelector("#a")->setStyle("font-size: 10px");
  EXPECT_THAT(image.worldBounds(), Optional(Eq(Box2d::FromXYWH(0, 0, 20, 1))));
}

TEST(SVGComputedGeometryTests, RectSizedOnlyByCssHasASpline) {
  SVGDocument document = ParseDocument(R"svg(<rect id="a" style="width: 40px; height: 5px"/>)svg");
  EXPECT_THAT(RectWidth(document, "#a"), testing::DoubleNear(40, 1e-6));
}

}  // namespace
}  // namespace donner::svg
