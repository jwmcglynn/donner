#include "donner/svg/SVGLineElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGRectElement.h"  // For a negative cast test.
#include "donner/svg/core/tests/PathTestUtils.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::AllOf;
using testing::ElementsAre;
using testing::Eq;
using testing::Ne;

namespace donner::svg {

using Command = Path::Command;
using CommandType = Path::Verb;

namespace {

// Helper matchers to compare the line's attributes.
auto X1Eq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("x1", &SVGLineElement::x1, LengthIs(valueMatcher, unitMatcher));
}

auto Y1Eq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("y1", &SVGLineElement::y1, LengthIs(valueMatcher, unitMatcher));
}

auto X2Eq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("x2", &SVGLineElement::x2, LengthIs(valueMatcher, unitMatcher));
}

auto Y2Eq(auto valueMatcher, auto unitMatcher) {
  return testing::Property("y2", &SVGLineElement::y2, LengthIs(valueMatcher, unitMatcher));
}

/// Matcher that extracts the element (wrapped in a ParsedFragment) and applies a given matcher.
MATCHER_P(LineHas, matchers, "") {
  return testing::ExplainMatchResult(matchers, arg.element, result_listener);
}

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

}  // namespace

TEST(SVGLineElementTests, Defaults) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGLineElement>(  //
                  "<line />"),
              LineHas(AllOf(X1Eq(0.0, Lengthd::Unit::None),  //
                            Y1Eq(0.0, Lengthd::Unit::None),  //
                            X2Eq(0.0, Lengthd::Unit::None),  //
                            Y2Eq(0.0, Lengthd::Unit::None))));
}

TEST(SVGLineElementTests, Simple) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGLineElement>(  //
                  R"(<line x1="10" y1="20" x2="100" y2="50" />)"),
              LineHas(AllOf(X1Eq(10.0, Lengthd::Unit::None),   //
                            Y1Eq(20.0, Lengthd::Unit::None),   //
                            X2Eq(100.0, Lengthd::Unit::None),  //
                            Y2Eq(50.0, Lengthd::Unit::None))));
}

TEST(SVGLineElementTests, Units) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGLineElement>(  //
                  R"(<line x1="10px" y1="20%" x2="5em" y2="0" />)"),
              LineHas(AllOf(X1Eq(10.0, Lengthd::Unit::Px),       //
                            Y1Eq(20.0, Lengthd::Unit::Percent),  //
                            X2Eq(5.0, Lengthd::Unit::Em),        //
                            Y2Eq(0.0, Lengthd::Unit::None))));
}

TEST(SVGLineElementTests, Cast) {
  auto line = instantiateSubtreeElementAs<SVGLineElement>(R"(<line />)");
  EXPECT_THAT(line.element.tryCast<SVGElement>(), Ne(std::nullopt));
  EXPECT_THAT(line.element.tryCast<SVGGeometryElement>(), Ne(std::nullopt));
  EXPECT_THAT(line.element.tryCast<SVGLineElement>(), Ne(std::nullopt));
  // Ensure that an unrelated type (e.g. SVGRectElement) does not match.
  EXPECT_THAT(line.element.tryCast<SVGRectElement>(), Eq(std::nullopt));
}

/**
 * Test that updating the line's attributes via setters works and that subsequent
 * attribute getters reflect the changes.
 */
