#include "donner/svg/SVGLength.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/RendererUtils.h"

using testing::DoubleNear;
using testing::Optional;

namespace donner::svg {
namespace {

using Unit = Lengthd::Unit;
using Extent = Lengthd::Extent;

constexpr double kTolerance = 1e-9;

auto Near(double expected) {
  return DoubleNear(expected, kTolerance);
}

/// The outermost svg is 400x200 with a 200x50 viewBox; `#inner` maps a 40x30 viewBox.
SVGDocument NestedViewports() {
  ParseWarningSink warnings;
  auto result = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="200" viewBox="0 0 200 50" font-size="20">
      <rect id="outside"/>
      <svg id="inner" x="5" width="100" height="30" viewBox="0 0 40 30">
        <g font-size="10"><rect id="inside" stroke-width="calc(50% + 2em)"/></g>
        <rect id="noFont" font-size="0"/>
      </svg>
      <svg width="0" height="30"><rect id="noWidth"/></svg>
    </svg>
  )svg",
                                            warnings);
  EXPECT_THAT(result, NoParseError());
  return std::move(result.result());
}

SVGElement Query(SVGDocument& document, std::string_view selector) {
  return document.querySelector(selector).value();
}

TEST(SVGLengthTests, PercentagesReferToTheViewportAroundTheElement) {
  SVGDocument document = NestedViewports();
  const Lengthd half(50, Unit::Percent);

  const SVGElement outside = Query(document, "#outside");
  EXPECT_THAT(LengthToUserUnits(outside, half, Extent::X), Optional(Near(100)));
  EXPECT_THAT(LengthToUserUnits(outside, half, Extent::Y), Optional(Near(25)));
  EXPECT_THAT(LengthToUserUnits(outside, half, Extent::Mixed),
              Optional(Near(0.5 * std::sqrt((200.0 * 200.0 + 50.0 * 50.0) / 2.0))));

  const SVGElement inside = Query(document, "#inside");
  EXPECT_THAT(LengthToUserUnits(inside, half, Extent::X), Optional(Near(20)));
  EXPECT_THAT(LengthToUserUnits(inside, half, Extent::Y), Optional(Near(15)));

  // A nested svg is placed in the viewport around it, not in the one that it establishes. The
  // outermost svg has none around it, so its own size counts.
  EXPECT_THAT(LengthToUserUnits(Query(document, "#inner"), half, Extent::X), Optional(Near(100)));
  EXPECT_THAT(LengthToUserUnits(document.svgElement(), half, Extent::X), Optional(Near(200)));
  EXPECT_THAT(LengthToUserUnits(document.svgElement(), half, Extent::Y), Optional(Near(100)));
}

TEST(SVGLengthTests, FontAndAbsoluteUnits) {
  SVGDocument document = NestedViewports();
  const SVGElement inside = Query(document, "#inside");

  EXPECT_THAT(LengthToUserUnits(inside, Lengthd(3), Extent::X), Optional(Near(3)));
  EXPECT_THAT(LengthToUserUnits(inside, Lengthd(2, Unit::In), Extent::X), Optional(Near(192)));
  EXPECT_THAT(LengthToUserUnits(inside, Lengthd(2, Unit::Em), Extent::X), Optional(Near(20)));
  EXPECT_THAT(LengthToUserUnits(inside, Lengthd(2, Unit::Rem), Extent::X), Optional(Near(40)));
  EXPECT_THAT(LengthToUserUnits(document.svgElement(), Lengthd(2, Unit::Em), Extent::X),
              Optional(Near(40)));

  // The x-height depends on the font, and is a part of its size.
  EXPECT_THAT(LengthToUserUnits(inside, Lengthd(1, Unit::Ex), Extent::X),
              Optional(testing::AllOf(testing::Gt(0.0), testing::Lt(10.0))));
}

TEST(SVGLengthTests, ViewportUnitsReferToTheDocument) {
  SVGDocument document = NestedViewports();
  for (const std::string_view selector : {"#outside", "#inside", "#inner"}) {
    SCOPED_TRACE(selector);
    const SVGElement element = Query(document, selector);
    EXPECT_THAT(LengthToUserUnits(element, Lengthd(10, Unit::Vw), Extent::X), Optional(Near(40)));
    EXPECT_THAT(LengthToUserUnits(element, Lengthd(10, Unit::Vh), Extent::X), Optional(Near(20)));
  }
}

