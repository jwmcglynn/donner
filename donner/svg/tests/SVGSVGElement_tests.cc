#include "donner/svg/SVGSVGElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGCircleElement.h"  // For a negative cast test.
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::AllOf;
using testing::ElementsAre;
using testing::Eq;
using testing::IsEmpty;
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

/// XML `width="auto"` and `height="auto"` presentation attributes remain invalid on `<svg>`, and
/// live `setAttribute` mutations apply the initial value for them.
TEST(SVGSVGElementTests, XmlWidthAndHeightAutoRejectedAndApplyInitialValue) {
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
  EXPECT_THAT(root.height(), Eq(std::nullopt));
  EXPECT_THAT(root.computedWidth(), Optional(LengthIs(50.0, Lengthd::Unit::None)));
  EXPECT_THAT(root.computedHeight(), Eq(std::nullopt));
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

// --------------------------------------------------------------------------
// Rectangle queries.
// --------------------------------------------------------------------------

namespace {

/// Ids of a query result, in result order.
std::vector<std::string> Ids(const std::vector<SVGGraphicsElement>& elements) {
  std::vector<std::string> ids;
  for (const SVGGraphicsElement& element : elements) {
    ids.emplace_back(element.id());
  }
  return ids;
}

/// The element matching \p selector. If there is none, fails the test and returns the root element.
SVGElement Find(SVGDocument& document, std::string_view selector) {
  if (std::optional<SVGElement> element = document.querySelector(selector)) {
    return *element;
  }
  ADD_FAILURE() << "No element matches " << selector;
  return document.svgElement();
}

Box2d Rect(double x, double y, double width, double height) {
  return Box2d::FromXYWH(x, y, width, height);
}

}  // namespace

/// A shape matches when the rectangle meets its painted area, including when the rectangle lies
/// wholly inside it, and not when it meets only its bounding box. Results are in document order.
TEST(SVGSVGElementTests, IntersectionListTestsPaintedArea) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="300" height="300">
      <rect id="e0" x="110" y="100" width="100" height="100" fill="red" />
      <rect id="e1" x="160" y="130" width="40" height="40" fill="green" />
      <path id="e2" stroke="blue" fill="none" stroke-width="2" d="M100 200 120 110 220 100" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(160, 130, 40, 40))), ElementsAre("e0", "e1"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(115, 105, 10, 10))), ElementsAre("e0", "e2"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(10, 10, 20, 20))), IsEmpty());
}

/// Enclosure needs the whole painted area, stroke included, inside the rectangle.
TEST(SVGSVGElementTests, EnclosureListIncludesStroke) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="filled" x="20" y="20" width="20" height="20" />
      <rect id="stroked" x="20" y="20" width="20" height="20" stroke="red" stroke-width="4" />
      <circle id="circle" cx="70" cy="70" r="10" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(20, 20, 20, 20))), ElementsAre("filled"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(18, 18, 24, 24))), ElementsAre("filled", "stroked"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(60, 60, 20, 20))), ElementsAre("circle"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(61, 60, 20, 20))), IsEmpty());
}

/// A container passes only when every graphics element inside it does, and has at least one.
TEST(SVGSVGElementTests, CheckMethodsNeedEveryGraphicsElement) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g id="outer">
        <g id="top">
          <rect id="topLeft" width="50" height="50" />
          <rect x="50" width="50" height="50" />
        </g>
        <g transform="translate(0, 50)">
          <rect width="50" height="50" />
          <rect x="50" width="50" height="50" />
        </g>
      </g>
      <g id="empty" />
      <g id="partlyHidden">
        <rect width="10" height="10" />
        <rect width="10" height="10" display="none" />
      </g>
    </svg>)svg");
  const SVGSVGElement svg = document.svgElement();
  const SVGElement topLeft = Find(document, "#topLeft");
  const SVGElement top = Find(document, "#top");
  const SVGElement outer = Find(document, "#outer");

  EXPECT_TRUE(svg.checkIntersection(topLeft, Rect(10, 10, 10, 10)));
  EXPECT_FALSE(svg.checkIntersection(topLeft, Rect(60, 10, 10, 10)));
  EXPECT_TRUE(svg.checkIntersection(top, Rect(10, 10, 80, 10)));
  EXPECT_FALSE(svg.checkIntersection(top, Rect(60, 10, 10, 10)));
  EXPECT_FALSE(svg.checkIntersection(outer, Rect(10, 10, 80, 10)));
  EXPECT_TRUE(svg.checkIntersection(outer, Rect(10, 10, 80, 80)));

  EXPECT_TRUE(svg.checkEnclosure(topLeft, Rect(0, 0, 50, 50)));
  EXPECT_FALSE(svg.checkEnclosure(top, Rect(0, 0, 50, 50)));
  EXPECT_TRUE(svg.checkEnclosure(top, Rect(0, 0, 100, 50)));

  EXPECT_FALSE(svg.checkIntersection(Find(document, "#empty"), Rect(0, 0, 100, 100)));
  EXPECT_FALSE(svg.checkIntersection(Find(document, "#partlyHidden"), Rect(0, 0, 100, 100)));
}

/// The rectangle is outside the outermost `viewBox`: in viewport pixels, not in user units.
TEST(SVGSVGElementTests, RectangleQueriesAreOutsideTheViewBox) {
  // User unit (x, y) is at pixel (2 * (x - 100), 2 * (y - 50)).
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="100 50 100 100">
      <rect id="r" x="110" y="60" width="10" height="10" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();
  const SVGElement rect = Find(document, "#r");

  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(20, 20, 20, 20))), ElementsAre("r"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(38, 38, 5, 5))), ElementsAre("r"));
  EXPECT_TRUE(svg.checkEnclosure(rect, Rect(20, 20, 20, 20)));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(110, 60, 10, 10))), IsEmpty())
      << "The rectangle is not in the units of the viewBox";
}

