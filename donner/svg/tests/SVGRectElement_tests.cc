#include "donner/svg/SVGRectElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/core/tests/PathTestUtils.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::AllOf;
using testing::ElementsAre;
using testing::Eq;
using testing::Optional;

namespace donner::svg {

using Command = Path::Command;
using CommandType = Path::Verb;

namespace {

MATCHER_P(ComputedSplineIs, matchers, "") {
  const auto& maybeSpline = arg.element.computedSpline();
  if (maybeSpline) {
    *result_listener << "computed spline is " << *maybeSpline;
    return testing::ExplainMatchResult(matchers, maybeSpline.value(), result_listener);
  } else {
    *result_listener << "spline is empty";
    return false;
  }
}

auto XEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("x", &SVGRectElement::x, LengthIs(valueMatcher, unitMatcher));
}

auto YEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("y", &SVGRectElement::y, LengthIs(valueMatcher, unitMatcher));
}

auto WidthEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("width", &SVGRectElement::width, LengthIs(valueMatcher, unitMatcher));
}

auto HeightEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("height", &SVGRectElement::height, LengthIs(valueMatcher, unitMatcher));
}

auto RxIsAuto() {
  return testing::Property("rx", &SVGRectElement::rx, Eq(std::nullopt));
}

auto RxEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("rx", &SVGRectElement::rx,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

auto RyIsAuto() {
  return testing::Property("ry", &SVGRectElement::ry, Eq(std::nullopt));
}

auto RyEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("ry", &SVGRectElement::ry,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

MATCHER_P(ElementHas, matchers, "") {
  return testing::ExplainMatchResult(matchers, arg.element, result_listener);
}

}  // namespace

TEST(SVGRectElementTests, Defaults) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGRectElement>(  //
                  "<rect />"),
              ElementHas(AllOf(XEq(0.0, Lengthd::Unit::None),      //
                               YEq(0.0, Lengthd::Unit::None),      //
                               WidthEq(0.0, Lengthd::Unit::None),  //
                               HeightEq(0.0, Lengthd::Unit::None))));
}

TEST(SVGRectElementTests, Simple) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGRectElement>(  //
                  R"(<rect x="50" y="40" width="30" height="20" />)"),
              ElementHas(AllOf(XEq(50.0, Lengthd::Unit::None),       //
                               YEq(40.0, Lengthd::Unit::None),       //
                               WidthEq(30.0, Lengthd::Unit::None),   //
                               HeightEq(20.0, Lengthd::Unit::None),  //
                               RxIsAuto(),                           //
                               RyIsAuto())));
}

TEST(SVGRectElementTests, RoundedCorners) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGRectElement>(  //
                  R"(<rect x="50" y="40" width="30" height="20" rx="5" ry="6" />)"),
              ElementHas(AllOf(RxEq(5.0, Lengthd::Unit::None),  //
                               RyEq(6.0, Lengthd::Unit::None))));
}

