#include "donner/svg/SVGEllipseElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/svg/SVGRadialGradientElement.h"  // used for a negative cast test
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::AllOf;
using testing::Eq;
using testing::Optional;

namespace donner::svg {

namespace {

// Helper matchers to compare the ellipse's attributes.
auto CxEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("cx", &SVGEllipseElement::cx, LengthIs(valueMatcher, unitMatcher));
}

auto CyEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("cy", &SVGEllipseElement::cy, LengthIs(valueMatcher, unitMatcher));
}

auto RxIsAuto() {
  return testing::Property("rx", &SVGEllipseElement::rx, Eq(std::nullopt));
}

auto RxEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("rx", &SVGEllipseElement::rx,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

auto RyIsAuto() {
  return testing::Property("ry", &SVGEllipseElement::ry, Eq(std::nullopt));
}

auto RyEq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("ry", &SVGEllipseElement::ry,
                           Optional(LengthIs(valueMatcher, unitMatcher)));
}

/// Matcher that extracts the element (wrapped in a ParsedFragment) and applies a given matcher.
MATCHER_P(ElementHas, matcher, "") {
  return testing::ExplainMatchResult(matcher, arg.element, result_listener);
}

}  // namespace

TEST(SVGEllipseElementTests, Defaults) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGEllipseElement>(  //
                  "<ellipse />"),
              ElementHas(AllOf(CxEq(0.0, Lengthd::Unit::None),  //
                               CyEq(0.0, Lengthd::Unit::None),  //
                               RxIsAuto(),                      //
                               RyIsAuto())));
}

TEST(SVGEllipseElementTests, Simple) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGEllipseElement>(  //
                  R"(<ellipse cx="50" cy="50" rx="40" ry="30" />)"),
              ElementHas(AllOf(CxEq(50.0, Lengthd::Unit::None),  //
                               CyEq(50.0, Lengthd::Unit::None),  //
                               RxEq(40.0, Lengthd::Unit::None),  //
                               RyEq(30.0, Lengthd::Unit::None))));
}

TEST(SVGEllipseElementTests, Units) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGEllipseElement>(  //
                  R"(<ellipse cx="50px" cy="30em" rx="0" />)"),
              ElementHas(AllOf(CxEq(50.0, Lengthd::Unit::Px),  //
                               CyEq(30.0, Lengthd::Unit::Em),  //
                               RxEq(0.0, Lengthd::Unit::None))));
}