/// Rectangle queries find the caps of a closed subpath of one point.
TEST(SVGSVGElementTests, RectangleQueriesFindCapsOfClosedPoint) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" stroke="black"
         stroke-width="60">
      <path id="square" d="M100 100Z" stroke-linecap="square" />
      <path id="round" d="M100 100Z" stroke-linecap="round" />
      <path id="butt" d="M100 100Z" />
      <path id="open" d="M100 100" stroke-linecap="square" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(128, 99, 1, 1))), ElementsAre("square", "round"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(128, 128, 1, 1))), ElementsAre("square"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(131, 99, 1, 1))), IsEmpty());
}

/// On a nested `svg` the rectangle is in the parent's user space, so ancestor transforms do not
/// apply to it, while the nested element's own position and `viewBox` apply to its content.
TEST(SVGSVGElementTests, RectangleQueriesOnNestedRotatedSvg) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <rect id="outside" x="40" y="40" width="100" height="100" />
      <g transform="translate(100 100) rotate(45)">
        <svg id="nested" x="10" y="20" width="40" height="40" viewBox="0 0 20 20">
          <rect id="r" x="5" y="5" width="10" height="10" />
        </svg>
      </g>
    </svg>)svg");
  const SVGSVGElement nested = Find(document, "#nested").cast<SVGSVGElement>();

  // The content is at (20, 30) to (40, 50) in the user space of the rotated group.
  EXPECT_THAT(Ids(nested.getEnclosureList(Rect(20, 30, 20, 20))), ElementsAre("r"));
  EXPECT_THAT(Ids(nested.getEnclosureList(Rect(21, 30, 20, 20))), IsEmpty());
  EXPECT_THAT(Ids(nested.getIntersectionList(Rect(39, 49, 5, 5))), ElementsAre("r"));
  EXPECT_THAT(Ids(nested.getIntersectionList(Rect(41, 51, 5, 5))), IsEmpty());
}

/// The position, `viewBox` and `transform` of a nested `svg` all apply to its content, not to the
/// rectangle.
TEST(SVGSVGElementTests, RectangleQueriesOnTransformedNestedSvg) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <svg id="nested" x="10" y="20" width="40" height="40" viewBox="0 0 20 20" transform="scale(2)">
        <rect id="r" x="5" y="5" width="10" height="10" />
      </svg>
    </svg>)svg");
  const SVGSVGElement nested = Find(document, "#nested").cast<SVGSVGElement>();
  const SVGElement rect = Find(document, "#r");

  // The position and `viewBox` put the content at (20, 30) to (40, 50), and `transform` doubles it.
  EXPECT_THAT(Ids(nested.getEnclosureList(Rect(40, 60, 40, 40))), ElementsAre("r"));
  EXPECT_TRUE(nested.checkEnclosure(rect, Rect(40, 60, 40, 40)));
  EXPECT_THAT(Ids(nested.getEnclosureList(Rect(41, 60, 40, 40))), IsEmpty());
  EXPECT_THAT(Ids(nested.getIntersectionList(Rect(36, 56, 3, 3))), IsEmpty());
}

/// The `transform` of the outermost `svg` moves its content and the space of the rectangle alike.
TEST(SVGSVGElementTests, RectangleQueriesIgnoreRootTransform) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 100 100"
         transform="translate(60 0)">
      <rect id="r" x="10" y="10" width="10" height="10" />
    </svg>)svg");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(20, 20, 20, 20))), ElementsAre("r"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(80, 20, 20, 20))), IsEmpty());
}

/// Nested `svg` content is found, the `svg` elements themselves are not, and elements outside the
/// queried `svg` are not.
TEST(SVGSVGElementTests, IntersectionListSearchesOnlyDescendants) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="r1" width="100" height="100" />
      <svg id="queried">
        <rect id="r2" width="100" height="100" />
        <svg id="inner"><rect id="r3" width="100" height="100" /></svg>
      </svg>
    </svg>)");
  const SVGSVGElement queried = Find(document, "#queried").cast<SVGSVGElement>();

  EXPECT_THAT(Ids(queried.getIntersectionList(Rect(0, 0, 100, 100))), ElementsAre("r2", "r3"));
  EXPECT_FALSE(queried.checkIntersection(Find(document, "#r1"), Rect(0, 0, 100, 100)));
  EXPECT_FALSE(queried.checkIntersection(document.svgElement(), Rect(0, 0, 100, 100)))
      << "r1 is inside the outer svg but not below the queried one";
  EXPECT_TRUE(queried.checkIntersection(queried, Rect(0, 0, 100, 100)));
}

/// A `use` is returned itself, once, when any of its content matches.
TEST(SVGSVGElementTests, RectangleQueriesReturnUseOnce) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         width="200" height="100">
      <defs>
        <g id="pair">
          <circle cx="0" cy="0" r="20" />
          <circle cx="60" cy="0" r="20" />
        </g>
      </defs>
      <use id="first" href="#pair" x="50" y="50" />
      <use id="nested" href="#first" y="200" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();
  const SVGElement first = Find(document, "#first");

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 0, 200, 100))), ElementsAre("first"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(50, 60, 1, 1))), ElementsAre("first"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(80, 50, 1, 1))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(50, 260, 1, 1))), ElementsAre("nested"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(30, 30, 40, 40))), ElementsAre("first"))
      << "One enclosed circle is enough";
  EXPECT_TRUE(svg.checkIntersection(first, Rect(50, 60, 1, 1)));
}