TEST(SVGLengthTests, CalcMatchesTheRenderedLength) {
  SVGDocument document = NestedViewports();
  const auto inside = Query(document, "#inside").cast<SVGGraphicsElement>();
  const Lengthd strokeWidth = inside.getComputedStyle().strokeWidth.get().value();
  ASSERT_TRUE(strokeWidth.hasMathExpr());

  // 50% of sqrt((40^2 + 30^2) / 2), and two times the font size of 10.
  const double expected = 0.5 * 50.0 / std::sqrt(2.0) + 20.0;
  EXPECT_THAT(LengthToUserUnits(inside, strokeWidth, Extent::Mixed), Optional(Near(expected)));
  EXPECT_THAT(inside.computedStrokeWidth(), Near(expected));
  EXPECT_THAT(ConvertLengthToUnit(inside, strokeWidth, Unit::Px, Extent::Mixed),
              Optional(LengthIs(Near(expected), Unit::Px)));
}

TEST(SVGLengthTests, FollowsEdits) {
  SVGDocument document = NestedViewports();
  SVGElement inside = Query(document, "#inside");
  ASSERT_THAT(LengthToUserUnits(inside, Lengthd(50, Unit::Percent), Extent::X), Optional(Near(20)));

  Query(document, "#inner").setAttribute("viewBox", "0 0 80 30");
  EXPECT_THAT(LengthToUserUnits(inside, Lengthd(50, Unit::Percent), Extent::X), Optional(Near(40)));
  inside.setStyle("font-size: 7px");
  EXPECT_THAT(LengthToUserUnits(inside, Lengthd(2, Unit::Em), Extent::X), Optional(Near(14)));
}

TEST(SVGLengthTests, ConvertKeepsTheResolvedLength) {
  SVGDocument document = NestedViewports();
  const SVGElement inside = Query(document, "#inside");
  const auto convert = [&inside](const Lengthd& length, Unit unit) {
    return ConvertLengthToUnit(inside, length, unit, Extent::X);
  };

  EXPECT_THAT(convert(Lengthd(30), Unit::Percent), Optional(LengthIs(Near(75), Unit::Percent)));
  EXPECT_THAT(convert(Lengthd(75, Unit::Percent), Unit::None),
              Optional(LengthIs(Near(30), Unit::None)));
  EXPECT_THAT(convert(Lengthd(1, Unit::In), Unit::Cm), Optional(LengthIs(Near(2.54), Unit::Cm)));
  EXPECT_THAT(convert(Lengthd(50, Unit::Percent), Unit::Em), Optional(LengthIs(Near(2), Unit::Em)));
  EXPECT_THAT(convert(Lengthd(3, Unit::Em), Unit::Rem), Optional(LengthIs(Near(1.5), Unit::Rem)));
  EXPECT_THAT(convert(Lengthd(-20), Unit::Vw), Optional(LengthIs(Near(-5), Unit::Vw)));

  const auto inEx = convert(Lengthd(12), Unit::Ex);
  ASSERT_THAT(inEx, HoldsValue(testing::_));
  EXPECT_THAT(LengthToUserUnits(inside, *inEx, Extent::X), Optional(Near(12)));
}

