#include "donner/svg/SVGSVGElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/SVGCircleElement.h"  // For a negative cast test.
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::AllOf;
using testing::Eq;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

/// Parse a complete SVG string directly so we can test the root element's parsed attributes.
SVGDocument parseSvg(std::string_view input) {
  ParseWarningSink warningSink;
  auto maybeResult = parser::SVGParser::ParseSVG(input, warningSink);
  EXPECT_THAT(maybeResult, NoParseError());
  return std::move(maybeResult).result();
}

// Helper matchers to compare SVG element attributes.
auto XEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("x", &SVGSVGElement::x, LengthIs(valueMatcher, unitMatcher));
}

auto YEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("y", &SVGSVGElement::y, LengthIs(valueMatcher, unitMatcher));
}

auto WidthEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("width", &SVGSVGElement::width,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

auto HeightEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("height", &SVGSVGElement::height,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

/// Matcher that extracts the root SVG element from a document and applies a given matcher.
MATCHER_P(SvgHas, matchers, "") {
  return testing::ExplainMatchResult(matchers, arg.svgElement(), result_listener);
}

}  // namespace

// --------------------------------------------------------------------------
// Default values (using instantiateSubtree, which sets width/height on the wrapper SVG).
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, Defaults) {
  // instantiateSubtree wraps content in <svg width="16" height="16">.
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.x(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(svg.y(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(svg.viewBox(), Eq(std::nullopt));
  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMidYMid,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, DefaultsWithMatchers) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");

  EXPECT_THAT(document,
              SvgHas(AllOf(XEq(0.0, Lengthd::Unit::None), YEq(0.0, Lengthd::Unit::None))));
}

// --------------------------------------------------------------------------
// Parsing attributes from XML.
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, ParseWidthAndHeight) {
  auto document = parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="50" />)");

  EXPECT_THAT(document, SvgHas(AllOf(XEq(0.0, Lengthd::Unit::None),  //
                                     YEq(0.0, Lengthd::Unit::None),  //
                                     WidthEq(100.0, Lengthd::Unit::None),
                                     HeightEq(50.0, Lengthd::Unit::None))));
}

TEST(SVGSVGElementTests, ParseXAndY) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" x="10" y="20" width="100" height="100" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.x(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(svg.y(), LengthIs(20.0, Lengthd::Unit::None));
}

TEST(SVGSVGElementTests, ParseAllAttributes) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" x="5" y="10" width="200" height="100" />)");

  EXPECT_THAT(document,
              SvgHas(AllOf(XEq(5.0, Lengthd::Unit::None),  //
                           YEq(10.0, Lengthd::Unit::None), WidthEq(200.0, Lengthd::Unit::None),
                           HeightEq(100.0, Lengthd::Unit::None))));
}

// --------------------------------------------------------------------------
// Casting.
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, Cast) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  EXPECT_TRUE(svg.isa<SVGSVGElement>());
  EXPECT_THAT(svg.tryCast<SVGElement>(), Ne(std::nullopt));
  EXPECT_THAT(svg.tryCast<SVGGraphicsElement>(), Ne(std::nullopt));
  EXPECT_THAT(svg.tryCast<SVGSVGElement>(), Ne(std::nullopt));
  // Ensure that an unrelated type does not match.
  EXPECT_THAT(svg.tryCast<SVGCircleElement>(), Eq(std::nullopt));
}

// --------------------------------------------------------------------------
// Setting values programmatically.
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, SetX) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.x(), LengthIs(0.0, Lengthd::Unit::None));

  svg.setX(Lengthd(25.0, Lengthd::Unit::Px));
  EXPECT_THAT(svg.x(), LengthIs(25.0, Lengthd::Unit::Px));

  svg.setX(Lengthd(50.0, Lengthd::Unit::Percent));
  EXPECT_THAT(svg.x(), LengthIs(50.0, Lengthd::Unit::Percent));
}

TEST(SVGSVGElementTests, SetY) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.y(), LengthIs(0.0, Lengthd::Unit::None));

  svg.setY(Lengthd(30.0, Lengthd::Unit::Em));
  EXPECT_THAT(svg.y(), LengthIs(30.0, Lengthd::Unit::Em));
}