/// `pointer-events`, `visibility` and paint decide which area is tested.
TEST(SVGSVGElementTests, RectangleQueriesFollowPointerEvents) {
  struct Case {
    std::string_view pointerEvents;
    bool painted;
    bool hidden;
    bool fillHit;
    bool strokeHit;
  };
  const Case kCases[] = {
      {"auto", true, false, true, true},
      {"auto", false, false, false, false},
      {"auto", true, true, false, false},
      {"none", true, false, false, false},
      {"visiblePainted", true, false, true, true},
      {"visibleFill", false, false, true, false},
      {"visibleStroke", false, false, false, true},
      {"visible", false, false, true, true},
      {"visible", false, true, false, false},
      {"painted", true, true, true, true},
      {"painted", false, true, false, false},
      {"fill", false, true, true, false},
      {"stroke", false, true, false, true},
      {"all", false, true, true, true},
  };
  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testing::Message() << testCase.pointerEvents << " painted=" << testCase.painted
                                    << " hidden=" << testCase.hidden);
    const std::string paint = testCase.painted ? "red" : "none";
    SVGDocument document = parseSvg(
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><rect id="r" x="20" y="20" width="40" height="40" stroke-width="10" fill=")" +
        paint + R"(" stroke=")" + paint + R"(" visibility=")" +
        (testCase.hidden ? "hidden" : "visible") + R"(" pointer-events=")" +
        std::string(testCase.pointerEvents) + R"(" /></svg>)");
    const SVGSVGElement svg = document.svgElement();
    const SVGElement rect = Find(document, "#r");

    EXPECT_EQ(svg.checkIntersection(rect, Rect(30, 30, 5, 5)), testCase.fillHit) << "fill";
    EXPECT_EQ(svg.checkIntersection(rect, Rect(16, 16, 2, 2)), testCase.strokeHit) << "stroke";
    EXPECT_EQ(svg.checkEnclosure(rect, Rect(20, 20, 40, 40)),
              testCase.fillHit && !testCase.strokeHit);
    EXPECT_EQ(svg.checkEnclosure(rect, Rect(15, 15, 50, 50)),
              testCase.fillHit || testCase.strokeHit);
  }
}

/// `pointer-events: bounding-box` tests the whole box, including where the shape paints nothing.
TEST(SVGSVGElementTests, RectangleQueriesTestBoundingBox) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <path id="painted" d="M 0 0 H 60 L 0 60 Z" />
      <path id="box" d="M 0 0 H 60 L 0 60 Z" pointer-events="bounding-box" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(50, 50, 5, 5))), ElementsAre("box"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(5, 5, 5, 5))), ElementsAre("painted", "box"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 60, 60))), ElementsAre("painted", "box"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 59, 60))), IsEmpty());
}

/// A `use` is tested by the graphics elements in its content, not by the bounds of the groups
/// there.
TEST(SVGSVGElementTests, RectangleQueriesIgnoreGroupBoundsInUse) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs>
        <g id="pair">
          <rect x="50" y="50" width="10" height="10" />
          <rect x="80" y="50" width="10" height="10" />
        </g>
      </defs>
      <use id="use" href="#pair" pointer-events="bounding-box" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(52, 52, 2, 2))), ElementsAre("use"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(68, 53, 2, 2))), IsEmpty()) << "Between the shapes";
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(-1, -1, 2, 2))), IsEmpty()) << "At the origin";
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(-1, -1, 2, 2))), IsEmpty());
}

/// Content that does not render never matches. Content of `a` and of the rendered `switch` branch
/// does.
TEST(SVGSVGElementTests, RectangleQueriesFindOnlyRenderedContent) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="inDefs" width="10" height="10" /></defs>
      <symbol><rect id="inSymbol" width="10" height="10" /></symbol>
      <clipPath><rect id="inClip" width="10" height="10" /></clipPath>
      <g display="none"><rect id="notDisplayed" width="10" height="10" pointer-events="all" /></g>
      <rect id="failing" width="10" height="10" requiredExtensions="urn:none" />
      <a id="link" href="#x"><rect id="inLink" width="10" height="10" /></a>
      <switch>
        <rect id="failingBranch" width="10" height="10" requiredExtensions="urn:none" />
        <rect id="chosenBranch" width="10" height="10" />
        <rect id="laterBranch" width="10" height="10" />
      </switch>
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 0, 100, 100))),
              ElementsAre("inLink", "chosenBranch"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 100, 100))),
              ElementsAre("inLink", "chosenBranch"));
  EXPECT_TRUE(svg.checkIntersection(Find(document, "#link"), Rect(0, 0, 5, 5)));
  EXPECT_FALSE(svg.checkIntersection(Find(document, "#inDefs"), Rect(0, 0, 5, 5)));
}

/// A zero-size `viewBox` disables rendering of its element, so the content never matches.
TEST(SVGSVGElementTests, RectangleQueriesSkipContentUnderZeroSizeViewBox) {
  const auto expectMatches = [](std::string_view viewBox, const auto& matcher) {
    SCOPED_TRACE(viewBox);
    SVGDocument document = parseSvg(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
                <symbol id="s" viewBox=")svg" +
        std::string(viewBox) +
        R"svg("><rect width="10" height="10"/></symbol>
                <rect id="plain" width="10" height="10"/>
                <svg x="50" width="40" height="40" viewBox=")svg" +
        std::string(viewBox) +
        R"svg("><rect id="inner" width="10" height="10"/></svg>
                <use id="use" href="#s" y="50" width="40" height="40"/></svg>)svg");
    const SVGSVGElement svg = document.svgElement();
    EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 0, 100, 100))), matcher);
    EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 100, 100))), matcher);
  };
  expectMatches("0 0 10 10", ElementsAre("plain", "inner", "use"));
  expectMatches("0 0 0 10", ElementsAre("plain"));
  expectMatches("0 0 10 0", ElementsAre("plain"));
}