TEST(SVGLengthTests, ConvertNeedsAUnitThatHasASize) {
  SVGDocument document = NestedViewports();
  EXPECT_THAT(ConvertLengthToUnit(Query(document, "#noFont"), Lengthd(5), Unit::Em, Extent::X),
              IsDomError(DomErrorType::OperationError));
  const SVGElement noWidth = Query(document, "#noWidth");
  EXPECT_THAT(ConvertLengthToUnit(noWidth, Lengthd(5), Unit::Percent, Extent::X),
              IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(ConvertLengthToUnit(noWidth, Lengthd(0), Unit::Percent, Extent::X),
              IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(ConvertLengthToUnit(noWidth, Lengthd(15), Unit::Percent, Extent::Y),
              Optional(LengthIs(Near(50), Unit::Percent)));
}

TEST(SVGLengthTests, OnlyAbsoluteUnitsResolveOutsideTheDocumentTree) {
  SVGDocument document = NestedViewports();
  SVGSVGElement svg = SVGSVGElement::Create(document);
  svg.setViewBox(Box2d::FromXYWH(0, 0, 10, 10));
  SVGRectElement rect = SVGRectElement::Create(document);
  svg.appendChild(rect);

  for (const SVGElement& element : {SVGElement(svg), SVGElement(rect)}) {
    EXPECT_THAT(LengthToUserUnits(element, Lengthd(1, Unit::In), Extent::X), Optional(Near(96)));
    EXPECT_THAT(ConvertLengthToUnit(element, Lengthd(48), Unit::In, Extent::X),
                Optional(LengthIs(Near(0.5), Unit::In)));
    for (const Unit unit : {Unit::Percent, Unit::Em, Unit::Rem, Unit::Vw}) {
      EXPECT_THAT(LengthToUserUnits(element, Lengthd(50, unit), Extent::X),
                  IsDomError(DomErrorType::NotSupportedError));
      EXPECT_THAT(ConvertLengthToUnit(element, Lengthd(50), unit, Extent::X),
                  IsDomError(DomErrorType::NotSupportedError));
      EXPECT_THAT(ConvertLengthToUnit(element, Lengthd(50, unit), Unit::Px, Extent::X),
                  IsDomError(DomErrorType::NotSupportedError));
    }
  }

  // The same element resolves them once it is in the tree.
  Query(document, "#inner").appendChild(rect);
  EXPECT_THAT(LengthToUserUnits(rect, Lengthd(50, Unit::Percent), Extent::X), Optional(Near(20)));
  rect.remove();
  EXPECT_THAT(LengthToUserUnits(rect, Lengthd(50, Unit::Percent), Extent::X),
              IsDomError(DomErrorType::NotSupportedError));
}

TEST(SVGLengthTests, OutermostPercentagesFollowTheCanvasSize) {
  SVGDocument document = NestedViewports();
  document.setCanvasSize(800, 400);
  EXPECT_THAT(LengthToUserUnits(document.svgElement(), Lengthd(50, Unit::Percent), Extent::X),
              Optional(Near(400)));
  EXPECT_THAT(LengthToUserUnits(Query(document, "#outside"), Lengthd(50, Unit::Percent), Extent::X),
              Optional(Near(100)));
}

/// Lengths that do not use font metrics themselves can refer to a size that does. The first query
/// of a document has to use the metrics of the font for them.
TEST(SVGLengthTests, SizesInFontUnitsUseTheFontInTheFirstQuery) {
  const std::pair<std::string_view, Lengthd> cases[] = {
      {"#font", Lengthd(2, Unit::Em)},
      {"#viewport", Lengthd(40, Unit::Percent)},
  };
  for (const auto& [selector, length] : cases) {
    SCOPED_TRACE(selector);
    ParseWarningSink warnings;
    auto result = parser::SVGParser::ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="400" height="200" font-size="20">
        <g font-size="2ex"><rect id="font"/></g>
        <svg width="10ex" height="30"><rect id="viewport"/></svg>
      </svg>
    )svg",
                                              warnings);
    ASSERT_THAT(result, NoParseError());
    SVGDocument document = std::move(result.result());

    // Both lengths are four times the x-height of the root element.
    const Expected<double, DomError> value =
        LengthToUserUnits(Query(document, selector), length, Extent::X);
    const Expected<double, DomError> ex =
        LengthToUserUnits(document.svgElement(), Lengthd(1, Unit::Ex), Extent::X);
    ASSERT_THAT(ex, HoldsValue(testing::_));
    EXPECT_THAT(value, Optional(Near(4 * *ex)));
  }
}

/// The rendered document keeps its animated values, and percentages refer to them.
TEST(SVGLengthTests, QueriesKeepAnimatedValues) {
  ParseWarningSink warnings;
  auto result = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="200" font-size="20">
      <set attributeName="width" to="100"/>
      <g id="moved">
        <animateTransform attributeName="transform" type="translate" from="10" to="10" dur="5s"/>
      </g>
    </svg>
  )svg",
                                            warnings);
  ASSERT_THAT(result, NoParseError());
  SVGDocument document = std::move(result.result());
  document.setTime(1);
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);

  const SVGGraphicsElement moved = Query(document, "#moved").cast<SVGGraphicsElement>();
  ASSERT_THAT(moved.transform(), TransformEq(Transform2d::Translate(10, 0)));
  EXPECT_THAT(LengthToUserUnits(moved, Lengthd(1, Unit::Em), Extent::X), Optional(Near(20)));
  EXPECT_THAT(moved.transform(), TransformEq(Transform2d::Translate(10, 0)));

  const Lengthd half(50, Unit::Percent);
  EXPECT_THAT(LengthToUserUnits(moved, half, Extent::X), Optional(Near(50)));
  EXPECT_THAT(LengthToUserUnits(document.svgElement(), half, Extent::X), Optional(Near(50)));
}

}  // namespace
}  // namespace donner::svg