TEST(SVGEllipseElementTests, PresentationAttributes) {
  auto result = instantiateSubtreeElementAs<SVGEllipseElement>(R"(
      <ellipse />
      <style>
        ellipse {
          cx: 0;
          cy: 10px;
          rx: 20em;
          ry: 30ex;
        }
      </style>
    )");

  // The computed values come from presentation (CSS) attributes.
  EXPECT_THAT(result.element.computedCx(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(result.element.computedCy(), LengthIs(10.0, Lengthd::Unit::Px));
  EXPECT_THAT(result.element.computedRx(), LengthIs(20.0, Lengthd::Unit::Em));
  EXPECT_THAT(result.element.computedRy(), LengthIs(30.0, Lengthd::Unit::Ex));

  // But the raw attributes (as set on the element) remain unchanged.
  EXPECT_THAT(result, ElementHas(AllOf(CxEq(0.0, Lengthd::Unit::None),
                                       CyEq(0.0, Lengthd::Unit::None), RxIsAuto(), RyIsAuto())));
}

/// Verify that the ellipse can be safely down-cast to the appropriate base types.
TEST(SVGEllipseElementTests, Cast) {
  auto ellipse = instantiateSubtreeElementAs<SVGEllipseElement>("<ellipse />");
  EXPECT_THAT(ellipse->tryCast<SVGElement>(), testing::Ne(std::nullopt));
  EXPECT_THAT(ellipse->tryCast<SVGGeometryElement>(), testing::Ne(std::nullopt));
  EXPECT_THAT(ellipse->tryCast<SVGEllipseElement>(), testing::Ne(std::nullopt));
  // Ensure that an unrelated type (e.g. SVGRadialGradientElement) does not match.
  EXPECT_THAT(ellipse->tryCast<SVGRadialGradientElement>(), testing::Eq(std::nullopt));
}

/// Test that updating attributes via setters works and that subsequent attribute getters reflect
/// the changes.
TEST(SVGEllipseElementTests, UpdateCoordinates) {
  auto fragment = instantiateSubtreeElementAs<SVGEllipseElement>(R"(
    <ellipse cx="10" cy="20" rx="30" ry="40" />
  )");
  EXPECT_THAT(fragment->cx(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->cy(), LengthIs(20.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->rx(), Optional(LengthIs(30.0, Lengthd::Unit::None)));
  EXPECT_THAT(fragment->ry(), Optional(LengthIs(40.0, Lengthd::Unit::None)));

  // Update the coordinates.
  fragment->setCx(Lengthd(15, Lengthd::Unit::Px));
  fragment->setCy(Lengthd(25, Lengthd::Unit::Px));
  fragment->setRx(Lengthd(35, Lengthd::Unit::Px));
  fragment->setRy(Lengthd(45, Lengthd::Unit::Px));

  EXPECT_THAT(fragment->cx(), LengthIs(15.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->cy(), LengthIs(25.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->rx(), Optional(LengthIs(35.0, Lengthd::Unit::Px)));
  EXPECT_THAT(fragment->ry(), Optional(LengthIs(45.0, Lengthd::Unit::Px)));
}

/// Test the "auto" fallback behavior: if only one radius is specified then the computed value for
/// the other should match.
TEST(SVGEllipseElementTests, ComputedValuesFallback) {
  {  // Only rx provided - computed ry should fall back to the same value.
    auto fragment = instantiateSubtreeElementAs<SVGEllipseElement>(R"(
      <ellipse cx="100" cy="100" rx="50" />
    )");
    EXPECT_THAT(fragment->rx(), Optional(LengthIs(50.0, Lengthd::Unit::None)));
    EXPECT_THAT(fragment->ry(), Eq(std::nullopt));
    EXPECT_THAT(fragment->computedRx(), LengthIs(50.0, Lengthd::Unit::None));
    EXPECT_THAT(fragment->computedRy(), LengthIs(50.0, Lengthd::Unit::None));
  }

  {  // Only ry provided - computed rx should fall back.
    auto fragment = instantiateSubtreeElementAs<SVGEllipseElement>(R"(
      <ellipse cx="100" cy="100" ry="60" />
    )");
    EXPECT_THAT(fragment->ry(), Optional(LengthIs(60.0, Lengthd::Unit::None)));
    EXPECT_THAT(fragment->rx(), Eq(std::nullopt));
    EXPECT_THAT(fragment->computedRy(), LengthIs(60.0, Lengthd::Unit::None));
    EXPECT_THAT(fragment->computedRx(), LengthIs(60.0, Lengthd::Unit::None));
  }
}

/// Verify that presentation (CSS) attributes override the element's raw attribute values when
/// computing the final (computed) values.
TEST(SVGEllipseElementTests, ComputedValuesOverrideAttributes) {
  auto result = instantiateSubtreeElementAs<SVGEllipseElement>(R"(
      <ellipse cx="20" cy="30" rx="40" ry="50" />
      <style>
        ellipse {
          cx: 100px;
          ry: 200px;
        }
      </style>
    )");

  // The raw attribute values remain unchanged.
  EXPECT_THAT(result.element.cx(), LengthIs(20, Lengthd::Unit::None));
  EXPECT_THAT(result.element.cy(), LengthIs(30, Lengthd::Unit::None));
  EXPECT_THAT(result.element.rx(), Optional(LengthIs(40, Lengthd::Unit::None)));
  EXPECT_THAT(result.element.ry(), Optional(LengthIs(50, Lengthd::Unit::None)));

  // The computed values use the presentation values where provided.
  EXPECT_THAT(result.element.computedCx(), LengthIs(100, Lengthd::Unit::Px));
  EXPECT_THAT(result.element.computedCy(),
              LengthIs(30, Lengthd::Unit::None));  // cy falls back to the raw value.
  EXPECT_THAT(result.element.computedRx(), LengthIs(40, Lengthd::Unit::None));
  EXPECT_THAT(result.element.computedRy(), LengthIs(200, Lengthd::Unit::Px));
}

/// Verify that an ellipse element is rendered as expected.
TEST(SVGEllipseElementTests, Rendering) {
  ParsedFragment<SVGEllipseElement> fragment = instantiateSubtreeElementAs<SVGEllipseElement>(R"(
    <ellipse id="e" cx="8" cy="8" rx="6" ry="4" fill="black" />
  )");

  const AsciiImage generatedAscii = RendererTestUtils::renderToAsciiImage(fragment.document);
  EXPECT_TRUE(generatedAscii.matchBackend().defaultPattern(R"(
      ................
      ................
      ................
      ................
      .....@@@@@@.....
      ...@@@@@@@@@@...
      ..@@@@@@@@@@@@..
      ..@@@@@@@@@@@@..
      ..@@@@@@@@@@@@..
      ..@@@@@@@@@@@@..
      ...@@@@@@@@@@...
      .....@@@@@@.....
      ................
      ................
      ................
      ................
      )"));
}

/// Verify that an ellipse element with stroke only is rendered as expected.
/// (This test uses an ellipse with no fill and a black stroke.)
TEST(SVGEllipseElementTests, RenderingStroke) {
  ParsedFragment<SVGEllipseElement> fragment = instantiateSubtreeElementAs<SVGEllipseElement>(R"(
    <ellipse cx="8" cy="8" rx="4" ry="8" fill="none" stroke="black" stroke-width="1" />
  )");

  const AsciiImage generatedAscii = RendererTestUtils::renderToAsciiImage(fragment.document);
  // TinySkia strokes an exact rational conic; Geode strokes Donner's cubic ellipse outline.
  EXPECT_TRUE(generatedAscii.matchBackend()
                  .defaultPattern(R"(
      ......@@@@......
      .....@....@.....
      .....@.....@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      .....@....@.....
      ......@@@@......
  )")
                  .geode(R"(
      ......@@@@......
      .....@....@.....
      .....@....@.....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      ....@......@....
      .....@....@.....
      .....@....@.....
      ......@@@@......
  )"));
}

/// Verify that an ellipse element with a transform is rendered as expected.
/// (This test applies a translation and a rotation to the ellipse.)
TEST(SVGEllipseElementTests, RenderingTransform) {
  ParsedFragment<SVGEllipseElement> fragment = instantiateSubtreeElementAs<SVGEllipseElement>(R"-(
    <ellipse cx="8" cy="8" rx="2" ry="6" fill="black" transform="translate(8 8) rotate(45) translate(-8 -8)" />
    )-");

  const AsciiImage generatedAscii = RendererTestUtils::renderToAsciiImage(fragment.document);
  EXPECT_TRUE(generatedAscii.matchBackend().defaultPattern(R"(
      ................
      ................
      ................
      ................
      .........@@@....
      ........@@@@....
      .......@@@@@....
      ......@@@@@.....
      .....@@@@@......
      ....@@@@@.......
      ....@@@@........
      ....@@@.........
      ................
      ................
      ................
      ................
  )"));
}

TEST(SVGEllipseElementTests, ExplicitAutoRadiiUseOtherAxis) {
  struct Case {
    std::string_view attributes;
    double radius;
  };
  for (const Case testcase : {Case{R"(rx="auto" ry="4")", 4}, Case{R"(rx="4" ry="auto")", 4},
                              Case{R"(rx="auto" ry="25%")", 5}, Case{R"(rx="25%" ry="auto")", 10},
                              Case{R"(rx="7" ry="4" style="rx:auto")", 4}}) {
    SCOPED_TRACE(testcase.attributes);
    auto fragment = instantiateSubtreeElementAs<SVGEllipseElement>(
        std::string(R"(<ellipse cx="20" cy="10" fill="black" )") +
            std::string(testcase.attributes) + "/>",
        {}, Vector2i(40, 20));
    EXPECT_THAT(fragment->worldBounds(),
                Optional(Eq(Box2d(Vector2d(20 - testcase.radius, 10 - testcase.radius),
                                  Vector2d(20 + testcase.radius, 10 + testcase.radius)))));
    // SVG2's single-axis auto rule makes this ellipse equivalent to an explicit-radius circle.
    const AsciiImage reference = RendererTestUtils::renderToAsciiImage(
        std::string(R"(<circle cx="20" cy="10" fill="black" r=")") +
            std::to_string(testcase.radius) + R"("/>)",
        Vector2i(40, 20));
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(fragment.document).generated,
                Eq(reference.generated));
  }
}

TEST(SVGEllipseElementTests, ExplicitAutoRadiiWithoutLengthDoNotRender) {
  const std::string blankRow = std::string(16, '.') + "\n";
  std::string blankImage;
  for (int row = 0; row < 16; ++row) {
    blankImage += blankRow;
  }
  for (const std::string_view radii : {R"(rx="auto")", R"(ry="auto")", R"(rx="auto" ry="auto")",
                                       R"(style="rx:initial;ry:unset")"}) {
    SCOPED_TRACE(radii);
    auto fragment = instantiateSubtreeElementAs<SVGEllipseElement>(
        std::string(R"(<ellipse cx="8" cy="8" fill="black" )") + std::string(radii) + "/>");
    EXPECT_THAT(fragment->computedRx(), LengthIs(0, Lengthd::Unit::None));
    EXPECT_THAT(fragment->computedRy(), LengthIs(0, Lengthd::Unit::None));
    EXPECT_THAT(fragment->computedSpline(), Eq(std::nullopt));
    EXPECT_THAT(RendererTestUtils::renderToAsciiImage(fragment.document).generated, Eq(blankImage));
  }
}

TEST(SVGEllipseElementTests, CssUnitlessLengthsRejectedForInlineAndStylesheet) {
  for (const bool useStylesheet : {false, true}) {
    SCOPED_TRACE(useStylesheet ? "stylesheet" : "inline");
    const auto makeSvg = [&](std::string_view declarations) {
      if (useStylesheet) {
        return std::string(R"(<ellipse cx="20" cy="30" rx="40" ry="50" /><style>ellipse { )") +
               std::string(declarations) + R"( }</style>)";
      }
      return std::string(R"(<ellipse cx="20" cy="30" rx="40" ry="50" style=")") +
             std::string(declarations) + R"(" />)";
    };

    // Nonzero unitless CSS geometry lengths are invalid and preserve presentation attributes,
    // while unitless stroke-width remains valid as a control.
    {
      auto result = instantiateSubtreeElementAs<SVGEllipseElement>(
          makeSvg("cx: 100; cy: 110; rx: 120; ry: 130; stroke-width: 5"));
      EXPECT_THAT(result.element.computedCx(), LengthIs(20, Lengthd::Unit::None));
      EXPECT_THAT(result.element.computedCy(), LengthIs(30, Lengthd::Unit::None));
      EXPECT_THAT(result.element.computedRx(), LengthIs(40, Lengthd::Unit::None));
      EXPECT_THAT(result.element.computedRy(), LengthIs(50, Lengthd::Unit::None));
      EXPECT_THAT(result.element.getComputedStyle().strokeWidth.get(),
                  Optional(LengthIs(5, Lengthd::Unit::None)));
    }

    // Unitless zero remains valid in CSS for every ellipse geometry property.
    {
      auto result =
          instantiateSubtreeElementAs<SVGEllipseElement>(makeSvg("cx: 0; cy: +0; rx: 0; ry: +0"));
      EXPECT_THAT(result.element.computedCx(), LengthIs(0, Lengthd::Unit::None));
      EXPECT_THAT(result.element.computedCy(), LengthIs(0, Lengthd::Unit::None));
      EXPECT_THAT(result.element.computedRx(), LengthIs(0, Lengthd::Unit::None));
      EXPECT_THAT(result.element.computedRy(), LengthIs(0, Lengthd::Unit::None));
    }
  }
}

/// @test A negative math function result is zero, while a negative literal radius is `auto`.
TEST(SVGEllipseElementTests, NegativeCalcRadiusIsZero) {
  for (const char* ellipse :
       {R"svg(<ellipse rx="calc(-5px)" ry="calc(1px - 2px)"/>)svg",
        R"svg(<ellipse rx="9" ry="9" style="rx: calc(-5px); ry: calc(1px - 2px)"/>)svg"}) {
    SCOPED_TRACE(ellipse);
    auto fragment = instantiateSubtreeElementAs<SVGEllipseElement>(ellipse);
    EXPECT_THAT(fragment->computedRx(), LengthIs(0.0, Lengthd::Unit::Px));
    EXPECT_THAT(fragment->computedRy(), LengthIs(0.0, Lengthd::Unit::Px));
  }

  const auto draw = [](std::string_view attributes) {
    return RendererTestUtils::renderToAsciiImage(R"(<ellipse cx="8" cy="8" )" +
                                                 std::string(attributes) + "/>")
        .generated;
  };
  const std::string empty = RendererTestUtils::renderToAsciiImage("").generated;
  const std::string circle = draw(R"(rx="5" ry="5")");
  ASSERT_THAT(circle, testing::Ne(empty));
  EXPECT_THAT(draw(R"svg(rx="calc(-5px)" ry="5")svg"), Eq(empty));
  EXPECT_THAT(draw(R"svg(rx="5" style="ry: calc(-5px)")svg"), Eq(empty));
  EXPECT_THAT(draw(R"svg(rx="var(--r)" ry="5" style="--r: calc(-5px)")svg"), Eq(empty));
  EXPECT_THAT(draw(R"(rx="-5" ry="5")"), Eq(circle));

  const auto drawInstance = [](std::string_view rx) {
    return RendererTestUtils::renderToAsciiImage(R"(<defs><ellipse id="e" ry="5" rx=")" +
                                                 std::string(rx) +
                                                 R"("/></defs><use href="#e" x="8" y="8"/>)")
        .generated;
  };
  EXPECT_THAT(drawInstance("5"), Eq(circle));
  EXPECT_THAT(drawInstance("calc(-5px)"), Eq(empty));
}

/// @test The clamp applies once percentages and font units are known.
TEST(SVGEllipseElementTests, NegativeCalcRadiusIsZeroAfterResolvingUnits) {
  const auto bounds = [](std::string_view svgAttributes, std::string_view rx) {
    SVGDocument document = instantiateSubtree(R"(<svg height="20" )" + std::string(svgAttributes) +
                                              R"(><ellipse cx="50" cy="10" ry="5" rx=")" +
                                              std::string(rx) + R"("/></svg>)");
    return document.querySelector("ellipse")->cast<SVGEllipseElement>().worldBounds();
  };
  EXPECT_THAT(bounds(R"(width="100")", "calc(10% - 20px)"), Eq(std::nullopt));
  EXPECT_THAT(bounds(R"(width="400")", "calc(10% - 20px)"),
              Optional(BoxEq(Vector2Near(30, 5), Vector2Near(70, 15))));
  EXPECT_THAT(bounds(R"(width="100" font-size="10")", "calc(1em - 20px)"), Eq(std::nullopt));
  EXPECT_THAT(bounds(R"(width="100" font-size="30")", "calc(1em - 20px)"),
              Optional(BoxEq(Vector2Near(40, 5), Vector2Near(60, 15))));
}

}  // namespace donner::svg