/// Definitions and unchosen `switch` branches do not keep a container from matching.
TEST(SVGSVGElementTests, CheckMethodsSkipDefinitionsAndUnchosenBranches) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="template" width="10" height="10" /></defs>
      <clipPath><rect width="10" height="10" /></clipPath>
      <use href="#template" />
      <switch id="switch">
        <rect x="50" width="10" height="10" requiredExtensions="urn:none" />
        <g><rect width="10" height="10" /></g>
        <rect x="50" width="10" height="10" />
      </switch>
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_TRUE(svg.checkIntersection(svg, Rect(0, 0, 5, 5)));
  EXPECT_TRUE(svg.checkEnclosure(svg, Rect(0, 0, 10, 10)));
  EXPECT_TRUE(svg.checkIntersection(Find(document, "#switch"), Rect(0, 0, 5, 5)));
  EXPECT_FALSE(svg.checkIntersection(Find(document, "#switch"), Rect(50, 0, 5, 5)));
  EXPECT_FALSE(svg.checkIntersection(Find(document, "defs"), Rect(0, 0, 5, 5)));

  // A hidden branch still counts when the `switch` chose it.
  Find(document, "#switch").setAttribute("display", "none");
  EXPECT_FALSE(svg.checkIntersection(svg, Rect(0, 0, 5, 5)));
}

/// A reference element keeps only the elements that have it as an ancestor.
TEST(SVGSVGElementTests, RectangleQueriesFilterByReferenceElement) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="before" width="10" height="10" />
      <g id="group"><svg id="nested"><rect id="inside" width="10" height="10" /></svg></g>
    </svg>)");
  SVGDocument otherDocument = parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" />)");
  const SVGSVGElement svg = document.svgElement();
  const SVGSVGElement nested = Find(document, "#nested").cast<SVGSVGElement>();
  const Box2d all = Rect(0, 0, 100, 100);

  EXPECT_THAT(Ids(svg.getIntersectionList(all, svg)), ElementsAre("before", "inside"));
  EXPECT_THAT(Ids(svg.getIntersectionList(all, Find(document, "#group"))), ElementsAre("inside"));
  EXPECT_THAT(Ids(svg.getEnclosureList(all, Find(document, "#group"))), ElementsAre("inside"));
  EXPECT_THAT(Ids(svg.getIntersectionList(all, Find(document, "#before"))), IsEmpty())
      << "An element is not its own ancestor";
  EXPECT_THAT(Ids(nested.getIntersectionList(all, svg)), ElementsAre("inside"));
  EXPECT_THAT(Ids(svg.getIntersectionList(all, otherDocument.svgElement())), IsEmpty());
  EXPECT_FALSE(svg.checkIntersection(otherDocument.svgElement(), all));
}

/// A rectangle wholly inside a fill matches the DOM query, but not the editor's marquee query on
/// the same `use`, which must not select a background that surrounds the marquee.
TEST(SVGSVGElementTests, IntersectionListDiffersFromMarqueeInsideAFill) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="background" width="100" height="100" /></defs>
      <use id="use" href="#background" />
    </svg>)");
  const SVGUseElement use = Find(document, "#use").cast<SVGUseElement>();
  const Box2d inside = Rect(40, 40, 10, 10);

  EXPECT_THAT(Ids(document.svgElement().getIntersectionList(inside)), ElementsAre("use"));
  EXPECT_FALSE(use.intersectsWorldRect(inside));
  EXPECT_TRUE(use.intersectsWorldRect(Rect(95, 95, 10, 10)));
}

/// Zero-size rectangles act as points and lines; negative and non-finite ones match nothing.
TEST(SVGSVGElementTests, RectangleQueriesWithDegenerateRectangles) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="r" x="20" y="20" width="20" height="20" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double infinity = std::numeric_limits<double>::infinity();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(30, 30, 0, 0))), ElementsAre("r"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(50, 50, 0, 0))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 30, 100, 0))), ElementsAre("r"))
      << "A horizontal line across the shape";
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(30, 30, 0, 0))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(40, 40, -20, -20))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(nan, 0, 100, 100))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 0, infinity, 100))), IsEmpty());
}

/// The fill of a shape without area is not sensitive, so an unstroked line never matches.
TEST(SVGSVGElementTests, RectangleQueriesIgnoreFillWithoutArea) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <line id="unstroked" x1="10" y1="10" x2="50" y2="30" />
      <line id="stroked" x1="10" y1="10" x2="50" y2="30" stroke="red" />
      <path id="twoLines" d="M 10 10 H 50 M 10 30 H 50" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 0, 100, 100))), ElementsAre("stroked"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 100, 100))), ElementsAre("stroked"));
}

/// A line has no area with decimal coordinates either, where rounding can put its middle on one
/// side.
TEST(SVGSVGElementTests, RectangleQueriesIgnoreFillOfDecimalLines) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <line id="a" x1="87.9" y1="9.7" x2="13.6" y2="21.7" />
      <line id="b" x1="29.4" y1="76.9" x2="87.3" y2="4.4" />
      <line id="c" x1="31.3" y1="42.3" x2="72.9" y2="8.6" />
      <line id="d" x1="19.3" y1="53" x2="3.7" y2="50" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 0, 100, 100))), IsEmpty());
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 100, 100))), IsEmpty());
}

/// A subpath without area is not part of the fill, even next to one with an area.
TEST(SVGSVGElementTests, RectangleQueriesIgnoreSubpathsWithoutArea) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <path id="squareAndLine" d="M 0 0 H 10 V 10 H 0 Z M 50 50 H 60" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(45, 45, 10, 10))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(5, 5, 50, 50))), ElementsAre("squareAndLine"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 10, 10))), ElementsAre("squareAndLine"));
}