TEST(SVGLineElementTests, UpdateCoordinates) {
  auto fragment = instantiateSubtreeElementAs<SVGLineElement>(R"(
    <line x1="10" y1="20" x2="100" y2="50" />
  )");
  EXPECT_THAT(fragment->x1(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->y1(), LengthIs(20.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->x2(), LengthIs(100.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->y2(), LengthIs(50.0, Lengthd::Unit::None));

  // Update the coordinates.
  fragment->setX1(Lengthd(15, Lengthd::Unit::Px));
  fragment->setY1(Lengthd(25, Lengthd::Unit::Px));
  fragment->setX2(Lengthd(200, Lengthd::Unit::Em));
  fragment->setY2(Lengthd(75, Lengthd::Unit::Percent));

  EXPECT_THAT(fragment->x1(), LengthIs(15.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->y1(), LengthIs(25.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->x2(), LengthIs(200.0, Lengthd::Unit::Em));
  EXPECT_THAT(fragment->y2(), LengthIs(75.0, Lengthd::Unit::Percent));
}

/**
 * Test that setting coordinates on a default-constructed line works.
 */
TEST(SVGLineElementTests, SetFromDefaults) {
  auto fragment = instantiateSubtreeElementAs<SVGLineElement>("<line />");

  // All defaults should be zero.
  EXPECT_THAT(fragment->x1(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->y1(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->x2(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->y2(), LengthIs(0.0, Lengthd::Unit::None));

  // Set new values.
  fragment->setX1(Lengthd(5, Lengthd::Unit::None));
  fragment->setY1(Lengthd(10, Lengthd::Unit::None));
  fragment->setX2(Lengthd(50, Lengthd::Unit::None));
  fragment->setY2(Lengthd(100, Lengthd::Unit::None));

  EXPECT_THAT(fragment->x1(), LengthIs(5.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->y1(), LengthIs(10.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->x2(), LengthIs(50.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->y2(), LengthIs(100.0, Lengthd::Unit::None));
}

TEST(SVGLineElementTests, GenericAttributeMutationUpdatesTypedCoordinateAndSource) {
  auto fragment =
      instantiateSubtreeElementAs<SVGLineElement>(R"(<line x1="1" y1="2" x2="3" y2="4" />)");

  fragment->setAttribute("x2", " \t12px \n");
  EXPECT_THAT(fragment->x2(), LengthIs(12.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->getAttribute("x2"), testing::Optional(testing::StrEq(" \t12px \n")));
  EXPECT_THAT(fragment,
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 2), Vector2d(12, 4)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));

  fragment->setAttribute("x2", "bad");
  EXPECT_THAT(fragment->x2(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->getAttribute("x2"), testing::Optional(testing::StrEq("bad")));

  fragment->setAttribute("x2", "8px trailing");
  EXPECT_THAT(fragment->x2(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->getAttribute("x2"), testing::Optional(testing::StrEq("8px trailing")));

  // A vertical tab is not CSS white space.
  fragment->setAttribute("x2", "9\v");
  EXPECT_THAT(fragment->x2(), LengthIs(0.0, Lengthd::Unit::None));

  fragment->setAttribute("x2", "8px");
  EXPECT_THAT(fragment->x2(), LengthIs(8.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->getAttribute("x2"), testing::Optional(testing::StrEq("8px")));

  fragment->removeAttribute("x2");
  EXPECT_THAT(fragment->x2(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->getAttribute("x2"), Eq(std::nullopt));
  EXPECT_THAT(fragment,
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(1, 2), Vector2d(0, 4)),
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));
}

TEST(SVGLineElementTests, AttributeMutationAcceptsCssTokens) {
  auto fragment = instantiateSubtreeElementAs<SVGLineElement>(R"(<line x2="3" />)");

  fragment->setAttribute("x2", "9/**/");
  EXPECT_THAT(fragment->x2(), LengthIs(9.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->getAttribute("x2"), testing::Optional(ToStringIs("9/**/")));

  fragment->setAttribute("x2", "10\\px");
  EXPECT_THAT(fragment->x2(), LengthIs(10.0, Lengthd::Unit::Px));
  EXPECT_THAT(fragment->getAttribute("x2"), testing::Optional(ToStringIs("10\\px")));

  fragment->setAttribute("x2", "calc(5px + 6px)");
  EXPECT_THAT(fragment->x2(), LengthIs(11.0, Lengthd::Unit::Px));

  fragment->setAttribute("x2", "1/**/2");
  EXPECT_THAT(fragment->x2(), LengthIs(0.0, Lengthd::Unit::None));
  EXPECT_THAT(fragment->getAttribute("x2"), testing::Optional(ToStringIs("1/**/2")));
}

TEST(SVGLineElementTests, SourceEditOfCoordinateReportsOnlyInvalidValues) {
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><line x2="3"/></svg>)";
  const auto editX2 = [&](SVGDocument& document, std::string_view value) {
    const size_t start = document.source().find("3\"/>");
    return document.applySourceEdit(xml::XMLEditIntent{
        .range = {FileOffset::Offset(start), FileOffset::Offset(start + 1)},
        .replacement = std::string(value),
        .sourceVersion = document.sourceVersion(),
    });
  };

  SVGDocument valid = instantiateSubtree(kSource);
  const auto validResult = editX2(valid, "9/**/");
  EXPECT_TRUE(validResult.applied);
  EXPECT_THAT(validResult.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(valid.querySelector("line")->cast<SVGLineElement>().x2(),
              LengthIs(9.0, Lengthd::Unit::None));

  SVGDocument invalid = instantiateSubtree(kSource);
  const auto invalidResult = editX2(invalid, "9/**/9");
  EXPECT_TRUE(invalidResult.applied);
  EXPECT_THAT(invalidResult.diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(invalid.querySelector("line")->cast<SVGLineElement>().x2(),
              LengthIs(0.0, Lengthd::Unit::None));
}

/// @test A comment in one coordinate of an inserted line does not stop the ones after it.
TEST(SVGLineElementTests, SourceInsertionReadsEveryCoordinate) {
  constexpr std::string_view kReplaced = R"(<rect id="old"/>)";
  SVGDocument document = instantiateSubtree(kReplaced);
  const size_t start = document.source().find(kReplaced);
  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + kReplaced.size())},
      .replacement = R"(<line x1="1/**/" x2="9/**/" y2="5"/>)",
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));

  auto line = document.querySelector("line");
  ASSERT_TRUE(line.has_value());
  EXPECT_THAT(line->cast<SVGLineElement>().x1(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(line->cast<SVGLineElement>().x2(), LengthIs(9.0, Lengthd::Unit::None));
  EXPECT_THAT(line->cast<SVGLineElement>().y2(), LengthIs(5.0, Lengthd::Unit::None));
}

/**
 * Verify that computedSpline() produces a 2-point line segment (MoveTo + LineTo).
 */
TEST(SVGLineElementTests, ComputedSpline) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGLineElement>(  //
                  R"(<line x1="10" y1="20" x2="100" y2="50" />)"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(10, 20), Vector2d(100, 50)),  //
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));
}

/**
 * Verify that a degenerate line (start == end) still produces a valid spline.
 */
TEST(SVGLineElementTests, ComputedSplineDegenerate) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGLineElement>(  //
                  R"(<line x1="50" y1="50" x2="50" y2="50" />)"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(50, 50), Vector2d(50, 50)),  //
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));
}

/**
 * Verify that a line without attributes is a zero-length line at the origin, since the initial
 * value of its coordinates is 0. Square and round caps make such a line visible.
 */
TEST(SVGLineElementTests, ComputedSplineDefaults) {
  EXPECT_THAT(instantiateSubtreeElementAs<SVGLineElement>("<line />"),
              ComputedSplineIs(PointsAndCommandsAre(
                  ElementsAre(Vector2d(0, 0), Vector2d(0, 0)),  //
                  ElementsAre(Command{CommandType::MoveTo, 0}, Command{CommandType::LineTo, 1}))));
}

namespace {

/// Advances \p document to \p seconds and prepares it for rendering, which applies animation.
void PrepareAtTime(SVGDocument& document, double seconds) {
  document.setTime(seconds);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
}

}  // namespace

/// Computed coordinates apply the animation of the last render, and the authored getters keep the
/// base values.
TEST(SVGLineElementTests, ComputedCoordinatesApplyAnimation) {
  SVGDocument document = instantiateSubtree(R"(
    <line id="line" x1="1" y1="2" x2="4" y2="50%">
      <animate attributeName="x2" from="2" to="10" dur="2s"/>
      <set attributeName="y1" to="3" dur="2s"/>
    </line>)");
  const SVGLineElement line = document.querySelector("#line")->cast<SVGLineElement>();

  PrepareAtTime(document, 1);
  EXPECT_THAT(line.computedX1(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(line.computedY1(), LengthIs(3.0, Lengthd::Unit::None));
  EXPECT_THAT(line.computedX2(), LengthIs(testing::DoubleNear(6.0, 1e-12), Lengthd::Unit::None));
  EXPECT_THAT(line.computedY2(), LengthIs(50.0, Lengthd::Unit::Percent));
  EXPECT_THAT(line.y1(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(line.x2(), LengthIs(4.0, Lengthd::Unit::None));

  PrepareAtTime(document, 3);
  EXPECT_THAT(line.computedY1(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(line.computedX2(), LengthIs(4.0, Lengthd::Unit::None));
}

/// An animation between font-relative and absolute lengths is sampled with the element's own font
/// size, as the renderer samples it: halfway from 8px to 24px is 16px, where the default 16px font
/// size would give 20px.
TEST(SVGLineElementTests, ComputedCoordinatesUseElementFontSize) {
  SVGDocument document = instantiateSubtree(R"(
    <line id="line" x2="1em" style="font-size: 8px">
      <animate attributeName="x2" from="1em" to="24px" dur="2s"/>
    </line>)");
  const SVGLineElement line = document.querySelector("#line")->cast<SVGLineElement>();

  PrepareAtTime(document, 1);
  EXPECT_THAT(line.computedX2().toPixels(Box2d::WithSize(Vector2d(16, 16)),
                                         FontMetrics::DefaultsWithFontSize(8), Lengthd::Extent::X),
              testing::DoubleNear(16.0, 1e-9));
}

/// Without animation the computed coordinates are the authored coordinates, units included.
TEST(SVGLineElementTests, ComputedCoordinatesWithoutAnimation) {
  auto line = instantiateSubtreeElementAs<SVGLineElement>(R"(<line x1="1em" y1="2" x2="30%" />)");
  EXPECT_THAT(line->computedX1(), LengthIs(1.0, Lengthd::Unit::Em));
  EXPECT_THAT(line->computedY1(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(line->computedX2(), LengthIs(30.0, Lengthd::Unit::Percent));
  EXPECT_THAT(line->computedY2(), LengthIs(0.0, Lengthd::Unit::None));
}

}  // namespace donner::svg