TEST(SVGSVGElementTests, SetWidth) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  svg.setWidth(Lengthd(300.0, Lengthd::Unit::Px));
  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(300.0, Lengthd::Unit::Px));

  // Update width to a different value.
  svg.setWidth(Lengthd(500.0, Lengthd::Unit::Em));
  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(500.0, Lengthd::Unit::Em));
}

TEST(SVGSVGElementTests, SetHeight) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  svg.setHeight(Lengthd(150.0, Lengthd::Unit::None));
  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(150.0, Lengthd::Unit::None));

  // Update height to a different value.
  svg.setHeight(Lengthd(250.0, Lengthd::Unit::Percent));
  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(250.0, Lengthd::Unit::Percent));
}

TEST(SVGSVGElementTests, UpdateCoordinates) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" x="10" y="20" width="300" height="200" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.x(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(svg.y(), LengthIs(20.0, Lengthd::Unit::None));
  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(300.0, Lengthd::Unit::None));
  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(200.0, Lengthd::Unit::None));

  // Update all coordinates.
  svg.setX(Lengthd(15.0, Lengthd::Unit::Px));
  svg.setY(Lengthd(25.0, Lengthd::Unit::Px));
  svg.setWidth(Lengthd(400.0, Lengthd::Unit::Px));
  svg.setHeight(Lengthd(350.0, Lengthd::Unit::Px));

  EXPECT_THAT(svg.x(), LengthIs(15.0, Lengthd::Unit::Px));
  EXPECT_THAT(svg.y(), LengthIs(25.0, Lengthd::Unit::Px));
  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(400.0, Lengthd::Unit::Px));
  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(350.0, Lengthd::Unit::Px));
}

// --------------------------------------------------------------------------
// Width/height with different units.
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, WidthHeightWithPxUnits) {
  auto document =
      parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="50px" height="75px" />)");
  auto svg = document.svgElement();

  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(50.0, Lengthd::Unit::Px));

  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(75.0, Lengthd::Unit::Px));
}

TEST(SVGSVGElementTests, WidthHeightWithPercentUnits) {
  auto document =
      parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100%" height="50%" />)");
  auto svg = document.svgElement();

  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(100.0, Lengthd::Unit::Percent));

  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(50.0, Lengthd::Unit::Percent));
}

TEST(SVGSVGElementTests, WidthHeightWithEmUnits) {
  auto document =
      parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="10em" height="5em" />)");
  auto svg = document.svgElement();

  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(10.0, Lengthd::Unit::Em));

  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(5.0, Lengthd::Unit::Em));
}

TEST(SVGSVGElementTests, XYWithPxUnits) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" x="10px" y="20px" width="100" height="100" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.x(), LengthIs(10.0, Lengthd::Unit::Px));
  EXPECT_THAT(svg.y(), LengthIs(20.0, Lengthd::Unit::Px));
}

TEST(SVGSVGElementTests, XYWithPercentUnits) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" x="10%" y="20%" width="100" height="100" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.x(), LengthIs(10.0, Lengthd::Unit::Percent));
  EXPECT_THAT(svg.y(), LengthIs(20.0, Lengthd::Unit::Percent));
}

// --------------------------------------------------------------------------
// viewBox.
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, ViewBoxParsing) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="50" viewBox="0 0 100 50" />)");
  auto svg = document.svgElement();

  ASSERT_TRUE(svg.viewBox().has_value());
  const auto box = *svg.viewBox();
  EXPECT_DOUBLE_EQ(box.topLeft.x, 0.0);
  EXPECT_DOUBLE_EQ(box.topLeft.y, 0.0);
  EXPECT_DOUBLE_EQ(box.width(), 100.0);
  EXPECT_DOUBLE_EQ(box.height(), 50.0);
}

TEST(SVGSVGElementTests, ViewBoxWithOffset) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200" viewBox="10 20 300 200" />)");
  auto svg = document.svgElement();

  ASSERT_TRUE(svg.viewBox().has_value());
  const auto box = *svg.viewBox();
  EXPECT_DOUBLE_EQ(box.topLeft.x, 10.0);
  EXPECT_DOUBLE_EQ(box.topLeft.y, 20.0);
  EXPECT_DOUBLE_EQ(box.width(), 300.0);
  EXPECT_DOUBLE_EQ(box.height(), 200.0);
}

TEST(SVGSVGElementTests, ViewBoxNotSet) {
  auto document =
      parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.viewBox(), Eq(std::nullopt));
}