/// Contours that cancel under the fill rule paint nothing, so they are not part of the fill.
TEST(SVGSVGElementTests, RectangleQueriesIgnoreCanceledContours) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <path id="evenOdd" fill-rule="evenodd" d="M 10 10 h 10 v 10 h -10 Z
          M 100 100 h 10 v 10 h -10 Z M 100 100 h 10 v 10 h -10 Z" />
      <path id="nonZero" d="M 10 10 h 10 v 10 h -10 Z
          M 100 100 h 10 v 10 h -10 Z M 100 100 v 10 h 10 v -10 Z" />
      <path id="curved" fill-rule="evenodd" d="M 10 10 h 10 v 10 h -10 Z
          M 100 100 c 0 20 20 20 20 0 Z M 100 100 c 0 20 20 20 20 0 Z" />
      <path id="spike" d="M 10 10 H 110 H 20 V 20 H 10 Z" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();
  const auto all = ElementsAre("evenOdd", "nonZero", "curved", "spike");

  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(10, 10, 10, 10))), all);
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(11, 10, 10, 10))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(5, 5, 10, 10))), all);
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(90, 5, 40, 120))), IsEmpty());
}

/// A path that cancels completely has no fill to match, but its stroke still counts.
TEST(SVGSVGElementTests, RectangleQueriesIgnoreFullyCanceledFill) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" fill-rule="evenodd">
      <path id="unstroked" d="M 10 10 h 10 v 10 h -10 Z M 10 10 h 10 v 10 h -10 Z" />
      <path id="stroked" d="M 10 10 h 10 v 10 h -10 Z M 10 10 h 10 v 10 h -10 Z" stroke="red"
            stroke-width="2" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 200, 200))), ElementsAre("stroked"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(10, 10, 10, 10))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(0, 0, 200, 200))), ElementsAre("stroked"));
}

/// Contours that cancel only where they overlap still paint the rest.
TEST(SVGSVGElementTests, RectangleQueriesTestPartlyCanceledFill) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <path id="halves" fill-rule="evenodd"
            d="M 0 0 H 100 V 100 H 0 Z M 50 0 H 100 V 100 H 50 Z" />
      <path id="ring" fill-rule="evenodd"
            d="M 0 0 H 100 V 100 H 0 Z M 10 10 H 90 V 90 H 10 Z" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 50, 100))), ElementsAre("halves"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 49, 100))), IsEmpty());
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 100, 100))), ElementsAre("halves", "ring"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(60, 40, 10, 10))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(20, 40, 10, 10))), ElementsAre("halves"));
}

/// Beyond the documented path size, canceled contours count again. Ordinary contours of that size
/// are not affected.
TEST(SVGSVGElementTests, RectangleQueriesOnLongPaths) {
  const auto documentWithPath = [](const std::string& d) {
    return parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="1000" height="200">)"
                    R"(<path id="p" fill-rule="evenodd" d=")" +
                    d + R"(" /></svg>)");
  };
  const auto squareAndCanceledSquares = [](int count) {
    std::string d = "M 10 10 h 10 v 10 h -10 Z";
    for (int i = 0; i < count; ++i) {
      const std::string square = "M " + std::to_string(100 + i * 4) + " 100 h 2 v 2 h -2 Z";
      d += square + square;
    }
    return d;
  };
  const Box2d square = Rect(10, 10, 10, 10);

  SVGDocument within = documentWithPath(squareAndCanceledSquares(100));
  EXPECT_THAT(Ids(within.svgElement().getEnclosureList(square)), ElementsAre("p"));
  SVGDocument beyond = documentWithPath(squareAndCanceledSquares(120));
  EXPECT_THAT(Ids(beyond.svgElement().getEnclosureList(square)), IsEmpty());

  // A comb of 1000 teeth, 4000 lines in all, between y = 10 and y = 30.
  std::string d = "M 0 30 V 20";
  for (int i = 0; i < 1000; ++i) {
    d += " h 0.25 V 10 h 0.25 V 20";
  }
  SVGDocument comb = documentWithPath(d + " V 30 Z");
  const SVGSVGElement svg = comb.svgElement();
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 10, 500, 20))), ElementsAre("p"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 11, 500, 20))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(100, 5, 50, 10))), ElementsAre("p"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(100, 32, 50, 10))), IsEmpty());
}

/// A rectangle in a gap between many long diagonal bars does not match, although the bounds of all
/// bars overlap it.
TEST(SVGSVGElementTests, IntersectionListTestsGapsOfHatchPattern) {
  std::string d;
  for (int i = 0; i < 350; ++i) {
    d += "M " + std::to_string(2 * i) + " 0 h 1 l 700 700 h -1 Z ";
  }
  SVGDocument document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="1500" height="800"><path id="p" d=")" + d +
      R"(" /></svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(701.4, 350, 0.1, 0.1))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(700.4, 350, 0.1, 0.1))), ElementsAre("p"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(701.4, 350, 1, 0.1))), ElementsAre("p"));
}

/// The far parts of a very long path do not hide a part that only crosses the rectangle.
TEST(SVGSVGElementTests, IntersectionListFindsCrossingPartOfLongPath) {
  // A bar from x = 500 to 1000 and y = 28 to 30, connected to a comb of 4000 lines on the left.
  std::string d = "M 0 0 V 10";
  for (int i = 0; i < 1000; ++i) {
    d += " h 0.1 v 5 h 0.1 v -5";
  }
  d += " H 500 V 28 H 1000 V 30 H 490 V 0 Z";
  SVGDocument document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="1000" height="200"><path id="p" d=")" + d +
      R"(" /></svg>)");
  const SVGSVGElement svg = document.svgElement();

  for (const double y : {19.0, 20.0, 24.0, 28.5}) {
    EXPECT_THAT(Ids(svg.getIntersectionList(Rect(700, y, 10, 10))), ElementsAre("p")) << y;
  }
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(700, 15, 10, 10))), IsEmpty());
}