TEST(SVGRectElementTests, UpdateCoordinatesAndCornerRadii) {
  auto fragment = instantiateSubtreeElementAs<SVGRectElement>(R"(<rect />)");

  fragment->setX(Lengthd(10, Lengthd::Unit::Px));
  fragment->setY(Lengthd(20, Lengthd::Unit::Px));
  fragment->setWidth(Lengthd(30, Lengthd::Unit::Px));
  fragment->setHeight(Lengthd(40, Lengthd::Unit::Px));
  fragment->setRx(Lengthd(5, Lengthd::Unit::Px));
  fragment->setRy(Lengthd(6, Lengthd::Unit::Px));

  EXPECT_THAT(fragment->x(), LengthIs(10.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->y(), LengthIs(20.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->width(), LengthIs(30.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->height(), LengthIs(40.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->rx(), Optional(LengthIs(5.0, Lengthd::Unit::Px)));
  EXPECT_THAT(fragment->ry(), Optional(LengthIs(6.0, Lengthd::Unit::Px)));
  EXPECT_THAT(fragment->computedRx(), LengthIs(5.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->computedRy(), LengthIs(6.0, Lengthd::Unit::Px));
}

TEST(SVGRectElementTests, ZeroSizedRectHasNoComputedSpline) {
  auto fragment =
      instantiateSubtreeElementAs<SVGRectElement>(R"(<rect x="10" y="20" width="0" height="0" />)");

  EXPECT_EQ(fragment->computedSpline(), std::nullopt);
}

TEST(SVGRectElementTests, Units) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGRectElement>(  //
                  R"(<rect x="50px" y="0" width="30em" height="20pt" />)"),
              ElementHas(AllOf(XEq(50.0, Lengthd::Unit::Px),      //
                               YEq(0.0, Lengthd::Unit::None),     //
                               WidthEq(30.0, Lengthd::Unit::Em),  //
                               HeightEq(20.0, Lengthd::Unit::Pt))));
}

TEST(SVGRectElementTests, PresentationAttributes) {
  auto result = instantiateSubtreeElementAs<SVGRectElement>(R"(
      <rect />
      <style>
        rect {
          x: 0;
          y: 10px;
          width: 20em;
          height: 30pt;
        }
      </style>
    )");

  EXPECT_THAT(result.element.computedX(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(result.element.computedY(), LengthIs(10.0, Lengthd::Unit::Px));
  EXPECT_THAT(result.element.computedWidth(), LengthIs(20.0, Lengthd::Unit::Em));
  EXPECT_THAT(result.element.computedHeight(), LengthIs(30.0, Lengthd::Unit::Pt));

  EXPECT_THAT(result, ElementHas(AllOf(XEq(0.0, Lengthd::Unit::None),      //
                                       YEq(0.0, Lengthd::Unit::None),      //
                                       WidthEq(0.0, Lengthd::Unit::None),  //
                                       HeightEq(0.0, Lengthd::Unit::None))));
}

TEST(SVGRectElementTests, Spline) {
  EXPECT_THAT(
      instantiateSubtreeElementAs<SVGRectElement>(  //
          R"(<rect x="50" y="40" width="30" height="20" />)"),
      ComputedSplineIs(PointsAndCommandsAre(
          ElementsAre(Vector2d(50, 40), Vector2d(80, 40), Vector2d(80, 60), Vector2d(50, 60)),  //
          ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1},
                      Command{CommandType::LineTo, 2}, Command{CommandType::LineTo, 3},
                      Command{CommandType::ClosePath, 0}))));
}

TEST(SVGRectElementTests, SplineRoundedCorners) {
  EXPECT_THAT(
      instantiateSubtreeElementAs<SVGRectElement>(  //
          R"(<rect x="50" y="40" width="30" height="20" rx="4" ry="4"/>)"),
      ComputedSplineIs(PointsAndCommandsAre(
          ElementsAre(Vector2d(54, 40), Vector2d(76, 40), Vector2Near(78.2091, 40),
                      Vector2Near(80, 41.7909), Vector2d(80, 44), Vector2d(80, 56),
                      Vector2Near(80, 58.2091), Vector2Near(78.2091, 60), Vector2d(76, 60),
                      Vector2d(54, 60), Vector2Near(51.7909, 60), Vector2Near(50, 58.2091),
                      Vector2d(50, 56), Vector2d(50, 44), Vector2Near(50, 41.7909),
                      Vector2Near(51.7909, 40), Vector2d(54, 40)),  //
          ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1},
                      Command{CommandType::CurveTo, 2}, Command{CommandType::LineTo, 5},
                      Command{CommandType::CurveTo, 6}, Command{CommandType::LineTo, 9},
                      Command{CommandType::CurveTo, 10}, Command{CommandType::LineTo, 13},
                      Command{CommandType::CurveTo, 14}, Command{CommandType::ClosePath, 0}))));
}

TEST(SVGRectElementTests, ExplicitAutoRadiiProduceSquareCorners) {
  constexpr std::string_view kSquare =
      "................\n................\n................\n................\n"
      "....@@@@@@@@....\n....@@@@@@@@....\n....@@@@@@@@....\n....@@@@@@@@....\n"
      "....@@@@@@@@....\n....@@@@@@@@....\n....@@@@@@@@....\n....@@@@@@@@....\n"
      "................\n................\n................\n................\n";
  for (const std::string_view radii :
       {R"(rx="auto")", R"(ry="auto")", R"(rx="auto" ry="auto")", R"(style="rx:auto;ry:auto")",
        R"(style="rx:initial;ry:unset")"}) {
    SCOPED_TRACE(radii);
    auto fragment = instantiateSubtreeElementAs<SVGRectElement>(
        std::string(R"(<rect x="4" y="4" width="8" height="8" fill="black" )") +
        std::string(radii) + "/>");
    EXPECT_THAT(fragment->computedRx(), LengthIs(0, Lengthd::Unit::None));
    EXPECT_THAT(fragment->computedRy(), LengthIs(0, Lengthd::Unit::None));
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(fragment.document).generated,
                Eq(std::string(kSquare)));
  }
}