TEST(SVGSVGElementTests, SetViewBox) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.viewBox(), Eq(std::nullopt));

  svg.setViewBox(Box2d::FromXYWH(0, 0, 200, 100));
  ASSERT_TRUE(svg.viewBox().has_value());
  const auto box = *svg.viewBox();
  EXPECT_DOUBLE_EQ(box.topLeft.x, 0.0);
  EXPECT_DOUBLE_EQ(box.topLeft.y, 0.0);
  EXPECT_DOUBLE_EQ(box.width(), 200.0);
  EXPECT_DOUBLE_EQ(box.height(), 100.0);
}

TEST(SVGSVGElementTests, SetViewBoxConvenience) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  svg.setViewBox(5.0, 10.0, 400.0, 300.0);
  ASSERT_TRUE(svg.viewBox().has_value());
  const auto box = *svg.viewBox();
  EXPECT_DOUBLE_EQ(box.topLeft.x, 5.0);
  EXPECT_DOUBLE_EQ(box.topLeft.y, 10.0);
  EXPECT_DOUBLE_EQ(box.width(), 400.0);
  EXPECT_DOUBLE_EQ(box.height(), 300.0);
}

TEST(SVGSVGElementTests, ClearViewBox) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100" />)");
  auto svg = document.svgElement();

  ASSERT_TRUE(svg.viewBox().has_value());

  svg.setViewBox(std::nullopt);
  EXPECT_THAT(svg.viewBox(), Eq(std::nullopt));
}

// --------------------------------------------------------------------------
// preserveAspectRatio.
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, PreserveAspectRatioDefault) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMidYMid,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMidYMidMeet) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMidYMid meet" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMidYMid,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMinYMinSlice) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMinYMin slice" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMin,
                                     PreserveAspectRatio::MeetOrSlice::Slice}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioNone) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="none" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::None,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMaxYMax) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMaxYMax meet" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMaxYMax,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMinYMax) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMinYMax slice" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMax,
                                     PreserveAspectRatio::MeetOrSlice::Slice}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMaxYMid) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMaxYMid meet" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMaxYMid,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMidYMin) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMidYMin meet" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMidYMin,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMinYMid) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMinYMid slice" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMid,
                                     PreserveAspectRatio::MeetOrSlice::Slice}));
}

TEST(SVGSVGElementTests, PreserveAspectRatioXMidYMax) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" preserveAspectRatio="xMidYMax meet" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMidYMax,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

TEST(SVGSVGElementTests, SetPreserveAspectRatio) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  svg.setPreserveAspectRatio(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMin,
                                                 PreserveAspectRatio::MeetOrSlice::Slice});

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMin,
                                     PreserveAspectRatio::MeetOrSlice::Slice}));
}

TEST(SVGSVGElementTests, SetPreserveAspectRatioNone) {
  auto document = instantiateSubtree(R"(<rect width="1" height="1"/>)");
  auto svg = document.svgElement();

  svg.setPreserveAspectRatio(PreserveAspectRatio::None());

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::None,
                                     PreserveAspectRatio::MeetOrSlice::Meet}));
}

// --------------------------------------------------------------------------
// Full attribute combination.
// --------------------------------------------------------------------------

TEST(SVGSVGElementTests, FullAttributeCombination) {
  auto document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" x="5" y="10" width="800" height="600" viewBox="0 0 400 300" preserveAspectRatio="xMinYMin slice" />)");
  auto svg = document.svgElement();

  EXPECT_THAT(svg.x(), LengthIs(5.0, Lengthd::Unit::None));
  EXPECT_THAT(svg.y(), LengthIs(10.0, Lengthd::Unit::None));

  ASSERT_TRUE(svg.width().has_value());
  EXPECT_THAT(*svg.width(), LengthIs(800.0, Lengthd::Unit::None));

  ASSERT_TRUE(svg.height().has_value());
  EXPECT_THAT(*svg.height(), LengthIs(600.0, Lengthd::Unit::None));

  ASSERT_TRUE(svg.viewBox().has_value());
  const auto box = *svg.viewBox();
  EXPECT_DOUBLE_EQ(box.topLeft.x, 0.0);
  EXPECT_DOUBLE_EQ(box.topLeft.y, 0.0);
  EXPECT_DOUBLE_EQ(box.width(), 400.0);
  EXPECT_DOUBLE_EQ(box.height(), 300.0);

  EXPECT_THAT(svg.preserveAspectRatio(),
              Eq(PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMin,
                                     PreserveAspectRatio::MeetOrSlice::Slice}));
}