/// A curve with a cusp at its midpoint, where it has no direction, is part of the fill.
TEST(SVGSVGElementTests, RectangleQueriesIncludeCurveWithCusp) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <path id="cusp" d="M 0 0 C 100 100 0 100 100 0 Z" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(-1, -1, 102, 12))), IsEmpty());
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(-1, -1, 102, 77))), ElementsAre("cusp"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(48, 72, 4, 4))), ElementsAre("cusp"));
}

/// A shape that only touches the rectangle intersects it.
TEST(SVGSVGElementTests, IntersectionListFindsTouchingShapes) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="r" x="20" y="20" width="20" height="20" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  for (const Box2d& rect : {Rect(40, 25, 10, 5), Rect(10, 25, 10, 5), Rect(25, 10, 5, 10),
                            Rect(25, 40, 5, 10), Rect(40, 30, 0, 0), Rect(20, 30, 0, 0)}) {
    EXPECT_THAT(Ids(svg.getIntersectionList(rect)), ElementsAre("r")) << rect;
  }
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(40.05, 25, 10, 5))), IsEmpty());
}

/// Strokes that reach far outside the geometry still match: a miter tip, a scaled stroke and a
/// non-scaling stroke.
TEST(SVGSVGElementTests, IntersectionListFindsFarReachingStrokes) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
      <path id="miter" d="M 50 200 L 60 100 L 70 200" fill="none" stroke="red"
            stroke-width="10" stroke-miterlimit="20" />
      <path id="scaled" d="M 20 0 V 10" transform="scale(10)" stroke="red" stroke-width="4" />
      <path id="nonScaling" d="M 3000 0 V 1000" transform="scale(0.1)" stroke="red"
            stroke-width="40" vector-effect="non-scaling-stroke" />
    </svg>)svg");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(59, 60, 2, 2))), ElementsAre("miter"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(217, 50, 2, 2))), ElementsAre("scaled"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(317, 50, 2, 2))), ElementsAre("nonScaling"));
}

/// A miter that is just within its limit is the furthest a join can reach. Both the DOM queries and
/// the editor marquee find its tip through a `use`, and neither finds one that is just beyond it.
TEST(SVGSVGElementTests, RectangleQueriesFindMiterTipAtTheLimit) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="500" height="800" fill="none" stroke="red"
         stroke-width="100">
      <defs>
        <path id="within" d="M 100 100 L 200 200 L 100 300" stroke-miterlimit="1.4143" />
        <path id="beyond" d="M 100 500 L 200 600 L 100 700" stroke-miterlimit="1.4142" />
      </defs>
      <use id="useWithin" href="#within" />
      <use id="useBeyond" href="#beyond" />
    </svg>)svg");
  const SVGSVGElement svg = document.svgElement();
  const SVGUseElement within = Find(document, "#useWithin").cast<SVGUseElement>();
  const SVGUseElement beyond = Find(document, "#useBeyond").cast<SVGUseElement>();

  // The corner is a right angle, so its tip is at x = 200 + 50 * sqrt(2), about 270.7.
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(269, 199, 1, 2))), ElementsAre("useWithin"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(272, 199, 1, 2))), IsEmpty());
  EXPECT_TRUE(within.intersectsWorldRect(Rect(269, 190, 20, 20)));
  EXPECT_FALSE(within.intersectsWorldRect(Rect(272, 190, 20, 20)));

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(269, 599, 1, 2))), IsEmpty());
  EXPECT_FALSE(beyond.intersectsWorldRect(Rect(269, 590, 20, 20)));
}

/// Square caps, percentage widths, skewed strokes and non-scaling strokes under uneven scaling are
/// found where they paint.
TEST(SVGSVGElementTests, IntersectionListFindsStylizedStrokes) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="400" stroke="red" fill="none">
      <path id="squareCap" d="M 50 50 L 60 60" stroke-width="20" stroke-linecap="square" />
      <path id="percentage" d="M 0 200 H 100" stroke-width="10%" />
      <path id="skewed" d="M 210 0 V 10" stroke-width="4" transform="skewX(45)" />
      <path id="hostSpace" d="M 10 300 H 20" stroke-width="20" transform="scale(4 1)"
            vector-effect="non-scaling-stroke" />
    </svg>)svg");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(73, 59.5, 0.5, 0.5))), ElementsAre("squareCap"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(50, 218, 1, 1))), ElementsAre("percentage"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(216.6, 4.9, 0.2, 0.2))), ElementsAre("skewed"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(60, 308, 1, 1))), ElementsAre("hostSpace"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(60, 312, 1, 1))), IsEmpty());
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(40, 290, 40, 20))), ElementsAre("hostSpace"));
}

/// Inside tests stay precise in the units of the rectangle when the `viewBox` scales up.
TEST(SVGSVGElementTests, RectangleQueriesStayPreciseInSmallViewBox) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 1 1">
      <path id="r" d="M 0 0 H 1 L 0 1 Z" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(52, 52, 2, 2))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(46, 46, 2, 2))), ElementsAre("r"));
}

/// A rectangle beside a stroke does not touch it, however close it is. The line is diagonal, so
/// that its bounds do not exclude the rectangle.
TEST(SVGSVGElementTests, RectangleQueriesEndAtTheEdgeOfAStroke) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <line id="line" x1="10" y1="10" x2="90" y2="90" stroke="black" stroke-width="10" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  // The rectangles are about 4.95 and 5.05 away from the middle of the stroke.
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(53.5, 46.5, 0.01, 0.01))), ElementsAre("line"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(53.571, 46.429, 0.01, 0.01))), IsEmpty());
  // The same, for the lower left corner of a larger rectangle.
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(53.571, 45.439, 1, 1))), IsEmpty());
}