TEST(SVGRectElementTests, ExplicitAutoRadiiUseOtherAxis) {
  const AsciiImage reference = RendererTestUtils::renderToAsciiImage(
      R"(<rect x="4" y="4" width="8" height="8" rx="2" ry="2" fill="black"/>)");
  for (const std::string_view radii :
       {R"(rx="auto" ry="2")", R"(rx="2" ry="auto")", R"(rx="5" ry="2" style="rx:auto")"}) {
    SCOPED_TRACE(radii);
    auto fragment = instantiateSubtreeElementAs<SVGRectElement>(
        std::string(R"(<rect x="4" y="4" width="8" height="8" fill="black" )") +
        std::string(radii) + "/>");
    EXPECT_THAT(fragment->computedRx(), LengthIs(2, Lengthd::Unit::None));
    EXPECT_THAT(fragment->computedRy(), LengthIs(2, Lengthd::Unit::None));
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(fragment.document).generated,
                Eq(reference.generated));
  }
}

TEST(SVGRectElementTests, InvalidWidthHeightPreservesEarlierValidCssLength) {
  auto fragment = instantiateSubtreeElementAs<SVGRectElement>(R"(
      <rect width="10" height="20" />
      <style>
        rect { width: 50px; height: 60px; }
        rect { width: bogus; height: bogus; }
      </style>
    )");

  EXPECT_THAT(fragment->computedWidth(), LengthIs(50, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->computedHeight(), LengthIs(60, Lengthd::Unit::Px));
}

/// CSS Syntax 3 section 4.3.2: the end of the input closes a comment, and the value before it
/// applies.
TEST(SVGRectElementTests, EndOfInputClosesComments) {
  for (const auto& [value, expected] : {
           std::pair<std::string, double>{"10px /* x", 10},
           std::pair<std::string, double>{"calc(1px + 2px /* x", 3},
           std::pair<std::string, double>{"calc(1px /* a */", 1},
           std::pair<std::string, double>{"min(4px, 2px /* x", 2},
       }) {
    for (const std::string& rect : {
             "<rect width=\"7\" style=\"width: " + value + "\"/>",
             "<rect width=\"" + value + "\"/>",
             "<rect width=\"7\"/><style>rect { width: " + value + "</style>",
         }) {
      SCOPED_TRACE(rect);
      SVGDocument document = instantiateSubtree(rect);
      EXPECT_THAT(document.querySelector("rect")->cast<SVGRectElement>().computedWidth(),
                  LengthIs(expected, Lengthd::Unit::Px));
    }
  }
}

TEST(SVGRectElementTests, EndOfInputClosesCommentsInCustomProperties) {
  for (const auto& [style, width] : {
           std::pair<std::string_view, std::string_view>{"--w: 10px /* a", "var(--w)"},
           std::pair<std::string_view, std::string_view>{"--w: /* a", "var(--w) 10px"},
       }) {
    SCOPED_TRACE(style);
    SVGDocument document =
        instantiateSubtree("<style>rect { width: " + std::string(width) +
                           " }</style><rect style=\"" + std::string(style) + "\"/>");
    EXPECT_THAT(document.querySelector("rect")->cast<SVGRectElement>().computedWidth(),
                LengthIs(10, Lengthd::Unit::Px));
  }
}

TEST(SVGRectElementTests, EndOfInputClosesCommentsInSelectorsAndMedia) {
  SVGDocument document = instantiateSubtree(
      R"(<style media="all /* x">rect { width: 10px }</style><rect width="7"/>)");
  auto rect = document.querySelector("rect /* x");
  ASSERT_TRUE(rect.has_value());
  EXPECT_THAT(rect->cast<SVGRectElement>().computedWidth(), LengthIs(10, Lengthd::Unit::Px));
}

TEST(SVGRectElementTests, XmlWidthAndHeightAcceptAuto) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <rect id="parsed" width=" auto " height="10" fill="black" />
      <rect id="edited" width="10" height="10" fill="black" />
    </svg>)svg",
                                            warnings);
  ASSERT_THAT(parsed, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  SVGDocument document = std::move(parsed).result();
  auto edited = document.querySelector("#edited")->cast<SVGRectElement>();
  const auto draw = [&] { return RendererTestUtils::renderToAsciiImage(document).generated; };
  const std::string square =
      RendererTestUtils::renderToAsciiImage(R"(<rect width="10" height="10" fill="black"/>)")
          .generated;
  const std::string empty = RendererTestUtils::renderToAsciiImage("").generated;
  EXPECT_THAT(draw(), Eq(square));

  EXPECT_THAT(document.setElementAttribute(edited, "height", "AUTO").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(document.querySelector("#parsed")->cast<SVGRectElement>().computedWidth(),
              LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(edited.computedHeight(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(draw(), Eq(empty));

  edited.removeAttribute("height");
  EXPECT_THAT(edited.computedHeight(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(draw(), Eq(empty));
  edited.setAttribute("height", "10");
  EXPECT_THAT(draw(), Eq(square));
}

/// @test A negative math function result is zero, while a negative literal radius is `auto`.
TEST(SVGRectElementTests, NegativeCalcSizesAreZero) {
  for (
      const char* rect :
      {R"svg(<rect width="calc(-5px)" height="calc(1px - 2px)" rx="calc(-5px)" ry="calc(-6px)"/>)svg",
       R"svg(<rect width="9" height="9" rx="3" ry="3"
                    style="width: calc(-5px); height: calc(1px - 2px);
                           rx: calc(-5px); ry: calc(-6px)"/>)svg"}) {
    SCOPED_TRACE(rect);
    auto fragment = instantiateSubtreeElementAs<SVGRectElement>(rect);
    EXPECT_THAT(fragment->computedWidth(), LengthIs(0.0, Lengthd::Unit::Px));
    EXPECT_THAT(fragment->computedHeight(), LengthIs(0.0, Lengthd::Unit::Px));
    EXPECT_THAT(fragment->computedRx(), LengthIs(0.0, Lengthd::Unit::Px));
    EXPECT_THAT(fragment->computedRy(), LengthIs(0.0, Lengthd::Unit::Px));
  }

  const auto draw = [](std::string_view attributes) {
    return RendererTestUtils::renderToAsciiImage(R"(<rect width="12" height="12" )" +
                                                 std::string(attributes) + "/>")
        .generated;
  };
  const std::string square = draw("");
  const std::string round = draw(R"(rx="5" ry="5")");
  ASSERT_THAT(round, testing::Ne(square));
  EXPECT_THAT(draw(R"svg(rx="calc(-5px)" ry="5")svg"), Eq(square));
  EXPECT_THAT(draw(R"svg(rx="calc(1px - 1em)" ry="5")svg"), Eq(square));
  EXPECT_THAT(draw(R"svg(rx="5" style="ry: calc(-5px)")svg"), Eq(square));
  EXPECT_THAT(draw(R"(rx="-5" ry="5")"), Eq(round));
}

TEST(SVGRectElementTests, CssAutoWidthAndHeightResolveToZeroAndDoNotRender) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <style>
        rect { width: 12px; height: 14px; }
        #sheetAuto { width: auto; height: AUTO; }
      </style>
      <rect id="inlineWidthAuto" width="10" height="10" style="width: auto" fill="black" />
      <rect id="inlineHeightAuto" width="10" height="10" style="height: AUTO" fill="black" />
      <rect id="sheetAuto" width="10" height="10" fill="black" />
    </svg>)svg",
                                            warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();

  const auto inlineWidthAuto = document.querySelector("#inlineWidthAuto")->cast<SVGRectElement>();
  EXPECT_THAT(inlineWidthAuto.width(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(inlineWidthAuto.computedWidth(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(inlineWidthAuto.computedHeight(), LengthIs(14.0, Lengthd::Unit::Px));
  EXPECT_THAT(inlineWidthAuto.computedSpline(), Eq(std::nullopt));

  const auto inlineHeightAuto = document.querySelector("#inlineHeightAuto")->cast<SVGRectElement>();
  EXPECT_THAT(inlineHeightAuto.computedWidth(), LengthIs(12.0, Lengthd::Unit::Px));
  EXPECT_THAT(inlineHeightAuto.computedHeight(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(inlineHeightAuto.computedSpline(), Eq(std::nullopt));

  const auto sheetAuto = document.querySelector("#sheetAuto")->cast<SVGRectElement>();
  EXPECT_THAT(sheetAuto.computedWidth(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(sheetAuto.computedHeight(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(sheetAuto.computedSpline(), Eq(std::nullopt));

  const AsciiImage empty = RendererTestUtils::renderToAsciiImage("");
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(document).generated, Eq(empty.generated));
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
}

}  // namespace donner::svg