/// Computed geometry of a nested `svg` applies CSS `x`/`y` and the animation of the last render,
/// while ignoring CSS `width` and `height`.
TEST(SVGSVGElementTests, NestedComputedGeometry) {
  SVGDocument document = instantiateSubtree(R"(
    <svg id="n" x="1" width="10" style="x: 3px; height: 50%">
      <animate attributeName="width" from="0" to="8" dur="2s" />
    </svg>)");
  const auto nested = document.querySelector("#n")->cast<SVGSVGElement>();
  EXPECT_THAT(nested.computedX(), LengthIs(3.0, Lengthd::Unit::Px));
  EXPECT_THAT(nested.computedY(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(nested.computedWidth(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(nested.computedHeight(), Eq(std::nullopt));
  EXPECT_THAT(nested.x(), LengthIs(1.0, Lengthd::Unit::None));

  document.setTime(1);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(nested.computedWidth(),
              Optional(LengthIs(testing::DoubleNear(4.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(nested.computedX(), LengthIs(3.0, Lengthd::Unit::Px));
}

/// The outermost `svg` reports its computed size, with CSS applied.
TEST(SVGSVGElementTests, RootComputedGeometry) {
  SVGDocument document = instantiateSubtree(R"(<style>svg { width: 20px }</style>)");
  const SVGSVGElement root = document.svgElement();
  EXPECT_THAT(root.computedWidth(), Optional(LengthIs(20.0, Lengthd::Unit::Px)));
  EXPECT_THAT(root.computedHeight(), Optional(LengthIs(16.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.width(), Optional(LengthIs(16.0, Lengthd::Unit::None)));
}

/// The outermost `svg` ignores a CSS `width` or `height` without a unit, and a nested `svg`
/// ignores CSS `width` and `height` declarations completely.
TEST(SVGSVGElementTests, RootComputedSizeMatchesDocumentSize) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="50" x="1"
         style="width: 20; height: 10; x: 3px">
      <animate attributeName="height" from="50" to="70" dur="2s" />
      <svg id="n" width="100" height="50" style="width: 20; height: 10" />
    </svg>)");
  const SVGSVGElement root = document.svgElement();
  const auto nested = document.querySelector("#n")->cast<SVGSVGElement>();
  EXPECT_THAT(root.computedWidth(), Optional(LengthIs(100.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.computedHeight(), Optional(LengthIs(50.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.computedX(), LengthIs(3.0, Lengthd::Unit::Px));
  EXPECT_THAT(document.canvasSize(), Vector2Eq(100, 50));
  EXPECT_THAT(nested.computedWidth(), Optional(LengthIs(100.0, Lengthd::Unit::None)));
  EXPECT_THAT(nested.computedHeight(), Optional(LengthIs(50.0, Lengthd::Unit::None)));

  document.setTime(1);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  EXPECT_THAT(root.computedWidth(), Optional(LengthIs(100.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.computedHeight(),
              Optional(LengthIs(testing::DoubleNear(60.0, 1e-12), Lengthd::Unit::None)));
  EXPECT_THAT(document.canvasSize(), Vector2Eq(100, 60));
}

/// CSS `width: auto` and `height: auto` on the outermost `svg` reset attribute or stylesheet
/// lengths to `auto` (`std::nullopt`), matching `initial` with zero parse warnings.
TEST(SVGSVGElementTests, RootComputedGeometryCssAutoMatchesInitial) {
  ParseWarningSink warnings;
  auto inlineResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100" width="100" height="40"
         style="width: auto" />)svg",
                                                  warnings);
  ASSERT_THAT(inlineResult, NoParseError());
  SVGDocument inlineDoc = std::move(inlineResult).result();
  const SVGSVGElement inlineRoot = inlineDoc.svgElement();
  EXPECT_THAT(inlineRoot.width(), Optional(LengthIs(100.0, Lengthd::Unit::None)));
  EXPECT_THAT(inlineRoot.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(inlineRoot.computedHeight(), Optional(LengthIs(40.0, Lengthd::Unit::None)));
  EXPECT_THAT(inlineDoc.canvasSize(), Vector2Eq(80, 40));
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());

  auto sheetResult = parser::SVGParser::ParseSVG(R"svg(
    <svg id="root" xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100"
         width="100" height="40">
      <style>
        svg { width: 120px; height: 90px; }
        #root { width: AUTO; height: Auto; }
      </style>
    </svg>)svg",
                                                 warnings);
  ASSERT_THAT(sheetResult, NoParseError());
  SVGDocument sheetDoc = std::move(sheetResult).result();
  const SVGSVGElement sheetRoot = sheetDoc.svgElement();
  EXPECT_THAT(sheetRoot.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(sheetRoot.computedHeight(), Eq(std::nullopt));
  EXPECT_THAT(sheetDoc.canvasSize(), Vector2Eq(200, 100));
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
}

/// XML `width="auto"` and `height="auto"` presentation attributes remain invalid on `<svg>` and
/// preserve any previously parsed valid geometry on live `setAttribute` mutations.
TEST(SVGSVGElementTests, XmlWidthAndHeightAutoRejectedAndPreserveValidGeometry) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="auto" height="auto" />)svg", warnings);
  ASSERT_THAT(parsed, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::Each(ParseErrorIs("Invalid length or percentage")));
  EXPECT_THAT(warnings.warnings(), testing::SizeIs(2));

  SVGDocument validDoc =
      parseSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="50" height="60" />)svg");
  SVGSVGElement root = validDoc.svgElement();
  EXPECT_THAT(root.trySetPresentationAttribute("width", "auto"),
              ParseErrorIs("Invalid length or percentage"));
  root.setAttribute("height", "AUTO");
  EXPECT_THAT(root.width(), Optional(LengthIs(50.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.height(), Optional(LengthIs(60.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.computedWidth(), Optional(LengthIs(50.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.computedHeight(), Optional(LengthIs(60.0, Lengthd::Unit::None)));
}

/// Nested `svg` elements ignore CSS `width` and `height` in inline styles and stylesheet rules
/// (including `auto`, `initial`, and `!important`), while keeping CSS `x` and `y` active.
TEST(SVGSVGElementTests, NestedComputedGeometryIgnoresCssWidthAndHeight) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style>
        .sized { x: 4px; y: 5px; width: 60px !important; height: 50px !important; }
        #autoRule { width: auto; height: initial; }
      </style>
      <svg id="withAttrs" class="sized" x="1" y="2" width="20" height="10" />
      <svg id="cssOnly" class="sized" />
      <svg id="autoRule" width="10" height="12" style="width: auto; height: initial" />
    </svg>)svg");

  const auto withAttrs = document.querySelector("#withAttrs")->cast<SVGSVGElement>();
  EXPECT_THAT(withAttrs.computedX(), LengthIs(4.0, Lengthd::Unit::Px));
  EXPECT_THAT(withAttrs.computedY(), LengthIs(5.0, Lengthd::Unit::Px));
  EXPECT_THAT(withAttrs.computedWidth(), Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(withAttrs.computedHeight(), Optional(LengthIs(10.0, Lengthd::Unit::None)));

  const auto cssOnly = document.querySelector("#cssOnly")->cast<SVGSVGElement>();
  EXPECT_THAT(cssOnly.computedX(), LengthIs(4.0, Lengthd::Unit::Px));
  EXPECT_THAT(cssOnly.computedY(), LengthIs(5.0, Lengthd::Unit::Px));
  EXPECT_THAT(cssOnly.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(cssOnly.computedHeight(), Eq(std::nullopt));

  const auto autoRule = document.querySelector("#autoRule")->cast<SVGSVGElement>();
  EXPECT_THAT(autoRule.computedWidth(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(autoRule.computedHeight(), Optional(LengthIs(12.0, Lengthd::Unit::None)));
}

/// XML `width` and `height` attributes that contain `var()` still size the element.
TEST(SVGSVGElementTests, NestedComputedSizeUsesXmlVariableAttributes) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <svg id="target" x="var(--x)" y="var(--y)" width="var(--w)" height="var(--h)"
           style="--x: 3; --y: 4; --w: 20; --h: 10" />
    </svg>)svg");
  const auto element = document.querySelector("#target")->cast<SVGSVGElement>();
  EXPECT_THAT(element.computedX(), LengthIs(3.0, Lengthd::Unit::None));
  EXPECT_THAT(element.computedY(), LengthIs(4.0, Lengthd::Unit::None));
  EXPECT_THAT(element.computedWidth(), Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
}

/// Ignored CSS sizing does not replace an XML `var()` attribute, including after attribute edits.
TEST(SVGSVGElementTests, NestedIgnoredCssSizingKeepsXmlVariableAttributes) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style>#target { x: 7px; height: 50px !important; }</style>
      <svg id="target" x="var(--x)" y="var(--y)" width="var(--w)" height="var(--h)"
           style="--x: 3; --y: 4; --w: 20; --h: 10; width: 60px !important" />
    </svg>)svg");
  auto element = document.querySelector("#target")->cast<SVGSVGElement>();
  EXPECT_THAT(element.computedX(), LengthIs(7.0, Lengthd::Unit::Px));
  EXPECT_THAT(element.computedWidth(), Optional(LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(10.0, Lengthd::Unit::None)));

  element.setAttribute("width", "var(--h)");
  element.setAttribute("height", "30");
  EXPECT_THAT(element.computedWidth(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(30.0, Lengthd::Unit::None)));

  element.removeAttribute("width");
  element.removeAttribute("height");
  EXPECT_THAT(element.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(element.computedHeight(), Eq(std::nullopt));
}

/// Adding an inline style after layout overrides only the XML `var()` attributes that CSS may set,
/// and removing it reveals them again.
TEST(SVGSVGElementTests, NestedInlineStyleEditHidesAndRevealsXmlVariableAttributes) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="--x: 3; --w: 20; --h: 10">
      <svg id="target" x="var(--x)" width="var(--w)" height="var(--h)"><rect/></svg>
    </svg>)svg");
  auto element = document.querySelector("#target")->cast<SVGSVGElement>();
  const auto layoutBounds = [&] {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
    return element.entityHandle().get<components::ComputedSizedElementComponent>().bounds;
  };
  EXPECT_THAT(layoutBounds(), BoxEq(Vector2d(3, 0), Vector2d(23, 10)));

  element.setAttribute("style", "x: 7px; width: 60px !important; height: auto");
  EXPECT_THAT(layoutBounds(), BoxEq(Vector2d(7, 0), Vector2d(27, 10)));

  element.removeAttribute("style");
  EXPECT_THAT(layoutBounds(), BoxEq(Vector2d(3, 0), Vector2d(23, 10)));
}

/// A nested `svg` inside a referenced `g` resolves its XML `var()` attributes in each tree with the
/// custom properties inherited there.
TEST(SVGSVGElementTests, NestedXmlVariableAttributesResolvePerUseInstance) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style>#target { width: 60px !important; }</style>
      <g style="--w: 20">
        <g id="group"><svg id="target" width="var(--w)" height="10"><rect/></svg></g>
      </g>
      <use href="#group" style="--w: 40"/>
    </svg>)svg");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);

  const EntityHandle target = document.querySelector("#target")->entityHandle();
  EXPECT_THAT(target.get<components::ComputedSizedElementComponent>().bounds,
              BoxEq(Vector2d(0, 0), Vector2d(20, 10)));

  std::vector<Box2d> instanceBounds;
  for (const auto [entity, shadow, sized] :
       document.registry()
           .view<components::ShadowEntityComponent, components::ComputedSizedElementComponent>()
           .each()) {
    if (shadow.lightEntity == target.entity()) {
      instanceBounds.push_back(sized.bounds);
    }
  }
  EXPECT_THAT(instanceBounds, testing::ElementsAre(BoxEq(Vector2d(0, 0), Vector2d(40, 10))));
}

/// A cyclic custom property makes an XML `var()` attribute invalid, so it takes its fallback or its
/// initial value instead of the CSS size that does not apply.
TEST(SVGSVGElementTests, NestedCyclicXmlVariableAttributeUsesFallbackOrInitial) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <svg id="target" width="var(--a)" height="var(--a, 30)"
           style="--a: var(--b); --b: var(--a); width: 60px; height: 50px" />
    </svg>)svg");
  const auto element = document.querySelector("#target")->cast<SVGSVGElement>();
  EXPECT_THAT(element.computedWidth(), Eq(std::nullopt));
  EXPECT_THAT(element.computedHeight(), Optional(LengthIs(30.0, Lengthd::Unit::None)));
}

}  // namespace donner::svg