/// A tiny rectangle that crosses the edge of a stroke touches it, although all of its corners are
/// very close to the stroke.
TEST(SVGSVGElementTests, TinyRectangleQueryFindsTheEdgeOfAStroke) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <path id="line" d="M 0 50 H 100" stroke="black" stroke-width="10" />
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  // The edge of the stroke is at y = 45.
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(20, 44.98, 0.05, 0.05))), ElementsAre("line"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(20, 44.92, 0.05, 0.05))), IsEmpty());
}

/// All elements of a query share one limit for building stroke outlines. Once it is spent, a stroke
/// is matched by its bounds.
TEST(SVGSVGElementTests, RectangleQueriesShareTheirOutlineLimit) {
  PathBuilder builder;
  for (int i = 0; i < 4000; ++i) {
    builder.addCircle({10 + i * 0.001, 10}, 0.1);
  }
  const auto query = [](const std::string& before, const Box2d& rect) {
    SVGDocument document = parseSvg(
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" fill="none" stroke="black">)" +
        before + R"(<path id="line" d="M 10 90 L 90 10" stroke-width="10" /></svg>)");
    return Ids(document.svgElement().getIntersectionList(rect));
  };
  const std::string circles = R"(<path id="circles" stroke-width="40" d=")" +
                              std::string(builder.build().toSVGPathData()) + R"(" />)";

  // The rectangle is inside the bounds of the line, but far from its stroke.
  EXPECT_THAT(query("", Rect(20, 20, 5, 5)), IsEmpty());
  EXPECT_THAT(query(circles, Rect(20, 20, 5, 5)), ElementsAre("circles", "line"));
}

/// Content that a very large `viewBox` scales down is still found.
TEST(SVGSVGElementTests, RectangleQueriesFindContentInLargeViewBox) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <svg viewBox="0 0 1e9 1e9"><rect id="r" width="5e8" height="1e9" /></svg>
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(40, 40, 5, 5))), ElementsAre("r"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(60, 40, 5, 5))), IsEmpty());
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 51, 100))), ElementsAre("r"));
}

/// Images and `foreignObject` elements are tested by their own rectangle, not by the larger box
/// around it when an ancestor is rotated.
TEST(SVGSVGElementTests, RectangleQueriesTestImageAndForeignObjectRectangles) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <g transform="translate(100 20) rotate(45)" stroke="red" stroke-width="10">
        <svg id="nested">
          <image id="image" x="10" y="10" width="40" height="40"
                 href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw==" />
          <foreignObject id="foreign" x="10" y="10" width="40" height="40"
                         pointer-events="bounding-box" />
        </svg>
      </g>
    </svg>)svg");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  const SVGSVGElement svg = document.svgElement();
  const SVGSVGElement nested = Find(document, "#nested").cast<SVGSVGElement>();

  EXPECT_THAT(Ids(nested.getEnclosureList(Rect(10, 10, 40, 40))), ElementsAre("image", "foreign"));
  EXPECT_THAT(Ids(nested.getEnclosureList(Rect(11, 10, 40, 40))), IsEmpty());
  // The center is at (100, 20 + 30 * sqrt(2)), and the corners of the box around it are empty.
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(99, 61, 2, 2))), ElementsAre("image", "foreign"));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(75, 37, 2, 2))), IsEmpty());
}

/// `text` is one element: its spans are not returned or checked on their own.
TEST(SVGSVGElementTests, RectangleQueriesTreatTextAsOneElement) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    GTEST_SKIP() << "Text is not enabled in this configuration";
  }
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="200" font-size="80">
      <text id="t0" x="10" y="100">MMM<tspan id="span">MM</tspan></text>
      <text id="t1" x="10" y="100" style="display: none">MMM</text>
      <text id="t2" x="10" y="100" pointer-events="none">MMM</text>
      <text id="t3" x="10" y="100">MMM</text>
    </svg>)");
  const SVGSVGElement svg = document.svgElement();

  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(20, 70, 20, 20))), ElementsAre("t0", "t3"));
  EXPECT_THAT(Ids(svg.getEnclosureList(Rect(0, 0, 1000, 200))), ElementsAre("t0", "t3"));
  EXPECT_TRUE(svg.checkIntersection(Find(document, "#t0"), Rect(20, 70, 20, 20)));
  EXPECT_FALSE(svg.checkIntersection(Find(document, "#span"), Rect(0, 0, 1000, 200)));
}

/// Queries see edits made after an earlier query, and an `svg` that is not in the document
/// matches nothing.
TEST(SVGSVGElementTests, RectangleQueriesFollowEdits) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <svg id="nested"><rect id="r" width="10" height="10" /></svg>
    </svg>)");
  SVGSVGElement svg = document.svgElement();
  const SVGSVGElement nested = Find(document, "#nested").cast<SVGSVGElement>();
  ASSERT_THAT(Ids(svg.getIntersectionList(Rect(5, 5, 1, 1))), ElementsAre("r"));

  Find(document, "#r").setAttribute("x", "50");
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(5, 5, 1, 1))), IsEmpty());
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(55, 5, 1, 1))), ElementsAre("r"));

  svg.removeChild(nested);
  EXPECT_THAT(Ids(nested.getIntersectionList(Rect(0, 0, 100, 100))), IsEmpty());
}

TEST(SVGSVGElementTests, ZoomAndPanDefaultsAndSetters) {
  SVGDocument document = parseSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" />)");
  SVGSVGElement svg = document.svgElement();
  EXPECT_THAT(svg.currentScale(), Eq(1.0));
  EXPECT_THAT(svg.currentTranslate(), Eq(Vector2d()));

  svg.setCurrentScale(2.5);
  svg.setCurrentTranslate(Vector2d(3, -4));
  EXPECT_THAT(svg.currentScale(), Eq(2.5));
  EXPECT_THAT(svg.currentTranslate(), Eq(Vector2d(3, -4)));
  EXPECT_THAT(document.svgElement().currentScale(), Eq(2.5));
  EXPECT_THAT(svg.getAttribute("transform"), Eq(std::nullopt));

  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  svg.setCurrentScale(kInfinity);
  svg.setCurrentScale(std::numeric_limits<double>::quiet_NaN());
  svg.setCurrentTranslate(Vector2d(kInfinity, 0));
  svg.setCurrentTranslate(Vector2d(0, std::numeric_limits<double>::quiet_NaN()));
  EXPECT_THAT(svg.currentScale(), Eq(2.5));
  EXPECT_THAT(svg.currentTranslate(), Eq(Vector2d(3, -4)));

  const std::uint64_t revision = document.handle()->revision();
  svg.setCurrentScale(2.5);
  svg.setCurrentTranslate(Vector2d(3, -4));
  EXPECT_THAT(document.handle()->revision(), Eq(revision)) << "Nothing changed";
}

/// A zoom that overflows the matrix collapses the document to a point.
TEST(SVGSVGElementTests, ZoomThatOverflowsTheMatrix) {
  SVGDocument document = parseSvg(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50" />)");
  document.svgElement().setCurrentScale(std::numeric_limits<double>::max());
  EXPECT_THAT(document.canvasFromDocumentTransform(), TransformEq(Transform2d::Scale(0)));
}

/// The matrices of the document include its zoom and pan, outside the root's own `transform`, and
/// the values that describe the content alone do not.
TEST(SVGSVGElementTests, ZoomAndPanInMatrices) {
  SVGDocument document = parseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50"
         transform="translate(10 0)">
      <svg x="5" y="5" width="20" height="20"><rect id="r" x="1" width="4" height="4" /></svg>
    </svg>)svg");
  SVGSVGElement svg = document.svgElement();
  const SVGGraphicsElement rect = Find(document, "#r").cast<SVGGraphicsElement>();
  const Transform2d documentFromRect = rect.elementFromWorld();
  const std::optional<Transform2d> viewportFromRect = rect.getCTM();
  ASSERT_THAT(viewportFromRect, Ne(std::nullopt));

  svg.setCurrentScale(3);
  svg.setCurrentTranslate(Vector2d(7, 9));

  const Transform2d canvasFromDocument = Transform2d::Scale(2) * Transform2d::Translate(10, 0) *
                                         Transform2d::Scale(3) * Transform2d::Translate(7, 9);
  EXPECT_THAT(document.canvasFromDocumentTransform(), TransformEq(canvasFromDocument));
  EXPECT_THAT(svg.getCTM(), Optional(TransformEq(canvasFromDocument)));
  EXPECT_THAT(svg.getScreenCTM(), Optional(TransformEq(canvasFromDocument)));
  EXPECT_THAT(rect.getScreenCTM(),
              Optional(TransformEq(Transform2d::Translate(5, 5) * canvasFromDocument)));

  EXPECT_THAT(rect.getCTM(), Optional(TransformEq(*viewportFromRect)));
  EXPECT_THAT(rect.elementFromWorld(), TransformEq(documentFromRect));
  EXPECT_THAT(svg.transform(), TransformEq(Transform2d::Translate(10, 0)));
  EXPECT_THAT(document.canvasSize(), Eq(Vector2i(100, 100)));
  EXPECT_THAT(Ids(svg.getIntersectionList(Rect(12, 10, 1, 1))), ElementsAre("r"));
}

TEST(SVGSVGElementTests, ZoomAndPanIgnoredOnOtherSvgElements) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><svg id="nested" /></svg>)");
  document.svgElement().setCurrentScale(2);
  document.svgElement().setCurrentTranslate(Vector2d(1, 2));
  const Transform2d canvasFromDocument = document.canvasFromDocumentTransform();

  for (SVGSVGElement svg :
       {Find(document, "#nested").cast<SVGSVGElement>(), SVGSVGElement::Create(document)}) {
    svg.setCurrentScale(5);
    svg.setCurrentTranslate(Vector2d(6, 7));
    EXPECT_THAT(svg.currentScale(), Eq(1.0));
    EXPECT_THAT(svg.currentTranslate(), Eq(Vector2d()));
  }
  EXPECT_THAT(document.svgElement().currentScale(), Eq(2.0));
  EXPECT_THAT(document.canvasFromDocumentTransform(), TransformEq(canvasFromDocument));
}

/// A canvas point converted to the document finds what is drawn there.
TEST(SVGSVGElementTests, ZoomAndPanMoveHitTesting) {
  SVGDocument document = parseSvg(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="r" x="10" y="10" width="10" height="10" />
    </svg>)");
  SVGSVGElement svg = document.svgElement();
  svg.setCurrentScale(2);
  svg.setCurrentTranslate(Vector2d(30, 0));

  // The rectangle is drawn from (50, 20) to (70, 40).
  DonnerController controller(document);
  const Transform2d documentFromCanvas = document.canvasFromDocumentTransform().inverse();
  const auto hitIdAt = [&](const Vector2d& canvasPoint) -> std::optional<RcString> {
    const auto hit = controller.findIntersecting(documentFromCanvas.transformPosition(canvasPoint));
    return hit ? std::make_optional(hit->id()) : std::nullopt;
  };
  EXPECT_THAT(hitIdAt(Vector2d(52, 22)), Optional(Eq("r")));
  EXPECT_THAT(hitIdAt(Vector2d(68, 38)), Optional(Eq("r")));
  EXPECT_THAT(hitIdAt(Vector2d(15, 15)), Eq(std::nullopt));
  EXPECT_THAT(hitIdAt(Vector2d(72, 38)), Eq(std::nullopt));
}

}  // namespace donner::svg
