/**
 * Tests for AttributeParser: verifies that XML attributes are correctly parsed and applied
 * to SVG elements across all element types.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <optional>
#include <string>
#include <utility>

#include "donner/base/Length.h"
#include "donner/base/MathUtils.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/svg/SVGAElement.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGClipPathElement.h"
#include "donner/svg/SVGEllipseElement.h"
#include "donner/svg/SVGFilterElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGLineElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGMarkerElement.h"
#include "donner/svg/SVGMaskElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGPolylineElement.h"
#include "donner/svg/SVGRadialGradientElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStopElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGTextPathElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/animation/AnimateTransformComponent.h"
#include "donner/svg/components/animation/AnimateValueComponent.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/parser/SVGParser.h"

using testing::DoubleNear;
using testing::FloatNear;

namespace donner::svg::parser {

namespace {

SVGDocument ParseSVG(std::string_view input) {
  ParseWarningSink parseSink;
  auto maybeResult = SVGParser::ParseSVG(input, parseSink);
  EXPECT_THAT(maybeResult, NoParseError());
  return std::move(maybeResult).result();
}

SVGDocument ParseSVGExperimental(std::string_view input) {
  SVGParser::Options options;
  options.enableExperimental = true;
  ParseWarningSink parseSink;
  auto maybeResult = SVGParser::ParseSVG(input, parseSink, options);
  EXPECT_THAT(maybeResult, NoParseError());
  return std::move(maybeResult).result();
}

template <typename T>
T QueryElement(SVGDocument& document, const char* selector) {
  auto element = document.querySelector(selector);
  EXPECT_TRUE(element.has_value()) << "Missing: " << selector;
  return element->cast<T>();
}

template <typename T>
const T& QueryComponent(SVGDocument& document, const char* selector) {
  auto element = document.querySelector(selector);
  EXPECT_TRUE(element.has_value()) << "Missing: " << selector;
  return element->entityHandle().get<T>();
}

}  // namespace

// --- Circle attributes ---

TEST(AttributeParserTest, CircleAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <circle id="c" cx="25" cy="30" r="15"/>
    </svg>
  )");

  auto circle = QueryElement<SVGCircleElement>(document, "#c");
  EXPECT_EQ(circle.cx(), Lengthd(25));
  EXPECT_EQ(circle.cy(), Lengthd(30));
  EXPECT_EQ(circle.r(), Lengthd(15));
}

TEST(AttributeParserTest, CirclePercentageAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <circle id="c" cx="50%" cy="25%" r="10%"/>
    </svg>
  )");

  auto circle = QueryElement<SVGCircleElement>(document, "#c");
  EXPECT_EQ(circle.cx(), Lengthd(50, Lengthd::Unit::Percent));
  EXPECT_EQ(circle.cy(), Lengthd(25, Lengthd::Unit::Percent));
  EXPECT_EQ(circle.r(), Lengthd(10, Lengthd::Unit::Percent));
}

// --- Ellipse attributes ---

TEST(AttributeParserTest, EllipseAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <ellipse id="e" cx="50" cy="50" rx="30" ry="20"/>
    </svg>
  )");

  auto ellipse = QueryElement<SVGEllipseElement>(document, "#e");
  EXPECT_EQ(ellipse.cx(), Lengthd(50));
  EXPECT_EQ(ellipse.cy(), Lengthd(50));
  EXPECT_EQ(ellipse.rx(), Lengthd(30));
  EXPECT_EQ(ellipse.ry(), Lengthd(20));
}

// --- Rect attributes ---

TEST(AttributeParserTest, RectAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10" y="20" width="80" height="60"/>
    </svg>
  )");

  auto rect = QueryElement<SVGRectElement>(document, "#r");
  EXPECT_EQ(rect.x(), Lengthd(10));
  EXPECT_EQ(rect.y(), Lengthd(20));
  EXPECT_EQ(rect.width(), Lengthd(80));
  EXPECT_EQ(rect.height(), Lengthd(60));
}

TEST(AttributeParserTest, RectRoundedCorners) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="0" y="0" width="100" height="100" rx="5" ry="10"/>
    </svg>
  )");

  auto rect = QueryElement<SVGRectElement>(document, "#r");
  ASSERT_TRUE(rect.rx().has_value());
  EXPECT_EQ(rect.rx().value(), Lengthd(5));
  ASSERT_TRUE(rect.ry().has_value());
  EXPECT_EQ(rect.ry().value(), Lengthd(10));
}

TEST(AttributeParserTest, RectNoRoundedCorners) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="0" y="0" width="100" height="100"/>
    </svg>
  )");

  auto rect = QueryElement<SVGRectElement>(document, "#r");
  EXPECT_FALSE(rect.rx().has_value());
  EXPECT_FALSE(rect.ry().has_value());
}

// --- Line attributes ---

TEST(AttributeParserTest, LineAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <line id="l" x1="10" y1="20" x2="90" y2="80"/>
    </svg>
  )");

  auto line = QueryElement<SVGLineElement>(document, "#l");
  EXPECT_EQ(line.x1(), Lengthd(10));
  EXPECT_EQ(line.y1(), Lengthd(20));
  EXPECT_EQ(line.x2(), Lengthd(90));
  EXPECT_EQ(line.y2(), Lengthd(80));
}

// --- Linear gradient attributes ---

TEST(AttributeParserTest, LinearGradientAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <linearGradient id="g" x1="0%" y1="0%" x2="100%" y2="100%">
          <stop offset="0" stop-color="red"/>
        </linearGradient>
      </defs>
    </svg>
  )");

  auto gradient = QueryElement<SVGLinearGradientElement>(document, "#g");
  ASSERT_TRUE(gradient.x1().has_value());
  EXPECT_EQ(gradient.x1().value(), Lengthd(0, Lengthd::Unit::Percent));
  ASSERT_TRUE(gradient.x2().has_value());
  EXPECT_EQ(gradient.x2().value(), Lengthd(100, Lengthd::Unit::Percent));
}

TEST(AttributeParserTest, LinearGradientCommonAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <defs>
        <linearGradient id="base">
          <stop offset="0" stop-color="red"/>
        </linearGradient>
        <linearGradient id="g" gradientUnits="userSpaceOnUse" spreadMethod="reflect"
                        xlink:href="#base"/>
      </defs>
    </svg>
  )");

  auto gradient = QueryElement<SVGLinearGradientElement>(document, "#g");
  EXPECT_EQ(gradient.gradientUnits(), GradientUnits::UserSpaceOnUse);
  EXPECT_EQ(gradient.spreadMethod(), GradientSpreadMethod::Reflect);
  ASSERT_TRUE(gradient.href().has_value());
  EXPECT_EQ(gradient.href().value(), "#base");
}

// --- Radial gradient attributes ---

TEST(AttributeParserTest, RadialGradientAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <radialGradient id="g" cx="50%" cy="50%" r="40%" fx="30%" fy="30%">
          <stop offset="0" stop-color="white"/>
        </radialGradient>
      </defs>
    </svg>
  )");

  auto gradient = QueryElement<SVGRadialGradientElement>(document, "#g");
  ASSERT_TRUE(gradient.cx().has_value());
  EXPECT_EQ(gradient.cx().value(), Lengthd(50, Lengthd::Unit::Percent));
  ASSERT_TRUE(gradient.r().has_value());
  EXPECT_EQ(gradient.r().value(), Lengthd(40, Lengthd::Unit::Percent));
  ASSERT_TRUE(gradient.fx().has_value());
  EXPECT_EQ(gradient.fx().value(), Lengthd(30, Lengthd::Unit::Percent));
  ASSERT_TRUE(gradient.fy().has_value());
  EXPECT_EQ(gradient.fy().value(), Lengthd(30, Lengthd::Unit::Percent));
}

// --- Stop attributes ---

TEST(AttributeParserTest, StopOffsetNumber) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <linearGradient id="g">
          <stop id="s" offset="0.5" stop-color="red"/>
        </linearGradient>
      </defs>
    </svg>
  )");

  auto stop = QueryElement<SVGStopElement>(document, "#s");
  EXPECT_THAT(stop.offset(), FloatNear(0.5f, 0.001f));
}

TEST(AttributeParserTest, StopOffsetPercent) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <linearGradient id="g">
          <stop id="s" offset="75%" stop-color="blue"/>
        </linearGradient>
      </defs>
    </svg>
  )");

  auto stop = QueryElement<SVGStopElement>(document, "#s");
  EXPECT_THAT(stop.offset(), FloatNear(0.75f, 0.001f));
}

TEST(AttributeParserTest, StopOffsetClamped) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <linearGradient id="g">
          <stop id="s1" offset="2.0" stop-color="red"/>
          <stop id="s2" offset="-1.0" stop-color="blue"/>
        </linearGradient>
      </defs>
    </svg>
  )");

  auto stop1 = QueryElement<SVGStopElement>(document, "#s1");
  EXPECT_THAT(stop1.offset(), FloatNear(1.0f, 0.001f));

  auto stop2 = QueryElement<SVGStopElement>(document, "#s2");
  EXPECT_THAT(stop2.offset(), FloatNear(0.0f, 0.001f));
}

// --- Filter attributes ---

TEST(AttributeParserTest, FilterAttributes) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <filter id="f" x="-20%" y="-20%" width="140%" height="140%">
          <feGaussianBlur stdDeviation="5"/>
        </filter>
      </defs>
    </svg>
  )");

  auto filter = QueryElement<SVGFilterElement>(document, "#f");
  EXPECT_EQ(filter.x(), Lengthd(-20, Lengthd::Unit::Percent));
  EXPECT_EQ(filter.y(), Lengthd(-20, Lengthd::Unit::Percent));
  EXPECT_EQ(filter.width(), Lengthd(140, Lengthd::Unit::Percent));
  EXPECT_EQ(filter.height(), Lengthd(140, Lengthd::Unit::Percent));
}

TEST(AttributeParserTest, FilterCommonAttributes) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <filter id="base">
          <feGaussianBlur stdDeviation="1"/>
        </filter>
        <filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="objectBoundingBox"
                href="#base"/>
      </defs>
    </svg>
  )");

  auto filter = QueryElement<SVGFilterElement>(document, "#f");
  EXPECT_EQ(filter.filterUnits(), FilterUnits::UserSpaceOnUse);
  EXPECT_EQ(filter.primitiveUnits(), PrimitiveUnits::ObjectBoundingBox);
  ASSERT_TRUE(filter.href().has_value());
  EXPECT_EQ(filter.href().value(), "#base");
}

// --- Image attributes ---

TEST(AttributeParserTest, ImageAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         viewBox="0 0 100 100">
      <image id="img" x="10" y="20" width="80" height="60" href="test.png"/>
    </svg>
  )");

  auto image = QueryElement<SVGImageElement>(document, "#img");
  EXPECT_EQ(image.x(), Lengthd(10));
  EXPECT_EQ(image.y(), Lengthd(20));
  ASSERT_TRUE(image.width().has_value());
  EXPECT_EQ(image.width().value(), Lengthd(80));
  ASSERT_TRUE(image.height().has_value());
  EXPECT_EQ(image.height().value(), Lengthd(60));
  EXPECT_EQ(image.href(), "test.png");
}

TEST(AttributeParserTest, ImagePreserveAspectRatio) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <image id="img" width="80" height="60" href="test.png"
             preserveAspectRatio="none"/>
    </svg>
  )");

  auto image = QueryElement<SVGImageElement>(document, "#img");
  EXPECT_EQ(image.preserveAspectRatio(), PreserveAspectRatio::None());
}

// --- Use element attributes ---

TEST(AttributeParserTest, UseAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <rect id="template" width="50" height="50"/>
      </defs>
      <use id="u" x="10" y="20" href="#template"/>
    </svg>
  )");

  auto use = QueryElement<SVGUseElement>(document, "#u");
  EXPECT_EQ(use.x(), Lengthd(10));
  EXPECT_EQ(use.y(), Lengthd(20));
  EXPECT_EQ(use.href(), "#template");
}

// --- ClipPath attributes ---

TEST(AttributeParserTest, ClipPathUnitsUserSpaceOnUse) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <clipPath id="cp" clipPathUnits="userSpaceOnUse">
          <rect width="50" height="50"/>
        </clipPath>
      </defs>
    </svg>
  )");

  auto clipPath = QueryElement<SVGClipPathElement>(document, "#cp");
  EXPECT_EQ(clipPath.clipPathUnits(), ClipPathUnits::UserSpaceOnUse);
}

TEST(AttributeParserTest, ClipPathUnitsObjectBoundingBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <clipPath id="cp" clipPathUnits="objectBoundingBox">
          <rect width="1" height="1"/>
        </clipPath>
      </defs>
    </svg>
  )");

  auto clipPath = QueryElement<SVGClipPathElement>(document, "#cp");
  EXPECT_EQ(clipPath.clipPathUnits(), ClipPathUnits::ObjectBoundingBox);
}

// --- Mask attributes ---

TEST(AttributeParserTest, MaskUnitsAndInvalidValues) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <mask id="valid" x="1" y="2" width="3" height="4" maskUnits="userSpaceOnUse"
              maskContentUnits="objectBoundingBox"/>
        <mask id="content-user" maskContentUnits="userSpaceOnUse"/>
        <mask id="invalid" maskUnits="bad" maskContentUnits="bad"/>
      </defs>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  auto valid = QueryElement<SVGMaskElement>(document, "#valid");
  EXPECT_EQ(valid.x(), Lengthd(1));
  EXPECT_EQ(valid.y(), Lengthd(2));
  EXPECT_EQ(valid.width(), Lengthd(3));
  EXPECT_EQ(valid.height(), Lengthd(4));
  EXPECT_EQ(valid.maskUnits(), MaskUnits::UserSpaceOnUse);
  EXPECT_EQ(valid.maskContentUnits(), MaskContentUnits::ObjectBoundingBox);

  auto contentUser = QueryElement<SVGMaskElement>(document, "#content-user");
  EXPECT_EQ(contentUser.maskContentUnits(), MaskContentUnits::UserSpaceOnUse);

  auto invalid = QueryElement<SVGMaskElement>(document, "#invalid");
  EXPECT_EQ(invalid.maskUnits(), MaskUnits::ObjectBoundingBox);
  EXPECT_EQ(invalid.maskContentUnits(), MaskContentUnits::UserSpaceOnUse);
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid maskUnits value"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(
                  &ParseDiagnostic::reason, testing::HasSubstr("Invalid maskContentUnits value"))));
}

// --- Pattern attributes ---

TEST(AttributeParserTest, PatternAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <pattern id="p" x="0" y="0" width="20" height="20"
                 patternUnits="userSpaceOnUse">
          <rect width="10" height="10" fill="red"/>
        </pattern>
      </defs>
    </svg>
  )");

  auto pattern = QueryElement<SVGPatternElement>(document, "#p");
  EXPECT_EQ(pattern.x(), Lengthd(0));
  EXPECT_EQ(pattern.y(), Lengthd(0));
  ASSERT_TRUE(pattern.width().has_value());
  EXPECT_EQ(pattern.width().value(), Lengthd(20));
  ASSERT_TRUE(pattern.height().has_value());
  EXPECT_EQ(pattern.height().value(), Lengthd(20));
  EXPECT_EQ(pattern.patternUnits(), PatternUnits::UserSpaceOnUse);
}

TEST(AttributeParserTest, PatternCommonAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <pattern id="base" width="10" height="10"/>
        <pattern id="p" width="20" height="20" viewBox="0 0 20 20"
                 preserveAspectRatio="xMaxYMin slice"
                 patternContentUnits="objectBoundingBox" href="#base"/>
      </defs>
    </svg>
  )");

  auto pattern = QueryElement<SVGPatternElement>(document, "#p");
  EXPECT_EQ(pattern.patternContentUnits(), PatternContentUnits::ObjectBoundingBox);
  EXPECT_EQ(pattern.preserveAspectRatio(),
            (PreserveAspectRatio{PreserveAspectRatio::Align::XMaxYMin,
                                 PreserveAspectRatio::MeetOrSlice::Slice}));
  ASSERT_TRUE(pattern.href().has_value());
  EXPECT_EQ(pattern.href().value(), "#base");
}

// --- Marker attributes ---

TEST(AttributeParserTest, MarkerAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <marker id="m" markerWidth="12" markerHeight="8" refX="6" refY="4">
          <path d="M0,0 L12,4 L0,8 Z"/>
        </marker>
      </defs>
    </svg>
  )");

  auto marker = QueryElement<SVGMarkerElement>(document, "#m");
  EXPECT_THAT(marker.markerWidth(), LengthIs(DoubleNear(12.0, 0.001), Lengthd::Unit::None));
  EXPECT_THAT(marker.markerHeight(), LengthIs(DoubleNear(8.0, 0.001), Lengthd::Unit::None));
  EXPECT_THAT(marker.refX(), LengthIs(DoubleNear(6.0, 0.001), Lengthd::Unit::None));
  EXPECT_THAT(marker.refY(), LengthIs(DoubleNear(4.0, 0.001), Lengthd::Unit::None));
}

TEST(AttributeParserTest, MarkerLengthAttributesWithUnits) {
  // markerWidth/markerHeight/refX/refY accept length units, including percentages (which resolve
  // against the referencing element's viewport at render time).
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <defs>
        <marker id="m" markerWidth="10%" markerHeight="20%" refX="5%" refY="10px">
          <path d="M0,0 L12,4 L0,8 Z"/>
        </marker>
      </defs>
    </svg>
  )");

  auto marker = QueryElement<SVGMarkerElement>(document, "#m");
  EXPECT_THAT(marker.markerWidth(), LengthIs(DoubleNear(10.0, 0.001), Lengthd::Unit::Percent));
  EXPECT_THAT(marker.markerHeight(), LengthIs(DoubleNear(20.0, 0.001), Lengthd::Unit::Percent));
  EXPECT_THAT(marker.refX(), LengthIs(DoubleNear(5.0, 0.001), Lengthd::Unit::Percent));
  EXPECT_THAT(marker.refY(), LengthIs(DoubleNear(10.0, 0.001), Lengthd::Unit::Px));
}

TEST(AttributeParserTest, MarkerRefKeywords) {
  // SVG2: refX accepts left/center/right and refY accepts top/center/bottom, each
  // resolving to a percentage of the marker viewport (0%/50%/100%).
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <marker id="lt" refX="left" refY="top"><path d="M0,0Z"/></marker>
        <marker id="cc" refX="center" refY="center"><path d="M0,0Z"/></marker>
        <marker id="rb" refX="right" refY="bottom"><path d="M0,0Z"/></marker>
      </defs>
    </svg>
  )");

  auto lt = QueryElement<SVGMarkerElement>(document, "#lt");
  EXPECT_THAT(lt.refX(), LengthIs(DoubleNear(0.0, 0.001), Lengthd::Unit::Percent));
  EXPECT_THAT(lt.refY(), LengthIs(DoubleNear(0.0, 0.001), Lengthd::Unit::Percent));

  auto cc = QueryElement<SVGMarkerElement>(document, "#cc");
  EXPECT_THAT(cc.refX(), LengthIs(DoubleNear(50.0, 0.001), Lengthd::Unit::Percent));
  EXPECT_THAT(cc.refY(), LengthIs(DoubleNear(50.0, 0.001), Lengthd::Unit::Percent));

  auto rb = QueryElement<SVGMarkerElement>(document, "#rb");
  EXPECT_THAT(rb.refX(), LengthIs(DoubleNear(100.0, 0.001), Lengthd::Unit::Percent));
  EXPECT_THAT(rb.refY(), LengthIs(DoubleNear(100.0, 0.001), Lengthd::Unit::Percent));
}

TEST(AttributeParserTest, MarkerCommonAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <marker id="m" viewBox="0 0 12 8" preserveAspectRatio="xMinYMax meet"
                markerUnits="userSpaceOnUse" orient="auto-start-reverse">
          <path d="M0,0 L12,4 L0,8 Z"/>
        </marker>
      </defs>
    </svg>
  )");

  auto marker = QueryElement<SVGMarkerElement>(document, "#m");
  EXPECT_EQ(marker.markerUnits(), MarkerUnits::UserSpaceOnUse);
  EXPECT_EQ(marker.orient(), MarkerOrient::AutoStartReverse());
  EXPECT_EQ(marker.preserveAspectRatio(),
            (PreserveAspectRatio{PreserveAspectRatio::Align::XMinYMax,
                                 PreserveAspectRatio::MeetOrSlice::Meet}));
}

// --- viewBox attribute ---

// SVG 2 parses these attributes as CSS values, so white space around the value is allowed.
TEST(AttributeParserTest, SurroundingWhitespace) {
  ParseWarningSink warnings;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox=" 0 0 10 20 "
         preserveAspectRatio=" none slice ">
      <linearGradient id="linear" x1=" 1 " x2=" 2px " gradientUnits=" userSpaceOnUse "
                      spreadMethod=" reflect "><stop id="stop" offset=" 50% "/></linearGradient>
      <pattern id="pattern" width=" 5 " patternUnits=" userSpaceOnUse "
               patternContentUnits=" objectBoundingBox "/>
      <clipPath id="clip" clipPathUnits=" objectBoundingBox "/>
      <mask id="mask" maskUnits=" userSpaceOnUse " maskContentUnits=" objectBoundingBox "/>
      <marker id="marker" refX=" center " refY=" 4 " markerWidth=" 6 " orient=" 90deg "
              markerUnits=" userSpaceOnUse "/>
      <marker id="auto" orient=" auto-start-reverse "/>
      <path id="path" d="M0 0H10" pathLength=" 30 "/>
      <text id="text" textLength=" 40 " lengthAdjust=" spacingAndGlyphs ">a</text>
      <text><textPath id="textPath" href="#path" method=" stretch " side=" right "
                      spacing=" auto " startOffset=" 5 ">b</textPath></text>
    </svg>)",
                                           warnings);
  ASSERT_THAT(maybeDocument, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  SVGDocument document = std::move(maybeDocument).result();

  EXPECT_THAT(document.svgElement().viewBox(), testing::Optional(Box2d({0, 0}, {10, 20})));
  EXPECT_THAT(document.svgElement().getAttribute("viewBox"),
              testing::Optional(RcString(" 0 0 10 20 ")));
  EXPECT_THAT(document.svgElement().preserveAspectRatio(),
              testing::Eq(PreserveAspectRatio{PreserveAspectRatio::Align::None,
                                              PreserveAspectRatio::MeetOrSlice::Slice}));

  auto linear = QueryElement<SVGLinearGradientElement>(document, "#linear");
  EXPECT_THAT(linear.x1(), testing::Optional(Lengthd(1)));
  EXPECT_THAT(linear.x2(), testing::Optional(Lengthd(2, Lengthd::Unit::Px)));
  EXPECT_THAT(linear.gradientUnits(), testing::Eq(GradientUnits::UserSpaceOnUse));
  EXPECT_THAT(linear.spreadMethod(), testing::Eq(GradientSpreadMethod::Reflect));
  EXPECT_THAT(QueryElement<SVGStopElement>(document, "#stop").offset(), FloatNear(0.5f, 1e-6f));

  auto pattern = QueryElement<SVGPatternElement>(document, "#pattern");
  EXPECT_THAT(pattern.width(), testing::Optional(Lengthd(5)));
  EXPECT_THAT(pattern.patternUnits(), testing::Eq(PatternUnits::UserSpaceOnUse));
  EXPECT_THAT(pattern.patternContentUnits(), testing::Eq(PatternContentUnits::ObjectBoundingBox));
  EXPECT_THAT(QueryElement<SVGClipPathElement>(document, "#clip").clipPathUnits(),
              testing::Eq(ClipPathUnits::ObjectBoundingBox));
  auto mask = QueryElement<SVGMaskElement>(document, "#mask");
  EXPECT_THAT(mask.maskUnits(), testing::Eq(MaskUnits::UserSpaceOnUse));
  EXPECT_THAT(mask.maskContentUnits(), testing::Eq(MaskContentUnits::ObjectBoundingBox));

  auto marker = QueryElement<SVGMarkerElement>(document, "#marker");
  EXPECT_THAT(marker.refX(), testing::Eq(Lengthd(50, Lengthd::Unit::Percent)));
  EXPECT_THAT(marker.refY(), testing::Eq(Lengthd(4)));
  EXPECT_THAT(marker.markerWidth(), testing::Eq(Lengthd(6)));
  EXPECT_THAT(marker.markerUnits(), testing::Eq(MarkerUnits::UserSpaceOnUse));
  EXPECT_THAT(marker.orient(),
              testing::Eq(MarkerOrient::AngleRadians(MathConstants<double>::kHalfPi)));
  EXPECT_THAT(QueryElement<SVGMarkerElement>(document, "#auto").orient(),
              testing::Eq(MarkerOrient::AutoStartReverse()));

  EXPECT_THAT(QueryElement<SVGPathElement>(document, "#path").pathLength(),
              testing::Optional(30.0));
  auto text = QueryElement<SVGTextElement>(document, "#text");
  EXPECT_THAT(text.textLength(), testing::Optional(Lengthd(40)));
  EXPECT_THAT(text.lengthAdjust(), testing::Eq(LengthAdjust::SpacingAndGlyphs));
  const auto& textPath = QueryComponent<components::TextPathComponent>(document, "#textPath");
  EXPECT_THAT(textPath.method, testing::Eq(components::TextPathMethod::Stretch));
  EXPECT_THAT(textPath.side, testing::Eq(components::TextPathSide::Right));
  EXPECT_THAT(textPath.spacing, testing::Eq(components::TextPathSpacing::Auto));
  EXPECT_THAT(textPath.startOffset, testing::Optional(Lengthd(5)));
}

/// @test Attributes with a CSS grammar accept comments between their tokens.
TEST(AttributeParserTest, CssComments) {
  ParseWarningSink warnings;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="/* a */0 0/**/10,/* , */20/**/"
         preserveAspectRatio="none/**/slice">
      <linearGradient id="linear" x1="/**/1" x2=" 2px /* ) */ " y2="calc(1px + 2px)/**/"
                      gradientUnits="/* a */ userSpaceOnUse/* b */"
                      spreadMethod="reflect/**/"><stop id="stop" offset="50%/**/"/></linearGradient>
      <pattern id="pattern" width="5/**/" patternUnits="userSpaceOnUse/**/"/>
      <marker id="marker" refX="center/**/" refY="/**/4" markerWidth="6/**/" orient="/**/90deg/**/"
              markerUnits="userSpaceOnUse/**/"/>
      <marker id="auto" orient="auto-start-reverse/**/"/>
      <path id="path" d="M0 0H10" pathLength="30/**/"/>
      <line id="line" x2="9/* open"/>
      <polygon id="polygon" points="0/**/0/* , */8,/**/0 8 8/**/"/>
      <polyline id="polyline" points="1 2/* 3 4"/>
      <text id="text" textLength="40/**/" lengthAdjust="spacingAndGlyphs/**/">a</text>
      <text><textPath id="textPath" href="#path" method="stretch/**/" side="right/**/"
                      spacing="auto/**/" startOffset="5/**/">b</textPath></text>
    </svg>)",
                                           warnings);
  ASSERT_THAT(maybeDocument, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  SVGDocument document = std::move(maybeDocument).result();

  EXPECT_THAT(document.svgElement().viewBox(), testing::Optional(Box2d({0, 0}, {10, 20})));
  EXPECT_THAT(document.svgElement().preserveAspectRatio(),
              testing::Eq(PreserveAspectRatio{PreserveAspectRatio::Align::None,
                                              PreserveAspectRatio::MeetOrSlice::Slice}));

  auto linear = QueryElement<SVGLinearGradientElement>(document, "#linear");
  EXPECT_THAT(linear.x1(), testing::Optional(Lengthd(1)));
  EXPECT_THAT(linear.x2(), testing::Optional(Lengthd(2, Lengthd::Unit::Px)));
  EXPECT_THAT(linear.y2(), testing::Optional(Lengthd(3, Lengthd::Unit::Px)));
  EXPECT_THAT(linear.gradientUnits(), testing::Eq(GradientUnits::UserSpaceOnUse));
  EXPECT_THAT(linear.spreadMethod(), testing::Eq(GradientSpreadMethod::Reflect));
  EXPECT_THAT(QueryElement<SVGStopElement>(document, "#stop").offset(), FloatNear(0.5f, 1e-6f));

  auto pattern = QueryElement<SVGPatternElement>(document, "#pattern");
  EXPECT_THAT(pattern.width(), testing::Optional(Lengthd(5)));
  EXPECT_THAT(pattern.patternUnits(), testing::Eq(PatternUnits::UserSpaceOnUse));

  auto marker = QueryElement<SVGMarkerElement>(document, "#marker");
  EXPECT_THAT(marker.refX(), testing::Eq(Lengthd(50, Lengthd::Unit::Percent)));
  EXPECT_THAT(marker.refY(), testing::Eq(Lengthd(4)));
  EXPECT_THAT(marker.markerWidth(), testing::Eq(Lengthd(6)));
  EXPECT_THAT(marker.markerUnits(), testing::Eq(MarkerUnits::UserSpaceOnUse));
  EXPECT_THAT(marker.orient(),
              testing::Eq(MarkerOrient::AngleRadians(MathConstants<double>::kHalfPi)));
  EXPECT_THAT(QueryElement<SVGMarkerElement>(document, "#auto").orient(),
              testing::Eq(MarkerOrient::AutoStartReverse()));

  EXPECT_THAT(QueryElement<SVGPathElement>(document, "#path").pathLength(),
              testing::Optional(30.0));
  EXPECT_THAT(QueryElement<SVGLineElement>(document, "#line").x2(), testing::Eq(Lengthd(9)));
  EXPECT_THAT(QueryElement<SVGPolygonElement>(document, "#polygon").points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 8)));
  EXPECT_THAT(QueryElement<SVGPolylineElement>(document, "#polyline").points(),
              testing::ElementsAre(Vector2d(1, 2)));

  auto text = QueryElement<SVGTextElement>(document, "#text");
  EXPECT_THAT(text.textLength(), testing::Optional(Lengthd(40)));
  EXPECT_THAT(text.lengthAdjust(), testing::Eq(LengthAdjust::SpacingAndGlyphs));
  const auto& textPath = QueryComponent<components::TextPathComponent>(document, "#textPath");
  EXPECT_THAT(textPath.method, testing::Eq(components::TextPathMethod::Stretch));
  EXPECT_THAT(textPath.side, testing::Eq(components::TextPathSide::Right));
  EXPECT_THAT(textPath.spacing, testing::Eq(components::TextPathSpacing::Auto));
  EXPECT_THAT(textPath.startOffset, testing::Optional(Lengthd(5)));
}

/// @test Attributes that hold numbers accept CSS math functions, in the markup and in an edit.
TEST(AttributeParserTest, MathFunctionsInNumberAttributes) {
  ParseWarningSink warnings;
  auto maybeDocument = SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 calc(4 + 4) 9">
      <linearGradient><stop id="stop" offset="calc(20% + 30%)"/></linearGradient>
      <path id="path" d="M0 0H10" pathLength="calc(10 + 20)"/>
      <polygon id="polygon" points="0 0 calc(4 + 4) 0 8 8"/>
      <polyline id="polyline" points="1 calc(1 + 1)"/>
    </svg>)svg",
                                           warnings);
  ASSERT_THAT(maybeDocument, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  SVGDocument document = std::move(maybeDocument).result();
  auto svg = document.svgElement();
  auto stop = QueryElement<SVGStopElement>(document, "#stop");
  auto path = QueryElement<SVGPathElement>(document, "#path");
  auto polygon = QueryElement<SVGPolygonElement>(document, "#polygon");

  EXPECT_THAT(svg.viewBox(), testing::Optional(Box2d({0, 0}, {8, 9})));
  EXPECT_THAT(stop.offset(), FloatNear(0.5f, 1e-6f));
  EXPECT_THAT(path.pathLength(), testing::Optional(30.0));
  EXPECT_THAT(polygon.points(),
              testing::ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 8)));
  EXPECT_THAT(QueryElement<SVGPolylineElement>(document, "#polyline").points(),
              testing::ElementsAre(Vector2d(1, 2)));

  svg.setAttribute("viewBox", "0 0 calc(2 * 3) 7");
  stop.setAttribute("offset", "calc(1 / 4)");
  path.setAttribute("pathLength", "calc(10 - 20)");
  polygon.setAttribute("points", "calc(1) 2");

  EXPECT_THAT(svg.viewBox(), testing::Optional(Box2d({0, 0}, {6, 7})));
  EXPECT_THAT(stop.offset(), FloatNear(0.25f, 1e-6f));
  EXPECT_THAT(path.pathLength(), testing::Optional(0.0));
  EXPECT_THAT(polygon.points(), testing::ElementsAre(Vector2d(1, 2)));
}

/// @test Attributes with a CSS grammar accept escapes in keywords and units.
TEST(AttributeParserTest, CssEscapes) {
  ParseWarningSink warnings;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" preserveAspectRatio="n\6f ne \73 lice">
      <linearGradient id="linear" gradientUnits="userSpace\4fnUse"/>
      <marker id="marker" refX="c\65nter" orient="\61uto"/>
      <line id="line" x2="9\px" y2="9\70 x/**/"/>
      <text><textPath id="textPath" href="#path" method="stretc\h">b</textPath></text>
    </svg>)",
                                           warnings);
  ASSERT_THAT(maybeDocument, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());
  SVGDocument document = std::move(maybeDocument).result();

  EXPECT_THAT(document.svgElement().preserveAspectRatio(),
              testing::Eq(PreserveAspectRatio{PreserveAspectRatio::Align::None,
                                              PreserveAspectRatio::MeetOrSlice::Slice}));
  EXPECT_THAT(QueryElement<SVGLinearGradientElement>(document, "#linear").gradientUnits(),
              testing::Eq(GradientUnits::UserSpaceOnUse));
  auto marker = QueryElement<SVGMarkerElement>(document, "#marker");
  EXPECT_THAT(marker.refX(), testing::Eq(Lengthd(50, Lengthd::Unit::Percent)));
  EXPECT_THAT(marker.orient(), testing::Eq(MarkerOrient::Auto()));
  auto line = QueryElement<SVGLineElement>(document, "#line");
  EXPECT_THAT(line.x2(), testing::Eq(Lengthd(9, Lengthd::Unit::Px)));
  EXPECT_THAT(line.y2(), testing::Eq(Lengthd(9, Lengthd::Unit::Px)));
  EXPECT_THAT(QueryComponent<components::TextPathComponent>(document, "#textPath").method,
              testing::Eq(components::TextPathMethod::Stretch));
}

/// @test A comment ends a token, and an escaped digit is part of an identifier, not a number.
TEST(AttributeParserTest, CssCommentsDoNotJoinTokens) {
  ParseWarningSink warnings;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 \38  8">
      <linearGradient id="linear" x1="10/**/px" x2="1/**/2" y1="/**/"
                      gradientUnits="userSpace/**/OnUse"/>
      <path id="path" d="M0 0H10" pathLength="3/**/0"/>
    </svg>)",
                                           warnings);
  ASSERT_THAT(maybeDocument, NoParseError());
  EXPECT_THAT(warnings.warnings(), testing::SizeIs(6));
  SVGDocument document = std::move(maybeDocument).result();

  EXPECT_THAT(document.svgElement().viewBox(), testing::Eq(std::nullopt));
  auto linear = QueryElement<SVGLinearGradientElement>(document, "#linear");
  EXPECT_THAT(linear.x1(), testing::Eq(std::nullopt));
  EXPECT_THAT(linear.x2(), testing::Eq(std::nullopt));
  EXPECT_THAT(linear.y1(), testing::Eq(std::nullopt));
  EXPECT_THAT(linear.gradientUnits(), testing::Eq(GradientUnits::ObjectBoundingBox));
  EXPECT_THAT(QueryElement<SVGPathElement>(document, "#path").pathLength(),
              testing::Eq(std::nullopt));
}

/// @test An edit reads the attribute as the parser does, and getAttribute() returns its text.
TEST(AttributeParserTest, CssTokensInAttributeEdits) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg"><linearGradient id="linear"/></svg>)");
  auto svg = document.svgElement();
  auto linear = QueryElement<SVGLinearGradientElement>(document, "#linear");

  svg.setAttribute("viewBox", "0 0/**/8 9");
  linear.setAttribute("x1", "/**/7px");
  linear.setAttribute("gradientUnits", "userSpace\\4fnUse/**/");

  EXPECT_THAT(svg.viewBox(), testing::Optional(Box2d({0, 0}, {8, 9})));
  EXPECT_THAT(linear.x1(), testing::Optional(Lengthd(7, Lengthd::Unit::Px)));
  EXPECT_THAT(linear.gradientUnits(), testing::Eq(GradientUnits::UserSpaceOnUse));
  EXPECT_THAT(svg.getAttribute("viewBox"), testing::Optional(ToStringIs("0 0/**/8 9")));
  EXPECT_THAT(linear.getAttribute("x1"), testing::Optional(ToStringIs("/**/7px")));
  EXPECT_THAT(linear.getAttribute("gradientUnits"),
              testing::Optional(ToStringIs("userSpace\\4fnUse/**/")));
}

/// @test Filter attributes read comments, escapes and white space like the other attributes with a
/// CSS grammar.
TEST(AttributeParserTest, CssTokensInFilterAttributes) {
  SVGDocument document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter id="filter" filterUnits="/**/userSpaceOnUse" primitiveUnits="\6f bjectBoundingBox"
              color-interpolation-filters="sRGB/**/">
        <feGaussianBlur id="blur" stdDeviation=" 2/**/3 " edgeMode="wr\61p/**/"/>
        <feGaussianBlur id="invalid" stdDeviation="2/**/3/**/4" edgeMode="wr/**/ap"/>
        <feComposite id="composite" operator="\61rithmetic" k1="/**/1" k2="2/* open"/>
        <feBlend id="blend" mode="/* a */ screen "/>
        <feOffset id="offset" dx="/**/3" dy=" 4 "/>
      </filter>
    </svg>)");

  const auto& filter = QueryComponent<components::FilterComponent>(document, "#filter");
  EXPECT_THAT(filter.filterUnits, testing::Optional(FilterUnits::UserSpaceOnUse));
  EXPECT_THAT(filter.primitiveUnits, testing::Optional(PrimitiveUnits::ObjectBoundingBox));
  EXPECT_THAT(filter.colorInterpolationFilters, testing::Optional(ColorInterpolationFilters::SRGB));
  const auto& blur = QueryComponent<components::FEGaussianBlurComponent>(document, "#blur");
  EXPECT_THAT((std::array{blur.stdDeviationX, blur.stdDeviationY}), testing::ElementsAre(2, 3));
  EXPECT_THAT(blur.edgeMode, testing::Eq(FilterEdgeMode::Wrap));
  const auto& invalid = QueryComponent<components::FEGaussianBlurComponent>(document, "#invalid");
  EXPECT_THAT((std::array{invalid.stdDeviationX, invalid.stdDeviationY}),
              testing::ElementsAre(0, 0));
  EXPECT_THAT(invalid.edgeMode, testing::Eq(FilterEdgeMode::None));
  const auto& composite = QueryComponent<components::FECompositeComponent>(document, "#composite");
  EXPECT_THAT(composite.op, testing::Eq(CompositeOperator::Arithmetic));
  EXPECT_THAT((std::array{composite.k1, composite.k2}), testing::ElementsAre(1, 2));
  EXPECT_THAT(QueryComponent<components::FEBlendComponent>(document, "#blend").mode,
              testing::Eq(MixBlendMode::Screen));
  const auto& offset = QueryComponent<components::FEOffsetComponent>(document, "#offset");
  EXPECT_THAT((std::array{offset.dx, offset.dy}), testing::ElementsAre(3, 4));
}

/// @test Vertical tab is not CSS white space. XML text cannot hold one, so it only arrives in a
/// document that was built from nodes.
TEST(AttributeParserTest, SurroundingVerticalTabIsInvalid) {
  xml::XMLDocument tree;
  auto svg = xml::XMLNode::CreateElementNode(tree, "svg");
  svg.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  svg.setAttribute("viewBox", "0 0 1 1\v");
  tree.root().appendChild(svg);
  auto gradient = xml::XMLNode::CreateElementNode(tree, "linearGradient");
  gradient.setAttribute("id", "linear");
  gradient.setAttribute("x1", "1\v");
  gradient.setAttribute("gradientUnits", "userSpaceOnUse\v");
  svg.appendChild(gradient);

  ParseWarningSink warnings;
  auto maybeDocument = SVGParser::ParseXMLDocument(std::move(tree), warnings);
  ASSERT_THAT(maybeDocument, NoParseError());
  SVGDocument document = std::move(maybeDocument).result();
  EXPECT_THAT(document.svgElement().viewBox(), testing::Eq(std::nullopt));
  auto linear = QueryElement<SVGLinearGradientElement>(document, "#linear");
  EXPECT_THAT(linear.x1(), testing::Eq(std::nullopt));
  EXPECT_THAT(linear.gradientUnits(), testing::Eq(GradientUnits::ObjectBoundingBox));
}

TEST(AttributeParserTest, SvgViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="10 20 300 400">
    </svg>
  )");

  auto svg = document.svgElement();
  auto viewBox = svg.viewBox();
  ASSERT_TRUE(viewBox.has_value());
  EXPECT_NEAR(viewBox->topLeft.x, 10.0, 0.001);
  EXPECT_NEAR(viewBox->topLeft.y, 20.0, 0.001);
  EXPECT_NEAR(viewBox->bottomRight.x, 310.0, 0.001);
  EXPECT_NEAR(viewBox->bottomRight.y, 420.0, 0.001);
}

// --- Length units ---

TEST(AttributeParserTest, LengthUnitPx) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10px" y="0" width="50px" height="50"/>
    </svg>
  )");

  auto rect = QueryElement<SVGRectElement>(document, "#r");
  EXPECT_EQ(rect.x(), Lengthd(10, Lengthd::Unit::Px));
}

TEST(AttributeParserTest, LengthUnitEm) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="2em" y="0" width="50" height="50"/>
    </svg>
  )");

  auto rect = QueryElement<SVGRectElement>(document, "#r");
  EXPECT_EQ(rect.x(), Lengthd(2, Lengthd::Unit::Em));
}

TEST(AttributeParserTest, LengthUnitCm) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="3cm" y="0" width="50" height="50"/>
    </svg>
  )");

  auto rect = QueryElement<SVGRectElement>(document, "#r");
  EXPECT_EQ(rect.x(), Lengthd(3, Lengthd::Unit::Cm));
}

// --- Invalid attribute values ---

/// @test `auto` is only valid where the size is a CSS property, not in the other size attributes.
TEST(AttributeParserTest, AutoSizeIsInvalidOutsideTheSizeProperties) {
  for (const std::string_view element : {
           R"(<pattern width="auto"/>)",
           R"(<mask width="auto"/>)",
           R"(<filter width="auto"/>)",
           R"(<filter><feFlood width="auto"/></filter>)",
           R"(<marker markerWidth="auto"/>)",
       }) {
    SCOPED_TRACE(element);
    ParseWarningSink warnings;
    auto maybeDocument = SVGParser::ParseSVG(
        R"(<svg xmlns="http://www.w3.org/2000/svg">)" + std::string(element) + "</svg>", warnings);
    ASSERT_THAT(maybeDocument, NoParseError());
    EXPECT_THAT(warnings.warnings(), testing::SizeIs(1));
  }
}

TEST(AttributeParserTest, InvalidLengthIgnored) {
  ParseWarningSink warningSink;
  auto maybeResult = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="abc" y="0" width="50" height="50"/>
    </svg>
  )",
                                         warningSink);
  ASSERT_TRUE(maybeResult.hasResult());

  auto document = std::move(maybeResult).result();
  auto rect = QueryElement<SVGRectElement>(document, "#r");
  // Invalid value should be ignored, falling back to default (0).
  EXPECT_EQ(rect.x(), Lengthd(0));
}

TEST(AttributeParserTest, ExtraDataAfterLength) {
  ParseWarningSink warningSink;
  auto maybeResult = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" x="10xyz" y="0" width="50" height="50"/>
    </svg>
  )",
                                         warningSink);
  ASSERT_TRUE(maybeResult.hasResult());

  auto document = std::move(maybeResult).result();
  auto rect = QueryElement<SVGRectElement>(document, "#r");
  // Extra data after number should cause the value to be ignored.
  EXPECT_EQ(rect.x(), Lengthd(0));
}

// --- Generic attributes (id, class) ---

TEST(AttributeParserTest, IdAndClassAttributes) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="myRect" class="highlight" width="50" height="50"/>
    </svg>
  )");

  auto element = document.querySelector("#myRect");
  ASSERT_TRUE(element.has_value());
  EXPECT_EQ(element->id(), "myRect");
  EXPECT_EQ(element->className(), "highlight");
}

TEST(AttributeParserTest, ClassSelector) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect class="foo" width="50" height="50"/>
    </svg>
  )");

  auto element = document.querySelector(".foo");
  ASSERT_TRUE(element.has_value());
}

// --- Polygon and polyline ---

TEST(AttributeParserTest, PolygonPoints) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <polygon id="p" points="50,5 90,90 10,90"/>
    </svg>
  )");

  auto element = document.querySelector("#p");
  ASSERT_TRUE(element.has_value());
  // Polygon should be parseable without error.
}

TEST(AttributeParserTest, PolylinePoints) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <polyline id="p" points="10,10 50,50 90,10"/>
    </svg>
  )");

  auto element = document.querySelector("#p");
  ASSERT_TRUE(element.has_value());
}

// --- SVG root attributes ---

TEST(AttributeParserTest, SvgWidthHeight) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="300" viewBox="0 0 400 300">
    </svg>
  )");

  auto svg = document.svgElement();
  ASSERT_TRUE(svg.width().has_value());
  EXPECT_EQ(svg.width().value(), Lengthd(400));
  ASSERT_TRUE(svg.height().has_value());
  EXPECT_EQ(svg.height().value(), Lengthd(300));
}

// --- xlink:href backward compat ---

TEST(AttributeParserTest, XlinkHrefOnUse) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         viewBox="0 0 100 100">
      <defs>
        <rect id="r" width="50" height="50"/>
      </defs>
      <use id="u" xlink:href="#r"/>
    </svg>
  )");

  auto use = QueryElement<SVGUseElement>(document, "#u");
  EXPECT_EQ(use.href(), "#r");
}

// --- Negative numbers ---

TEST(AttributeParserTest, NegativeCoordinates) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="-50 -50 200 200">
      <rect id="r" x="-10" y="-20" width="30" height="40"/>
    </svg>
  )");

  auto rect = QueryElement<SVGRectElement>(document, "#r");
  EXPECT_EQ(rect.x(), Lengthd(-10));
  EXPECT_EQ(rect.y(), Lengthd(-20));
}

// --- Floating point attributes ---

TEST(AttributeParserTest, FloatingPointValues) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <circle id="c" cx="12.5" cy="34.75" r="6.25"/>
    </svg>
  )");

  auto circle = QueryElement<SVGCircleElement>(document, "#c");
  EXPECT_EQ(circle.cx(), Lengthd(12.5));
  EXPECT_EQ(circle.cy(), Lengthd(34.75));
  EXPECT_EQ(circle.r(), Lengthd(6.25));
}

TEST(AttributeParserTest, ExperimentalFilterPrimitiveComponents) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <filter id="f" filterUnits="objectBoundingBox" primitiveUnits="userSpaceOnUse"
                color-interpolation-filters="linearRGB" href="#base">
          <feGaussianBlur id="blur" x="1" y="2" width="3" height="4" in="StrokePaint"
                          result="blurred" stdDeviation="2 3" edgeMode="wrap"/>
          <feComponentTransfer id="ct" in="SourceAlpha" result="transfer">
            <feFuncR id="funcR" type="table" tableValues="0, 0.5 1"/>
            <feFuncG id="funcG" type="discrete"/>
            <feFuncB id="funcB" type="linear" slope="2" intercept="3"/>
            <feFuncA id="funcA" type="gamma" amplitude="4" exponent="5" offset="6"/>
          </feComponentTransfer>
          <feColorMatrix id="cm" type="hueRotate" values="1 2 3"/>
          <feComposite id="comp" operator="arithmetic" in="SourceGraphic" in2="named"
                       k1="1" k2="2" k3="3" k4="4"/>
          <feDropShadow id="shadow" dx="7" dy="8" stdDeviation="9 10"/>
          <feMorphology id="morph" operator="dilate" radius="11 12"/>
          <feDisplacementMap id="disp" scale="13" xChannelSelector="R" yChannelSelector="G"/>
          <feImage id="img" href="test.png" preserveAspectRatio="none"/>
          <feDiffuseLighting id="diffuse" surfaceScale="14" diffuseConstant="-15">
            <feDistantLight id="distant" azimuth="16" elevation="17"/>
          </feDiffuseLighting>
          <feSpecularLighting id="spec" surfaceScale="18" specularConstant="-19"
                              specularExponent="20">
            <fePointLight id="point" x="21" y="22" z="23"/>
          </feSpecularLighting>
          <feSpotLight id="spot" x="24" y="25" z="26" pointsAtX="27" pointsAtY="28"
                       pointsAtZ="29" specularExponent="30" limitingConeAngle="31"/>
          <feConvolveMatrix id="conv" order="2 3" kernelMatrix="1 2 3 4 5 6" divisor="7"
                            bias="8" targetX="9" targetY="10" edgeMode="none"
                            preserveAlpha="true"/>
          <feTurbulence id="turb" baseFrequency="0.1 0.2" numOctaves="3" seed="4"
                        type="fractalNoise" stitchTiles="stitch"/>
          <feTile id="tile" in="FillPaint"/>
          <feOffset id="offset" dx="32" dy="33"/>
          <feMerge id="merge" result="merged">
            <feMergeNode id="mergeNode" in="FillPaint"/>
          </feMerge>
        </filter>
      </defs>
    </svg>
  )");

  auto filter = QueryElement<SVGFilterElement>(document, "#f");
  EXPECT_EQ(filter.filterUnits(), FilterUnits::ObjectBoundingBox);
  EXPECT_EQ(filter.primitiveUnits(), PrimitiveUnits::UserSpaceOnUse);
  ASSERT_TRUE(filter.href().has_value());
  EXPECT_EQ(filter.href().value(), "#base");
  EXPECT_EQ(QueryComponent<components::FilterComponent>(document, "#f").colorInterpolationFilters,
            ColorInterpolationFilters::LinearRGB);

  const auto& blurPrimitive =
      QueryComponent<components::FilterPrimitiveComponent>(document, "#blur");
  ASSERT_TRUE(blurPrimitive.in.has_value());
  EXPECT_EQ(std::get<components::FilterStandardInput>(blurPrimitive.in->value),
            components::FilterStandardInput::StrokePaint);
  ASSERT_TRUE(blurPrimitive.result.has_value());
  EXPECT_EQ(blurPrimitive.result.value(), "blurred");
  EXPECT_EQ(blurPrimitive.x, Lengthd(1));
  EXPECT_EQ(blurPrimitive.y, Lengthd(2));
  EXPECT_EQ(blurPrimitive.width, Lengthd(3));
  EXPECT_EQ(blurPrimitive.height, Lengthd(4));

  const auto& blur = QueryComponent<components::FEGaussianBlurComponent>(document, "#blur");
  EXPECT_DOUBLE_EQ(blur.stdDeviationX, 2.0);
  EXPECT_DOUBLE_EQ(blur.stdDeviationY, 3.0);
  EXPECT_EQ(blur.edgeMode, components::FEGaussianBlurComponent::EdgeMode::Wrap);

  const auto& componentTransfer =
      QueryComponent<components::FilterPrimitiveComponent>(document, "#ct");
  ASSERT_TRUE(componentTransfer.in.has_value());
  EXPECT_EQ(std::get<components::FilterStandardInput>(componentTransfer.in->value),
            components::FilterStandardInput::SourceAlpha);
  ASSERT_TRUE(componentTransfer.result.has_value());
  EXPECT_EQ(componentTransfer.result.value(), "transfer");

  const auto funcView = document.registry().view<components::FEFuncComponent>();
  const components::FEFuncComponent* funcR = nullptr;
  const components::FEFuncComponent* funcG = nullptr;
  const components::FEFuncComponent* funcB = nullptr;
  const components::FEFuncComponent* funcA = nullptr;
  for (const Entity entity : funcView) {
    const auto& func = funcView.get<components::FEFuncComponent>(entity);
    switch (func.channel) {
      case components::FEFuncComponent::Channel::R: funcR = &func; break;
      case components::FEFuncComponent::Channel::G: funcG = &func; break;
      case components::FEFuncComponent::Channel::B: funcB = &func; break;
      case components::FEFuncComponent::Channel::A: funcA = &func; break;
    }
  }

  ASSERT_NE(funcR, nullptr);
  EXPECT_EQ(funcR->type, components::FEFuncComponent::FuncType::Table);
  EXPECT_THAT(funcR->tableValues, testing::ElementsAre(0.0, 0.5, 1.0));

  ASSERT_NE(funcG, nullptr);
  EXPECT_EQ(funcG->type, components::FEFuncComponent::FuncType::Discrete);

  ASSERT_NE(funcB, nullptr);
  EXPECT_EQ(funcB->type, components::FEFuncComponent::FuncType::Linear);
  EXPECT_DOUBLE_EQ(funcB->slope, 2.0);
  EXPECT_DOUBLE_EQ(funcB->intercept, 3.0);

  ASSERT_NE(funcA, nullptr);
  EXPECT_EQ(funcA->type, components::FEFuncComponent::FuncType::Gamma);
  EXPECT_DOUBLE_EQ(funcA->amplitude, 4.0);
  EXPECT_DOUBLE_EQ(funcA->exponent, 5.0);
  EXPECT_DOUBLE_EQ(funcA->offset, 6.0);

  const auto& colorMatrix = QueryComponent<components::FEColorMatrixComponent>(document, "#cm");
  EXPECT_EQ(colorMatrix.type, components::FEColorMatrixComponent::Type::HueRotate);
  EXPECT_THAT(colorMatrix.values, testing::ElementsAre(1.0, 2.0, 3.0));

  const auto& compositePrimitive =
      QueryComponent<components::FilterPrimitiveComponent>(document, "#comp");
  ASSERT_TRUE(compositePrimitive.in.has_value());
  EXPECT_EQ(std::get<components::FilterStandardInput>(compositePrimitive.in->value),
            components::FilterStandardInput::SourceGraphic);
  ASSERT_TRUE(compositePrimitive.in2.has_value());
  EXPECT_EQ(std::get<components::FilterInput::Named>(compositePrimitive.in2->value).name, "named");

  const auto& composite = QueryComponent<components::FECompositeComponent>(document, "#comp");
  EXPECT_EQ(composite.op, components::FECompositeComponent::Operator::Arithmetic);
  EXPECT_DOUBLE_EQ(composite.k1, 1.0);
  EXPECT_DOUBLE_EQ(composite.k2, 2.0);
  EXPECT_DOUBLE_EQ(composite.k3, 3.0);
  EXPECT_DOUBLE_EQ(composite.k4, 4.0);

  const auto& shadow = QueryComponent<components::FEDropShadowComponent>(document, "#shadow");
  EXPECT_DOUBLE_EQ(shadow.dx, 7.0);
  EXPECT_DOUBLE_EQ(shadow.dy, 8.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationX, 9.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationY, 10.0);

  const auto& morphology = QueryComponent<components::FEMorphologyComponent>(document, "#morph");
  EXPECT_EQ(morphology.op, components::FEMorphologyComponent::Operator::Dilate);
  EXPECT_DOUBLE_EQ(morphology.radiusX, 11.0);
  EXPECT_DOUBLE_EQ(morphology.radiusY, 12.0);

  const auto& displacement =
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp");
  EXPECT_DOUBLE_EQ(displacement.scale, 13.0);
  EXPECT_EQ(displacement.xChannelSelector, components::FEDisplacementMapComponent::Channel::R);
  EXPECT_EQ(displacement.yChannelSelector, components::FEDisplacementMapComponent::Channel::G);

  const auto& image = QueryComponent<components::FEImageComponent>(document, "#img");
  EXPECT_EQ(image.href, "test.png");
  EXPECT_EQ(image.preserveAspectRatio, PreserveAspectRatio::None());
  EXPECT_EQ(QueryComponent<components::ImageComponent>(document, "#img").href, "test.png");

  const auto& diffuse =
      QueryComponent<components::FEDiffuseLightingComponent>(document, "#diffuse");
  EXPECT_DOUBLE_EQ(diffuse.surfaceScale, 14.0);
  EXPECT_DOUBLE_EQ(diffuse.diffuseConstant, 0.0);

  const auto& distant = QueryComponent<components::LightSourceComponent>(document, "#distant");
  EXPECT_DOUBLE_EQ(distant.azimuth, 16.0);
  EXPECT_DOUBLE_EQ(distant.elevation, 17.0);

  const auto& specular = QueryComponent<components::FESpecularLightingComponent>(document, "#spec");
  EXPECT_DOUBLE_EQ(specular.surfaceScale, 18.0);
  EXPECT_DOUBLE_EQ(specular.specularConstant, 0.0);
  EXPECT_DOUBLE_EQ(specular.specularExponent, 20.0);

  const auto& point = QueryComponent<components::LightSourceComponent>(document, "#point");
  EXPECT_DOUBLE_EQ(point.x, 21.0);
  EXPECT_DOUBLE_EQ(point.y, 22.0);
  EXPECT_DOUBLE_EQ(point.z, 23.0);

  const auto& spot = QueryComponent<components::LightSourceComponent>(document, "#spot");
  EXPECT_DOUBLE_EQ(spot.x, 24.0);
  EXPECT_DOUBLE_EQ(spot.y, 25.0);
  EXPECT_DOUBLE_EQ(spot.z, 26.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtX, 27.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtY, 28.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtZ, 29.0);
  EXPECT_DOUBLE_EQ(spot.spotExponent, 30.0);
  ASSERT_TRUE(spot.limitingConeAngle.has_value());
  EXPECT_DOUBLE_EQ(spot.limitingConeAngle.value(), 31.0);

  const auto& convolve = QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv");
  EXPECT_EQ(convolve.orderX, 2);
  EXPECT_EQ(convolve.orderY, 3);
  EXPECT_THAT(convolve.kernelMatrix, testing::ElementsAre(1.0, 2.0, 3.0, 4.0, 5.0, 6.0));
  ASSERT_TRUE(convolve.divisor.has_value());
  EXPECT_DOUBLE_EQ(convolve.divisor.value(), 7.0);
  EXPECT_DOUBLE_EQ(convolve.bias, 8.0);
  ASSERT_TRUE(convolve.targetX.has_value());
  ASSERT_TRUE(convolve.targetY.has_value());
  EXPECT_EQ(convolve.targetX.value(), 9);
  EXPECT_EQ(convolve.targetY.value(), 10);
  EXPECT_EQ(convolve.edgeMode, components::FEConvolveMatrixComponent::EdgeMode::None);
  EXPECT_TRUE(convolve.preserveAlpha);

  const auto& turbulence = QueryComponent<components::FETurbulenceComponent>(document, "#turb");
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyX, 0.1);
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyY, 0.2);
  EXPECT_EQ(turbulence.numOctaves, 3);
  EXPECT_DOUBLE_EQ(turbulence.seed, 4.0);
  EXPECT_EQ(turbulence.type, components::FETurbulenceComponent::Type::FractalNoise);
  EXPECT_TRUE(turbulence.stitchTiles);

  const auto& tilePrimitive =
      QueryComponent<components::FilterPrimitiveComponent>(document, "#tile");
  ASSERT_TRUE(tilePrimitive.in.has_value());
  EXPECT_EQ(std::get<components::FilterStandardInput>(tilePrimitive.in->value),
            components::FilterStandardInput::FillPaint);

  const auto& offset = QueryComponent<components::FEOffsetComponent>(document, "#offset");
  EXPECT_DOUBLE_EQ(offset.dx, 32.0);
  EXPECT_DOUBLE_EQ(offset.dy, 33.0);

  const auto& mergePrimitive =
      QueryComponent<components::FilterPrimitiveComponent>(document, "#merge");
  ASSERT_TRUE(mergePrimitive.result.has_value());
  EXPECT_EQ(mergePrimitive.result.value(), "merged");

  const auto& mergeNode = QueryComponent<components::FEMergeNodeComponent>(document, "#mergeNode");
  ASSERT_TRUE(mergeNode.in.has_value());
  EXPECT_EQ(std::get<components::FilterStandardInput>(mergeNode.in->value),
            components::FilterStandardInput::FillPaint);
}

TEST(AttributeParserTest, ExperimentalFilterPrimitiveVariantMatricesAndWarnings) {
  const std::pair<const char*, components::FEBlendComponent::Mode> blendCases[] = {
      {"normal", components::FEBlendComponent::Mode::Normal},
      {"multiply", components::FEBlendComponent::Mode::Multiply},
      {"screen", components::FEBlendComponent::Mode::Screen},
      {"darken", components::FEBlendComponent::Mode::Darken},
      {"lighten", components::FEBlendComponent::Mode::Lighten},
      {"overlay", components::FEBlendComponent::Mode::Overlay},
      {"color-dodge", components::FEBlendComponent::Mode::ColorDodge},
      {"color-burn", components::FEBlendComponent::Mode::ColorBurn},
      {"hard-light", components::FEBlendComponent::Mode::HardLight},
      {"soft-light", components::FEBlendComponent::Mode::SoftLight},
      {"difference", components::FEBlendComponent::Mode::Difference},
      {"exclusion", components::FEBlendComponent::Mode::Exclusion},
      {"hue", components::FEBlendComponent::Mode::Hue},
      {"saturation", components::FEBlendComponent::Mode::Saturation},
      {"color", components::FEBlendComponent::Mode::Color},
      {"luminosity", components::FEBlendComponent::Mode::Luminosity},
  };

  for (const auto& [value, expected] : blendCases) {
    const std::string xml =
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><defs><filter>)") +
        R"(<feBlend id="blend" mode=")" + value + R"("/></filter></defs></svg>)";
    auto document = ParseSVGExperimental(xml);
    EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend").mode, expected);
  }

  const std::pair<const char*, components::FECompositeComponent::Operator> compositeCases[] = {
      {"over", components::FECompositeComponent::Operator::Over},
      {"in", components::FECompositeComponent::Operator::In},
      {"out", components::FECompositeComponent::Operator::Out},
      {"atop", components::FECompositeComponent::Operator::Atop},
      {"xor", components::FECompositeComponent::Operator::Xor},
      {"lighter", components::FECompositeComponent::Operator::Lighter},
      {"arithmetic", components::FECompositeComponent::Operator::Arithmetic},
  };

  for (const auto& [value, expected] : compositeCases) {
    const std::string xml =
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><defs><filter>)") +
        R"(<feComposite id="comp" operator=")" + value + R"("/></filter></defs></svg>)";
    auto document = ParseSVGExperimental(xml);
    EXPECT_EQ(QueryComponent<components::FECompositeComponent>(document, "#comp").op, expected);
  }

  const std::pair<const char*, components::FEColorMatrixComponent::Type> colorMatrixCases[] = {
      {"matrix", components::FEColorMatrixComponent::Type::Matrix},
      {"saturate", components::FEColorMatrixComponent::Type::Saturate},
      {"hueRotate", components::FEColorMatrixComponent::Type::HueRotate},
      {"luminanceToAlpha", components::FEColorMatrixComponent::Type::LuminanceToAlpha},
  };

  for (const auto& [value, expected] : colorMatrixCases) {
    const std::string xml =
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><defs><filter>)") +
        R"(<feColorMatrix id="cm" type=")" + value + R"("/></filter></defs></svg>)";
    auto document = ParseSVGExperimental(xml);
    EXPECT_EQ(QueryComponent<components::FEColorMatrixComponent>(document, "#cm").type, expected);
  }

  const std::pair<const char*, components::FEGaussianBlurComponent::EdgeMode> blurCases[] = {
      {"none", components::FEGaussianBlurComponent::EdgeMode::None},
      {"duplicate", components::FEGaussianBlurComponent::EdgeMode::Duplicate},
      {"wrap", components::FEGaussianBlurComponent::EdgeMode::Wrap},
  };

  for (const auto& [value, expected] : blurCases) {
    const std::string xml =
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><defs><filter>)") +
        R"(<feGaussianBlur id="blur" edgeMode=")" + value + R"("/></filter></defs></svg>)";
    auto document = ParseSVGExperimental(xml);
    EXPECT_EQ(QueryComponent<components::FEGaussianBlurComponent>(document, "#blur").edgeMode,
              expected);
  }

  ParseWarningSink warningSink;
  SVGParser::Options options;
  options.enableExperimental = true;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <filter id="bad-filter" filterUnits="bad" primitiveUnits="bad">
          <feGaussianBlur id="bad-blur-1" stdDeviation="1 2 extra"/>
          <feGaussianBlur id="bad-blur-2" stdDeviation="oops"/>
        </filter>
        <marker id="bad-marker" markerWidth="oops" markerHeight="5px" refX="10px" refY="3"
                orient="" markerUnits="bad"/>
        <pattern id="bad-pattern" patternUnits="bad" patternContentUnits="bad"
                 viewBox="oops" preserveAspectRatio="bad"/>
      </defs>
    </svg>
  )",
                                           warningSink, options);
  ASSERT_TRUE(maybeDocument.hasResult());
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid filterUnits value"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid stdDeviation value"))));
  // markerWidth/markerHeight/refX/refY now accept length units (e.g. "5px"), so a non-numeric
  // value like "oops" produces a length-parse warning rather than the old bespoke message.
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Failed to parse number"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid angle value"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid patternUnits value"))));
}

TEST(AttributeParserTest, InvalidPatternContentUnitsNamesAttribute) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <pattern id="p" patternContentUnits="bad"/>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  EXPECT_THAT(warningSink.warnings(),
              testing::ElementsAre(
                  testing::Field(&ParseDiagnostic::reason,
                                 testing::HasSubstr("Invalid patternContentUnits value 'bad'"))));
}

TEST(AttributeParserTest, ExperimentalWarningAndFallbackBranches) {
  ParseWarningSink warningSink;
  SVGParser::Options options;
  options.enableExperimental = true;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <linearGradient id="g">
          <stop id="bad-stop-a" offset="oops"/>
          <stop id="bad-stop-b" offset="10% foo"/>
        </linearGradient>
        <filter id="f" color-interpolation-filters="sRGB">
          <feColorMatrix id="cm-empty" values=" "/>
          <feColorMatrix id="cm-invalid" values="1 bad"/>
          <feDisplacementMap id="disp-ba" xChannelSelector="B" yChannelSelector="A"/>
          <feConvolveMatrix id="conv-wrap" kernelMatrix="1 bad" edgeMode="wrap"/>
          <feTurbulence id="turb-default" type="turbulence"/>
          <feImage id="img-invalid" preserveAspectRatio="bad"/>
        </filter>
        <pattern id="p" patternUnits="objectBoundingBox" patternContentUnits="userSpaceOnUse"/>
        <polygon id="poly" points="0,0 10,10 bad"/>
        <polyline id="line" points="0,0 10,10 bad"/>
        <style id="style" type="text/plain"/>
        <symbol id="sym" refX="bad" refY="bad"/>
        <text id="text" lengthAdjust="spacingAndGlyphs" x="1 bad" y="2 bad" dx="3 bad"
              dy="4 bad" rotate="5deg bad">a</text>
        <text><tspan id="span" x="1 bad" y="2 bad" dx="3 bad" dy="4 bad" rotate="5deg bad"
                     textLength="6" lengthAdjust="spacingAndGlyphs">b</tspan></text>
        <marker id="marker" markerUnits="strokeWidth" orient="45deg"/>
      </defs>
      <rect id="r" x="oops" width="10 foo" height="5"/>
    </svg>
  )",
                                           warningSink, options);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  EXPECT_EQ(QueryComponent<components::FilterComponent>(document, "#f").colorInterpolationFilters,
            ColorInterpolationFilters::SRGB);
  EXPECT_EQ(
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp-ba").xChannelSelector,
      components::FEDisplacementMapComponent::Channel::B);
  EXPECT_EQ(
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp-ba").yChannelSelector,
      components::FEDisplacementMapComponent::Channel::A);
  EXPECT_EQ(QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv-wrap").edgeMode,
            components::FEConvolveMatrixComponent::EdgeMode::Wrap);
  EXPECT_EQ(QueryComponent<components::FETurbulenceComponent>(document, "#turb-default").type,
            components::FETurbulenceComponent::Type::Turbulence);

  auto pattern = QueryElement<SVGPatternElement>(document, "#p");
  EXPECT_EQ(pattern.patternUnits(), PatternUnits::ObjectBoundingBox);
  EXPECT_EQ(pattern.patternContentUnits(), PatternContentUnits::UserSpaceOnUse);

  auto marker = QueryElement<SVGMarkerElement>(document, "#marker");
  EXPECT_EQ(marker.markerUnits(), MarkerUnits::StrokeWidth);
  EXPECT_EQ(marker.orient(), MarkerOrient::AngleRadians(MathConstants<double>::kPi / 4.0));

  auto span = document.querySelector("#span");
  ASSERT_TRUE(span.has_value());
  EXPECT_THAT(span->cast<SVGTSpanElement>().textLength(), testing::Optional(Lengthd(6)));
  EXPECT_EQ(span->cast<SVGTSpanElement>().lengthAdjust(), LengthAdjust::SpacingAndGlyphs);

  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Failed to parse number"))));
  EXPECT_THAT(
      warningSink.warnings(),
      testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                       testing::HasSubstr("Unexpected data at end of attribute"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(
                  &ParseDiagnostic::reason, testing::HasSubstr("Invalid <style> element type"))));
  // <symbol refX="bad"> is neither a keyword (left/center/right) nor a valid <length>, so the
  // length subparser reports the error.
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(
                  &ParseDiagnostic::reason, testing::HasSubstr("Invalid length or percentage"))));
}

TEST(AttributeParserTest, ExperimentalFilterNumericFallbackBranches) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <filter>
          <feComponentTransfer>
            <feFuncR id="identity" type="identity" tableValues="0, bad"
                     slope="2x" intercept="3x" amplitude="4x" exponent="5x" offset="6x"/>
            <feFuncG id="trailing" type="table" tableValues="0, 0.5, "/>
          </feComponentTransfer>
          <feDropShadow id="shadow" stdDeviation="4 bad"/>
          <feMorphology id="erode-one" operator="erode" radius="5"/>
          <feMorphology id="erode-extra" radius="5 6 7"/>
          <feDisplacementMap id="disp-gr" scale="8x" xChannelSelector="G" yChannelSelector="R"/>
        </filter>
      </defs>
    </svg>
  )");

  const auto funcView = document.registry().view<components::FEFuncComponent>();
  const components::FEFuncComponent* identity = nullptr;
  const components::FEFuncComponent* trailing = nullptr;
  for (const Entity entity : funcView) {
    const auto& func = funcView.get<components::FEFuncComponent>(entity);
    switch (func.channel) {
      case components::FEFuncComponent::Channel::R: identity = &func; break;
      case components::FEFuncComponent::Channel::G: trailing = &func; break;
      case components::FEFuncComponent::Channel::B:
      case components::FEFuncComponent::Channel::A: break;
    }
  }

  ASSERT_NE(identity, nullptr);
  EXPECT_EQ(identity->type, components::FEFuncComponent::FuncType::Identity);
  EXPECT_THAT(identity->tableValues, testing::IsEmpty());
  EXPECT_DOUBLE_EQ(identity->slope, 1.0);
  EXPECT_DOUBLE_EQ(identity->intercept, 0.0);
  EXPECT_DOUBLE_EQ(identity->amplitude, 1.0);
  EXPECT_DOUBLE_EQ(identity->exponent, 1.0);
  EXPECT_DOUBLE_EQ(identity->offset, 0.0);

  ASSERT_NE(trailing, nullptr);
  EXPECT_EQ(trailing->type, components::FEFuncComponent::FuncType::Table);
  EXPECT_THAT(trailing->tableValues, testing::ElementsAre(0.0, 0.5));

  const auto& shadow = QueryComponent<components::FEDropShadowComponent>(document, "#shadow");
  EXPECT_DOUBLE_EQ(shadow.stdDeviationX, 2.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationY, 2.0);

  const auto& erodeOne = QueryComponent<components::FEMorphologyComponent>(document, "#erode-one");
  EXPECT_EQ(erodeOne.op, components::FEMorphologyComponent::Operator::Erode);
  EXPECT_DOUBLE_EQ(erodeOne.radiusX, 5.0);
  EXPECT_DOUBLE_EQ(erodeOne.radiusY, 5.0);

  const auto& erodeExtra =
      QueryComponent<components::FEMorphologyComponent>(document, "#erode-extra");
  EXPECT_DOUBLE_EQ(erodeExtra.radiusX, 0.0);
  EXPECT_DOUBLE_EQ(erodeExtra.radiusY, 0.0);

  const auto& displacement =
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp-gr");
  EXPECT_DOUBLE_EQ(displacement.scale, 0.0);
  EXPECT_EQ(displacement.xChannelSelector, components::FEDisplacementMapComponent::Channel::G);
  EXPECT_EQ(displacement.yChannelSelector, components::FEDisplacementMapComponent::Channel::R);
}

TEST(AttributeParserTest, ExperimentalFilterRemainingInputAndEnumBranches) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <defs>
        <filter id="f" filterUnits="userSpaceOnUse" primitiveUnits="objectBoundingBox"
                color-interpolation-filters="sRGB" x="-10%" y="-20%" width="120%"
                height="130%" xlink:href="#base">
          <feOffset id="background" in="BackgroundImage" result="bg" dx="1" dy="2"/>
          <feDisplacementMap id="disp-ab" xChannelSelector="A" yChannelSelector="B"/>
          <feConvolveMatrix id="conv-dup" order="5" edgeMode="duplicate"
                            preserveAlpha="false"/>
          <feTurbulence id="turb-one" baseFrequency="0.25" numOctaves="2x" seed="3x"
                        type="bad" stitchTiles="noStitch"/>
          <feImage id="img-xlink" xlink:href="legacy.png" preserveAspectRatio="bad"/>
          <feDiffuseLighting id="diff-positive" diffuseConstant="2" surfaceScale="3"/>
          <feSpecularLighting id="spec-positive" specularConstant="4" specularExponent="5"/>
        </filter>
      </defs>
    </svg>
  )");

  auto filter = QueryElement<SVGFilterElement>(document, "#f");
  EXPECT_EQ(filter.filterUnits(), FilterUnits::UserSpaceOnUse);
  EXPECT_EQ(filter.primitiveUnits(), PrimitiveUnits::ObjectBoundingBox);
  EXPECT_EQ(filter.x(), Lengthd(-10, Lengthd::Unit::Percent));
  EXPECT_EQ(filter.y(), Lengthd(-20, Lengthd::Unit::Percent));
  EXPECT_EQ(filter.width(), Lengthd(120, Lengthd::Unit::Percent));
  EXPECT_EQ(filter.height(), Lengthd(130, Lengthd::Unit::Percent));
  EXPECT_THAT(filter.href(), testing::Optional(RcString("#base")));
  EXPECT_EQ(QueryComponent<components::FilterComponent>(document, "#f").colorInterpolationFilters,
            ColorInterpolationFilters::SRGB);

  const auto& background =
      QueryComponent<components::FilterPrimitiveComponent>(document, "#background");
  ASSERT_TRUE(background.in.has_value());
  ASSERT_TRUE(std::holds_alternative<components::FilterStandardInput>(background.in->value));
  EXPECT_EQ(std::get<components::FilterStandardInput>(background.in->value),
            components::FilterStandardInput::BackgroundImage);
  EXPECT_THAT(background.result, testing::Optional(RcString("bg")));

  const auto& displacement =
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp-ab");
  EXPECT_EQ(displacement.xChannelSelector, components::FEDisplacementMapComponent::Channel::A);
  EXPECT_EQ(displacement.yChannelSelector, components::FEDisplacementMapComponent::Channel::B);

  const auto& convolve =
      QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv-dup");
  EXPECT_EQ(convolve.orderX, 5);
  EXPECT_EQ(convolve.orderY, 5);
  EXPECT_EQ(convolve.edgeMode, components::FEConvolveMatrixComponent::EdgeMode::Duplicate);
  EXPECT_FALSE(convolve.preserveAlpha);

  const auto& turbulence = QueryComponent<components::FETurbulenceComponent>(document, "#turb-one");
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyX, 0.25);
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyY, 0.25);
  EXPECT_EQ(turbulence.numOctaves, 1);
  EXPECT_DOUBLE_EQ(turbulence.seed, 0.0);
  EXPECT_EQ(turbulence.type, components::FETurbulenceComponent::Type::Turbulence);
  EXPECT_FALSE(turbulence.stitchTiles);

  const auto& image = QueryComponent<components::FEImageComponent>(document, "#img-xlink");
  EXPECT_EQ(image.href, "legacy.png");
  EXPECT_EQ(QueryComponent<components::ImageComponent>(document, "#img-xlink").href, "legacy.png");

  const auto& diffuse =
      QueryComponent<components::FEDiffuseLightingComponent>(document, "#diff-positive");
  EXPECT_DOUBLE_EQ(diffuse.diffuseConstant, 2.0);
  EXPECT_DOUBLE_EQ(diffuse.surfaceScale, 3.0);

  const auto& specular =
      QueryComponent<components::FESpecularLightingComponent>(document, "#spec-positive");
  EXPECT_DOUBLE_EQ(specular.specularConstant, 4.0);
  EXPECT_DOUBLE_EQ(specular.specularExponent, 5.0);
}

TEST(AttributeParserTest, ExperimentalFilterAdditionalVariantBranches) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <filter id="f" color-interpolation-filters="linearRGB">
          <feBlend id="blend-color-dodge" mode="color-dodge"/>
          <feBlend id="blend-color-burn" mode="color-burn"/>
          <feBlend id="blend-hard-light" mode="hard-light"/>
          <feBlend id="blend-soft-light" mode="soft-light"/>
          <feBlend id="blend-difference" mode="difference"/>
          <feBlend id="blend-exclusion" mode="exclusion"/>
          <feBlend id="blend-hue" mode="hue"/>
          <feBlend id="blend-saturation" mode="saturation"/>
          <feBlend id="blend-color" mode="color"/>
          <feBlend id="blend-luminosity" mode="luminosity"/>
          <feComposite id="comp-arithmetic" operator="arithmetic" k1="1" k2="2" k3="3" k4="4"/>
          <feComposite id="comp-xor" operator="xor"/>
          <feDropShadow id="shadow-offset" dx="7" dy="8" stdDeviation="9,10"/>
          <feMorphology id="morph-dilate" operator="dilate" radius="3,4"/>
          <feDisplacementMap id="disp-ba" scale="5" xChannelSelector="B" yChannelSelector="A"/>
          <feImage id="image-href" href="image.png" preserveAspectRatio="xMidYMid meet"/>
          <feDiffuseLighting id="diff-negative" diffuseConstant="-2" surfaceScale="6">
            <feDistantLight id="distant" azimuth="45" elevation="30"/>
          </feDiffuseLighting>
          <feSpecularLighting id="spec-negative" specularConstant="-3" specularExponent="12"
                              surfaceScale="7">
            <fePointLight id="point" x="1" y="2" z="3"/>
            <feSpotLight id="spot" x="4" y="5" z="6" pointsAtX="7" pointsAtY="8"
                         pointsAtZ="9" specularExponent="10" limitingConeAngle="11"/>
          </feSpecularLighting>
          <feConvolveMatrix id="conv-full" order="2 4" kernelMatrix="1, 2
3 4" divisor="5" bias="6" targetX="1" targetY="2" edgeMode="wrap" preserveAlpha="true"/>
          <feConvolveMatrix id="conv-none" edgeMode="none"/>
          <feConvolveMatrix id="conv-partial-kernel" kernelMatrix="1 bad"/>
          <feTurbulence id="turb-full" baseFrequency="0.1 0.2" numOctaves="3" seed="4"
                        type="fractalNoise" stitchTiles="stitch"/>
          <feOffset id="offset" dx="12" dy="13"/>
          <feMerge><feMergeNode id="merge-node" in="SourceGraphic"/></feMerge>
        </filter>
      </defs>
    </svg>
  )");

  EXPECT_EQ(QueryComponent<components::FilterComponent>(document, "#f").colorInterpolationFilters,
            ColorInterpolationFilters::LinearRGB);

  using BlendMode = components::FEBlendComponent::Mode;
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-color-dodge").mode,
            BlendMode::ColorDodge);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-color-burn").mode,
            BlendMode::ColorBurn);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-hard-light").mode,
            BlendMode::HardLight);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-soft-light").mode,
            BlendMode::SoftLight);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-difference").mode,
            BlendMode::Difference);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-exclusion").mode,
            BlendMode::Exclusion);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-hue").mode,
            BlendMode::Hue);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-saturation").mode,
            BlendMode::Saturation);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-color").mode,
            BlendMode::Color);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend-luminosity").mode,
            BlendMode::Luminosity);

  const auto& composite =
      QueryComponent<components::FECompositeComponent>(document, "#comp-arithmetic");
  EXPECT_EQ(composite.op, components::FECompositeComponent::Operator::Arithmetic);
  EXPECT_DOUBLE_EQ(composite.k1, 1.0);
  EXPECT_DOUBLE_EQ(composite.k2, 2.0);
  EXPECT_DOUBLE_EQ(composite.k3, 3.0);
  EXPECT_DOUBLE_EQ(composite.k4, 4.0);
  EXPECT_EQ(QueryComponent<components::FECompositeComponent>(document, "#comp-xor").op,
            components::FECompositeComponent::Operator::Xor);

  const auto& shadow =
      QueryComponent<components::FEDropShadowComponent>(document, "#shadow-offset");
  EXPECT_DOUBLE_EQ(shadow.dx, 7.0);
  EXPECT_DOUBLE_EQ(shadow.dy, 8.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationX, 9.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationY, 10.0);

  const auto& morphology =
      QueryComponent<components::FEMorphologyComponent>(document, "#morph-dilate");
  EXPECT_EQ(morphology.op, components::FEMorphologyComponent::Operator::Dilate);
  EXPECT_DOUBLE_EQ(morphology.radiusX, 3.0);
  EXPECT_DOUBLE_EQ(morphology.radiusY, 4.0);

  const auto& displacement =
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp-ba");
  EXPECT_DOUBLE_EQ(displacement.scale, 5.0);
  EXPECT_EQ(displacement.xChannelSelector, components::FEDisplacementMapComponent::Channel::B);
  EXPECT_EQ(displacement.yChannelSelector, components::FEDisplacementMapComponent::Channel::A);

  EXPECT_EQ(QueryComponent<components::FEImageComponent>(document, "#image-href").href,
            "image.png");
  EXPECT_EQ(QueryComponent<components::ImageComponent>(document, "#image-href").href, "image.png");

  const auto& diffuse =
      QueryComponent<components::FEDiffuseLightingComponent>(document, "#diff-negative");
  EXPECT_DOUBLE_EQ(diffuse.surfaceScale, 6.0);
  EXPECT_DOUBLE_EQ(diffuse.diffuseConstant, 0.0);
  const auto& distant = QueryComponent<components::LightSourceComponent>(document, "#distant");
  EXPECT_DOUBLE_EQ(distant.azimuth, 45.0);
  EXPECT_DOUBLE_EQ(distant.elevation, 30.0);

  const auto& specular =
      QueryComponent<components::FESpecularLightingComponent>(document, "#spec-negative");
  EXPECT_DOUBLE_EQ(specular.surfaceScale, 7.0);
  EXPECT_DOUBLE_EQ(specular.specularConstant, 0.0);
  EXPECT_DOUBLE_EQ(specular.specularExponent, 12.0);
  const auto& point = QueryComponent<components::LightSourceComponent>(document, "#point");
  EXPECT_DOUBLE_EQ(point.x, 1.0);
  EXPECT_DOUBLE_EQ(point.y, 2.0);
  EXPECT_DOUBLE_EQ(point.z, 3.0);
  const auto& spot = QueryComponent<components::LightSourceComponent>(document, "#spot");
  EXPECT_DOUBLE_EQ(spot.x, 4.0);
  EXPECT_DOUBLE_EQ(spot.y, 5.0);
  EXPECT_DOUBLE_EQ(spot.z, 6.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtX, 7.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtY, 8.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtZ, 9.0);
  EXPECT_DOUBLE_EQ(spot.spotExponent, 10.0);
  EXPECT_THAT(spot.limitingConeAngle, testing::Optional(11.0));

  const auto& convolve =
      QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv-full");
  EXPECT_EQ(convolve.orderX, 2);
  EXPECT_EQ(convolve.orderY, 4);
  EXPECT_THAT(convolve.kernelMatrix, testing::ElementsAre(1.0, 2.0, 3.0, 4.0));
  EXPECT_THAT(convolve.divisor, testing::Optional(5.0));
  EXPECT_DOUBLE_EQ(convolve.bias, 6.0);
  EXPECT_THAT(convolve.targetX, testing::Optional(1));
  EXPECT_THAT(convolve.targetY, testing::Optional(2));
  EXPECT_EQ(convolve.edgeMode, components::FEConvolveMatrixComponent::EdgeMode::Wrap);
  EXPECT_TRUE(convolve.preserveAlpha);
  EXPECT_EQ(QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv-none").edgeMode,
            components::FEConvolveMatrixComponent::EdgeMode::None);
  EXPECT_THAT(
      QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv-partial-kernel")
          .kernelMatrix,
      testing::IsEmpty());

  const auto& turbulence =
      QueryComponent<components::FETurbulenceComponent>(document, "#turb-full");
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyX, 0.1);
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyY, 0.2);
  EXPECT_EQ(turbulence.numOctaves, 3);
  EXPECT_DOUBLE_EQ(turbulence.seed, 4.0);
  EXPECT_EQ(turbulence.type, components::FETurbulenceComponent::Type::FractalNoise);
  EXPECT_TRUE(turbulence.stitchTiles);

  const auto& offset = QueryComponent<components::FEOffsetComponent>(document, "#offset");
  EXPECT_DOUBLE_EQ(offset.dx, 12.0);
  EXPECT_DOUBLE_EQ(offset.dy, 13.0);

  const auto& mergeNode = QueryComponent<components::FEMergeNodeComponent>(document, "#merge-node");
  ASSERT_TRUE(mergeNode.in.has_value());
  EXPECT_TRUE(std::holds_alternative<components::FilterStandardInput>(mergeNode.in->value));
  EXPECT_EQ(std::get<components::FilterStandardInput>(mergeNode.in->value),
            components::FilterStandardInput::SourceGraphic);
}

TEST(AttributeParserTest, CommonInvalidAttributeBranchesWarnAndPreserveDefaults) {
  ParseWarningSink warningSink;
  SVGParser::Options options;
  options.disableUserAttributes = true;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <linearGradient id="g" gradientUnits="bad" spreadMethod="bad"/>
        <clipPath id="clip" clipPathUnits="bad"/>
      </defs>
      <path id="path" d="M0,0 H10" pathLength="12px" custom-attr="removed"/>
      <rect id="rect" fill="not-a-color"/>
    </svg>
  )",
                                           warningSink, options);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  auto gradient = QueryElement<SVGLinearGradientElement>(document, "#g");
  EXPECT_EQ(gradient.gradientUnits(), GradientUnits::ObjectBoundingBox);
  EXPECT_EQ(gradient.spreadMethod(), GradientSpreadMethod::Pad);

  auto clip = QueryElement<SVGClipPathElement>(document, "#clip");
  EXPECT_EQ(clip.clipPathUnits(), ClipPathUnits::UserSpaceOnUse);

  auto path = document.querySelector("#path");
  ASSERT_TRUE(path.has_value());
  EXPECT_FALSE(path->getAttribute("custom-attr").has_value());

  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid gradientUnits"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid spreadMethod"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid clipPathUnits"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid pathLength value"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Unknown attribute"))));
}

TEST(AttributeParserTest, ExperimentalFilterInvalidNumberBranchesPreserveDefaults) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter id="f">
        <feComposite id="comp-invalid" operator="lighter" k1="1px" k2="bad" k3="3px" k4="4px"/>
        <feDropShadow id="shadow-invalid" dx="bad" dy="8px" stdDeviation="bad"/>
        <feMorphology id="morph-extra" radius="1 2 3"/>
        <feDisplacementMap id="disp-rg" scale="5px" xChannelSelector="R" yChannelSelector="G"/>
        <feDiffuseLighting id="diff-invalid" surfaceScale="6px" diffuseConstant="bad"/>
        <feSpecularLighting id="spec-invalid" surfaceScale="7px" specularConstant="bad"
                            specularExponent="12px"/>
        <feDistantLight id="distant-invalid" azimuth="45px" elevation="bad"/>
        <fePointLight id="point-invalid" x="1px" y="bad" z="3px"/>
        <feSpotLight id="spot-invalid" x="4px" y="bad" z="6px" pointsAtX="7px"
                     pointsAtY="bad" pointsAtZ="9px" specularExponent="10px"
                     limitingConeAngle="11px"/>
        <feConvolveMatrix id="conv-invalid" order="bad" kernelMatrix=" &#10;&#13;&#9;,1 bad"
                          divisor="bad" bias="bad" targetX="bad" targetY="bad"
                          edgeMode="duplicate" preserveAlpha="false"/>
        <feTurbulence id="turb-invalid" baseFrequency="0.5 bad" numOctaves="3px"
                      seed="bad" type="turbulence" stitchTiles="noStitch"/>
        <feOffset id="offset-invalid" dx="12px" dy="bad"/>
        <feImage id="image-invalid" preserveAspectRatio="bad"/>
      </filter>
    </svg>
  )");

  const auto& composite =
      QueryComponent<components::FECompositeComponent>(document, "#comp-invalid");
  EXPECT_EQ(composite.op, components::FECompositeComponent::Operator::Lighter);
  EXPECT_DOUBLE_EQ(composite.k1, 0.0);
  EXPECT_DOUBLE_EQ(composite.k2, 0.0);
  EXPECT_DOUBLE_EQ(composite.k3, 0.0);
  EXPECT_DOUBLE_EQ(composite.k4, 0.0);

  const auto& shadow =
      QueryComponent<components::FEDropShadowComponent>(document, "#shadow-invalid");
  EXPECT_DOUBLE_EQ(shadow.dx, 2.0);
  EXPECT_DOUBLE_EQ(shadow.dy, 2.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationX, 2.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationY, 2.0);

  const auto& morphology =
      QueryComponent<components::FEMorphologyComponent>(document, "#morph-extra");
  EXPECT_DOUBLE_EQ(morphology.radiusX, 0.0);
  EXPECT_DOUBLE_EQ(morphology.radiusY, 0.0);

  const auto& displacement =
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp-rg");
  EXPECT_DOUBLE_EQ(displacement.scale, 0.0);
  EXPECT_EQ(displacement.xChannelSelector, components::FEDisplacementMapComponent::Channel::R);
  EXPECT_EQ(displacement.yChannelSelector, components::FEDisplacementMapComponent::Channel::G);

  const auto& diffuse =
      QueryComponent<components::FEDiffuseLightingComponent>(document, "#diff-invalid");
  EXPECT_DOUBLE_EQ(diffuse.surfaceScale, 1.0);
  EXPECT_DOUBLE_EQ(diffuse.diffuseConstant, 1.0);

  const auto& specular =
      QueryComponent<components::FESpecularLightingComponent>(document, "#spec-invalid");
  EXPECT_DOUBLE_EQ(specular.surfaceScale, 1.0);
  EXPECT_DOUBLE_EQ(specular.specularConstant, 1.0);
  EXPECT_DOUBLE_EQ(specular.specularExponent, 1.0);

  const auto& distant =
      QueryComponent<components::LightSourceComponent>(document, "#distant-invalid");
  EXPECT_DOUBLE_EQ(distant.azimuth, 0.0);
  EXPECT_DOUBLE_EQ(distant.elevation, 0.0);

  const auto& point = QueryComponent<components::LightSourceComponent>(document, "#point-invalid");
  EXPECT_DOUBLE_EQ(point.x, 0.0);
  EXPECT_DOUBLE_EQ(point.y, 0.0);
  EXPECT_DOUBLE_EQ(point.z, 0.0);

  const auto& spot = QueryComponent<components::LightSourceComponent>(document, "#spot-invalid");
  EXPECT_DOUBLE_EQ(spot.x, 0.0);
  EXPECT_DOUBLE_EQ(spot.y, 0.0);
  EXPECT_DOUBLE_EQ(spot.z, 0.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtX, 0.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtY, 0.0);
  EXPECT_DOUBLE_EQ(spot.pointsAtZ, 0.0);
  EXPECT_DOUBLE_EQ(spot.spotExponent, 1.0);
  EXPECT_EQ(spot.limitingConeAngle, std::nullopt);

  const auto& convolve =
      QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv-invalid");
  EXPECT_EQ(convolve.orderX, 3);
  EXPECT_EQ(convolve.orderY, 3);
  EXPECT_THAT(convolve.kernelMatrix, testing::IsEmpty());
  EXPECT_EQ(convolve.divisor, std::nullopt);
  EXPECT_DOUBLE_EQ(convolve.bias, 0.0);
  EXPECT_EQ(convolve.targetX, std::nullopt);
  EXPECT_EQ(convolve.targetY, std::nullopt);
  EXPECT_EQ(convolve.edgeMode, components::FEConvolveMatrixComponent::EdgeMode::Duplicate);
  EXPECT_FALSE(convolve.preserveAlpha);

  const auto& turbulence =
      QueryComponent<components::FETurbulenceComponent>(document, "#turb-invalid");
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyX, 0.0);
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyY, 0.0);
  EXPECT_EQ(turbulence.numOctaves, 1);
  EXPECT_DOUBLE_EQ(turbulence.seed, 0.0);
  EXPECT_EQ(turbulence.type, components::FETurbulenceComponent::Type::Turbulence);
  EXPECT_FALSE(turbulence.stitchTiles);

  const auto& offset = QueryComponent<components::FEOffsetComponent>(document, "#offset-invalid");
  EXPECT_DOUBLE_EQ(offset.dx, 0.0);
  EXPECT_DOUBLE_EQ(offset.dy, 0.0);
}

// feDropShadow dx/dy are <number>, not <length-percentage>, so percentage values are invalid and
// the attributes keep their initial value of 2.
TEST(AttributeParserTest, ExperimentalDropShadowPercentOffsetKeepsDefaults) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter id="f">
        <feDropShadow id="shadow-percent" dx="10%" dy="20%" stdDeviation="6"/>
      </filter>
    </svg>
  )");

  const auto& shadow =
      QueryComponent<components::FEDropShadowComponent>(document, "#shadow-percent");
  EXPECT_DOUBLE_EQ(shadow.dx, 2.0);
  EXPECT_DOUBLE_EQ(shadow.dy, 2.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationX, 6.0);
  EXPECT_DOUBLE_EQ(shadow.stdDeviationY, 6.0);
}

TEST(AttributeParserTest, InvalidShapeGradientAndTextPathAttributesPreserveDefaults) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <linearGradient id="linear" x1="bad" y1="bad" x2="bad" y2="bad"/>
        <radialGradient id="radial" cx="bad" cy="bad" r="bad" fx="bad" fy="bad" fr="bad"/>
      </defs>
      <line id="line" x1="bad" y1="bad" x2="bad" y2="bad"/>
      <text>
        <a id="link-spacing-glyphs" textLength="bad" lengthAdjust="spacingAndGlyphs">link</a>
      </text>
      <text>
        <tspan id="span-spacing" textLength="bad" lengthAdjust="spacing">span</tspan>
      </text>
      <text>
        <textPath id="bad-path-text" href="#path" startOffset="bad" method="bad" side="bad"
                  spacing="bad" x="bad" y="bad" dx="bad" dy="bad" rotate="bad">path</textPath>
      </text>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  auto line = QueryElement<SVGLineElement>(document, "#line");
  EXPECT_EQ(line.x1(), Lengthd());
  EXPECT_EQ(line.y1(), Lengthd());
  EXPECT_EQ(line.x2(), Lengthd());
  EXPECT_EQ(line.y2(), Lengthd());

  auto linear = QueryElement<SVGLinearGradientElement>(document, "#linear");
  EXPECT_EQ(linear.x1(), std::nullopt);
  EXPECT_EQ(linear.y1(), std::nullopt);
  EXPECT_EQ(linear.x2(), std::nullopt);
  EXPECT_EQ(linear.y2(), std::nullopt);

  auto radial = QueryElement<SVGRadialGradientElement>(document, "#radial");
  EXPECT_EQ(radial.cx(), std::nullopt);
  EXPECT_EQ(radial.cy(), std::nullopt);
  EXPECT_EQ(radial.r(), std::nullopt);
  EXPECT_EQ(radial.fx(), std::nullopt);
  EXPECT_EQ(radial.fy(), std::nullopt);
  EXPECT_EQ(radial.fr(), std::nullopt);

  auto link = QueryElement<SVGAElement>(document, "#link-spacing-glyphs");
  EXPECT_EQ(link.textLength(), std::nullopt);
  EXPECT_EQ(link.lengthAdjust(), LengthAdjust::SpacingAndGlyphs);

  auto span = QueryElement<SVGTSpanElement>(document, "#span-spacing");
  EXPECT_EQ(span.textLength(), std::nullopt);
  EXPECT_EQ(span.lengthAdjust(), LengthAdjust::Spacing);

  auto pathText = QueryElement<SVGTextPathElement>(document, "#bad-path-text");
  EXPECT_EQ(pathText.startOffset(), std::nullopt);
  EXPECT_THAT(pathText.xList(), testing::IsEmpty());
  EXPECT_THAT(pathText.yList(), testing::IsEmpty());
  EXPECT_THAT(pathText.dxList(), testing::IsEmpty());
  EXPECT_THAT(pathText.dyList(), testing::IsEmpty());
  EXPECT_THAT(pathText.rotateList(), testing::IsEmpty());

  const auto& pathTextComponent =
      QueryComponent<components::TextPathComponent>(document, "#bad-path-text");
  EXPECT_EQ(pathTextComponent.method, components::TextPathMethod::Align);
  EXPECT_EQ(pathTextComponent.side, components::TextPathSide::Left);
  EXPECT_EQ(pathTextComponent.spacing, components::TextPathSpacing::Exact);
}

TEST(AttributeParserTest, ExperimentalFilterSeparatorAndInvalidEnumFallbackBranches) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <filter id="f">
          <feComponentTransfer>
            <feFuncR id="func-separators" type="bad" tableValues="&#10;,&#9;0&#13;,1 "/>
          </feComponentTransfer>
          <feColorMatrix id="cm-separators" values="&#10;,&#9;1&#13;,2 "/>
          <feMorphology id="morph-second-bad" radius="5 bad"/>
          <feDisplacementMap id="disp-invalid-channels" xChannelSelector="bad"
                             yChannelSelector="bad"/>
          <feConvolveMatrix id="conv-order-second-bad" order="2 bad"
                            kernelMatrix="&#10;,&#9;1&#13;,2 " edgeMode="bad"
                            preserveAlpha="bad"/>
          <feTurbulence id="turb-second-bad" baseFrequency="0.25 bad" type="bad"
                        stitchTiles="bad"/>
        </filter>
      </defs>
    </svg>
  )");

  const auto funcView = document.registry().view<components::FEFuncComponent>();
  const components::FEFuncComponent* func = nullptr;
  for (const Entity entity : funcView) {
    const auto& candidate = funcView.get<components::FEFuncComponent>(entity);
    if (candidate.channel == components::FEFuncComponent::Channel::R) {
      func = &candidate;
      break;
    }
  }
  ASSERT_NE(func, nullptr);
  EXPECT_EQ(func->type, components::FEFuncComponent::FuncType::Identity);
  EXPECT_THAT(func->tableValues, testing::IsEmpty());

  EXPECT_THAT(QueryComponent<components::FEColorMatrixComponent>(document, "#cm-separators").values,
              testing::IsEmpty());

  const auto& morphology =
      QueryComponent<components::FEMorphologyComponent>(document, "#morph-second-bad");
  EXPECT_DOUBLE_EQ(morphology.radiusX, 0.0);
  EXPECT_DOUBLE_EQ(morphology.radiusY, 0.0);

  const auto& displacement =
      QueryComponent<components::FEDisplacementMapComponent>(document, "#disp-invalid-channels");
  EXPECT_EQ(displacement.xChannelSelector, components::FEDisplacementMapComponent::Channel::A);
  EXPECT_EQ(displacement.yChannelSelector, components::FEDisplacementMapComponent::Channel::A);

  const auto& convolve =
      QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv-order-second-bad");
  EXPECT_EQ(convolve.orderX, 3);
  EXPECT_EQ(convolve.orderY, 3);
  EXPECT_THAT(convolve.kernelMatrix, testing::IsEmpty());
  EXPECT_EQ(convolve.edgeMode, components::FEConvolveMatrixComponent::EdgeMode::Duplicate);
  EXPECT_FALSE(convolve.preserveAlpha);

  const auto& turbulence =
      QueryComponent<components::FETurbulenceComponent>(document, "#turb-second-bad");
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyX, 0.0);
  EXPECT_DOUBLE_EQ(turbulence.baseFrequencyY, 0.0);
  EXPECT_EQ(turbulence.type, components::FETurbulenceComponent::Type::Turbulence);
  EXPECT_FALSE(turbulence.stitchTiles);
}

TEST(AttributeParserTest, TextAnchorAndPathAttributes) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <defs>
        <path id="path" d="M0,0 H100"/>
      </defs>
      <text id="text" x="1 2" y="3 4" dx="5 6" dy="7 8" rotate="10 20"
            textLength="30" lengthAdjust="spacing">Text</text>
      <text>
        <a id="link" xlink:href="#legacy" x="11 12" y="13 14" dx="15 16" dy="17 18"
           rotate="19 20" textLength="21" lengthAdjust="spacing">link</a>
      </text>
      <text>
        <textPath id="path-text" href="#path" startOffset="50%" method="align"
                  side="left" spacing="exact" x="22 23" y="24 25" dx="26 27" dy="28 29"
                  rotate="30 31" textLength="32" lengthAdjust="spacingAndGlyphs">path</textPath>
      </text>
      <text>
        <textPath id="path-text-variant" xlink:href="#path" method="stretch"
                  side="right" spacing="auto">variant</textPath>
      </text>
      <text id="invalid-text" lengthAdjust="bad" x="1,,2" y="3,,4" dx="5,,6"
            dy="7,,8" rotate="9deg extra">bad</text>
      <text>
        <a id="invalid-link" x="1,,2" y="3,,4" dx="5,,6" dy="7,,8"
           rotate="9deg extra" textLength="bad" lengthAdjust="spacingAndGlyphs">bad</a>
      </text>
      <text>
        <tspan id="invalid-tspan" x="1,,2" y="3,,4" dx="5,,6" dy="7,,8"
               rotate="9deg extra" textLength="bad" lengthAdjust="spacingAndGlyphs">bad</tspan>
      </text>
      <text>
        <textPath id="invalid-path-text" x="1,,2" y="3,,4" dx="5,,6" dy="7,,8"
                  rotate="9deg extra">bad</textPath>
      </text>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  auto text = QueryElement<SVGTextElement>(document, "#text");
  EXPECT_THAT(text.xList(), testing::ElementsAre(Lengthd(1), Lengthd(2)));
  EXPECT_THAT(text.yList(), testing::ElementsAre(Lengthd(3), Lengthd(4)));
  EXPECT_THAT(text.dxList(), testing::ElementsAre(Lengthd(5), Lengthd(6)));
  EXPECT_THAT(text.dyList(), testing::ElementsAre(Lengthd(7), Lengthd(8)));
  EXPECT_THAT(text.rotateList(), testing::ElementsAre(10.0, 20.0));
  EXPECT_THAT(text.textLength(), testing::Optional(Lengthd(30)));
  EXPECT_EQ(text.lengthAdjust(), LengthAdjust::Spacing);

  auto link = QueryElement<SVGAElement>(document, "#link");
  EXPECT_THAT(link.href(), testing::Optional(RcString("#legacy")));
  EXPECT_THAT(link.xList(), testing::ElementsAre(Lengthd(11), Lengthd(12)));
  EXPECT_THAT(link.yList(), testing::ElementsAre(Lengthd(13), Lengthd(14)));
  EXPECT_THAT(link.dxList(), testing::ElementsAre(Lengthd(15), Lengthd(16)));
  EXPECT_THAT(link.dyList(), testing::ElementsAre(Lengthd(17), Lengthd(18)));
  EXPECT_THAT(link.rotateList(), testing::ElementsAre(19.0, 20.0));
  EXPECT_THAT(link.textLength(), testing::Optional(Lengthd(21)));
  EXPECT_EQ(link.lengthAdjust(), LengthAdjust::Spacing);

  auto pathText = QueryElement<SVGTextPathElement>(document, "#path-text");
  EXPECT_THAT(pathText.href(), testing::Optional(RcString("#path")));
  EXPECT_THAT(pathText.startOffset(), testing::Optional(Lengthd(50, Lengthd::Unit::Percent)));
  EXPECT_THAT(pathText.xList(), testing::ElementsAre(Lengthd(22), Lengthd(23)));
  EXPECT_THAT(pathText.yList(), testing::ElementsAre(Lengthd(24), Lengthd(25)));
  EXPECT_THAT(pathText.dxList(), testing::ElementsAre(Lengthd(26), Lengthd(27)));
  EXPECT_THAT(pathText.dyList(), testing::ElementsAre(Lengthd(28), Lengthd(29)));
  EXPECT_THAT(pathText.rotateList(),
              testing::ElementsAre(DoubleNear(30.0, 1e-12), DoubleNear(31.0, 1e-12)));
  EXPECT_THAT(pathText.textLength(), testing::Optional(Lengthd(32)));
  EXPECT_EQ(pathText.lengthAdjust(), LengthAdjust::SpacingAndGlyphs);
  const auto& pathTextComponent =
      QueryComponent<components::TextPathComponent>(document, "#path-text");
  EXPECT_EQ(pathTextComponent.method, components::TextPathMethod::Align);
  EXPECT_EQ(pathTextComponent.side, components::TextPathSide::Left);
  EXPECT_EQ(pathTextComponent.spacing, components::TextPathSpacing::Exact);

  const auto& pathTextVariant =
      QueryComponent<components::TextPathComponent>(document, "#path-text-variant");
  EXPECT_EQ(pathTextVariant.href, "#path");
  EXPECT_EQ(pathTextVariant.method, components::TextPathMethod::Stretch);
  EXPECT_EQ(pathTextVariant.side, components::TextPathSide::Right);
  EXPECT_EQ(pathTextVariant.spacing, components::TextPathSpacing::Auto);

  auto invalidText = QueryElement<SVGTextElement>(document, "#invalid-text");
  EXPECT_EQ(invalidText.lengthAdjust(), LengthAdjust::Spacing);
  auto invalidLink = QueryElement<SVGAElement>(document, "#invalid-link");
  EXPECT_EQ(invalidLink.lengthAdjust(), LengthAdjust::SpacingAndGlyphs);
  auto invalidTspan = QueryElement<SVGTSpanElement>(document, "#invalid-tspan");
  EXPECT_EQ(invalidTspan.lengthAdjust(), LengthAdjust::SpacingAndGlyphs);
  (void)QueryElement<SVGTextPathElement>(document, "#invalid-path-text");

  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Invalid lengthAdjust value"))));
  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(
                  testing::Field(&ParseDiagnostic::reason, testing::HasSubstr("Invalid rotate"))));
}

TEST(AttributeParserTest, TextPathInlinePathAttribute) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <defs><path id="path" d="M0,0 H100"/></defs>
      <text><textPath id="inline-path" path="M 1 2 L 3 4">a</textPath></text>
      <text><textPath id="invalid-inline-path" path="q" xlink:href="#path">b</textPath></text>
      <text><textPath id="partial-inline-path" path="M 1 2 L 3 4 q">c</textPath></text>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  const auto& inlinePath = QueryComponent<components::TextPathComponent>(document, "#inline-path");
  ASSERT_TRUE(inlinePath.inlinePath.has_value());
  EXPECT_THAT(inlinePath.inlinePath->points(),
              testing::ElementsAre(Vector2Near(1.0, 2.0), Vector2Near(3.0, 4.0)));

  // An unparsable `path` stores no geometry, so `href` still supplies the path.
  const auto& invalidInlinePath =
      QueryComponent<components::TextPathComponent>(document, "#invalid-inline-path");
  EXPECT_THAT(invalidInlinePath.inlinePath, testing::Eq(std::nullopt));
  EXPECT_EQ(invalidInlinePath.href, "#path");

  // Path data is kept up to but not including the command holding the first error, per SVG 2
  // error handling, so a partially valid value still stores its prefix.
  const auto& partialInlinePath =
      QueryComponent<components::TextPathComponent>(document, "#partial-inline-path");
  ASSERT_TRUE(partialInlinePath.inlinePath.has_value());
  EXPECT_THAT(partialInlinePath.inlinePath->points(),
              testing::ElementsAre(Vector2Near(1.0, 2.0), Vector2Near(3.0, 4.0)));
}

// --- Length parsing edge cases ---

TEST(AttributeParserTest, LengthTrailingDataWarnsAndKeepsDefault) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <line id="line" x1="1 2"/>
      <mask id="mask" x="bad" y="bad" width="bad" height="bad"/>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  // Trailing data invalidates the whole attribute, keeping the default value.
  auto line = QueryElement<SVGLineElement>(document, "#line");
  EXPECT_EQ(line.x1(), Lengthd());

  // Invalid mask geometry values keep the auto (nullopt) defaults.
  auto mask = QueryElement<SVGMaskElement>(document, "#mask");
  EXPECT_EQ(mask.x(), std::nullopt);
  EXPECT_EQ(mask.y(), std::nullopt);
  EXPECT_EQ(mask.width(), std::nullopt);
  EXPECT_EQ(mask.height(), std::nullopt);

  EXPECT_THAT(
      warningSink.warnings(),
      testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                       testing::HasSubstr("Unexpected data at end of attribute"))));
}

TEST(AttributeParserTest, MarkerOrientTrailingDataAndInvalidLengths) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <marker id="m" orient="45 extra" markerHeight="bad" refX="bad" refY="bad"/>
      </defs>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  auto marker = QueryElement<SVGMarkerElement>(document, "#m");

  // The angle before the extra data is still applied, with a warning.
  EXPECT_EQ(marker.orient().type(), MarkerOrient::Type::Angle);
  EXPECT_NEAR(marker.orient().computeAngleRadians(Vector2d(1.0, 0.0)),
              45.0 * MathConstants<double>::kDegToRad, 1e-9);

  // Invalid lengths keep the SVG defaults: markerHeight=3, refX=0, refY=0.
  EXPECT_THAT(marker.markerHeight(), LengthIs(DoubleNear(3.0, 0.001), Lengthd::Unit::None));
  EXPECT_THAT(marker.refX(), LengthIs(DoubleNear(0.0, 0.001), Lengthd::Unit::None));
  EXPECT_THAT(marker.refY(), LengthIs(DoubleNear(0.0, 0.001), Lengthd::Unit::None));

  EXPECT_THAT(
      warningSink.warnings(),
      testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                       testing::HasSubstr("Unexpected data after angle value"))));
}

TEST(AttributeParserTest, ImageInvalidPreserveAspectRatioKeepsDefault) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <image id="img" width="10" height="10" href="test.png" preserveAspectRatio="bad"/>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  auto image = QueryElement<SVGImageElement>(document, "#img");
  EXPECT_EQ(image.preserveAspectRatio(), PreserveAspectRatio());

  EXPECT_THAT(warningSink.warnings(), testing::Contains(testing::Field(
                                          &ParseDiagnostic::reason, testing::HasSubstr("align"))));
}

// --- Filter enum and separator edge cases ---

TEST(AttributeParserTest, FilterEnumInvalidValuesKeepDefaults) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter id="f" color-interpolation-filters="bad">
        <feGaussianBlur id="blur" stdDeviation="1" edgeMode="bad"/>
        <feBlend id="blend" mode="bad"/>
        <feMorphology id="morph" operator="bad"/>
      </filter>
    </svg>
  )");

  // The invalid value is ignored, leaving color-interpolation-filters unset.
  EXPECT_EQ(QueryComponent<components::FilterComponent>(document, "#f").colorInterpolationFilters,
            std::nullopt);
  EXPECT_EQ(QueryComponent<components::FEGaussianBlurComponent>(document, "#blur").edgeMode,
            components::FEGaussianBlurComponent::EdgeMode::None);
  EXPECT_EQ(QueryComponent<components::FEBlendComponent>(document, "#blend").mode,
            components::FEBlendComponent::Mode::Normal);
  EXPECT_EQ(QueryComponent<components::FEMorphologyComponent>(document, "#morph").op,
            components::FEMorphologyComponent::Operator::Erode);
}

TEST(AttributeParserTest, FilterSeparatorAndInvalidFirstNumberBranches) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter id="f">
        <feMorphology id="morph" radius="1 , 2 , "/>
        <feConvolveMatrix id="conv" order="4,2" kernelMatrix="1 0 0 1 0 0 1 0"/>
        <feTurbulence id="turb-bad" baseFrequency="bad"/>
        <feTurbulence id="turb-comma" baseFrequency="0.25,0.75"/>
      </filter>
    </svg>
  )");

  // Comma-and-space separators between the two radius values, plus trailing separators.
  const auto& morph = QueryComponent<components::FEMorphologyComponent>(document, "#morph");
  EXPECT_DOUBLE_EQ(morph.radiusX, 1.0);
  EXPECT_DOUBLE_EQ(morph.radiusY, 2.0);

  const auto& conv = QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv");
  EXPECT_EQ(conv.orderX, 4);
  EXPECT_EQ(conv.orderY, 2);
  EXPECT_EQ(conv.kernelUnitLength, std::nullopt);

  // An invalid first number leaves the defaults untouched.
  const auto& turbBad = QueryComponent<components::FETurbulenceComponent>(document, "#turb-bad");
  EXPECT_DOUBLE_EQ(turbBad.baseFrequencyX, 0.0);
  EXPECT_DOUBLE_EQ(turbBad.baseFrequencyY, 0.0);

  const auto& turbComma =
      QueryComponent<components::FETurbulenceComponent>(document, "#turb-comma");
  EXPECT_DOUBLE_EQ(turbComma.baseFrequencyX, 0.25);
  EXPECT_DOUBLE_EQ(turbComma.baseFrequencyY, 0.75);
}

TEST(AttributeParserTest, ConvolveMatrixKernelUnitLengthAndTrailingGarbage) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter id="f">
        <feConvolveMatrix id="single" kernelUnitLength="2.5"/>
        <feConvolveMatrix id="pair" kernelUnitLength="1.5, 3"/>
        <feConvolveMatrix id="zero" kernelUnitLength="0"/>
        <feConvolveMatrix id="neg" kernelUnitLength="2 -1"/>
        <feConvolveMatrix id="extra" kernelUnitLength="1 2 3"/>
        <feConvolveMatrix id="garbage" divisor="2px" bias="0.5px" kernelUnitLength="2px"/>
      </filter>
    </svg>
  )");

  const auto& single = QueryComponent<components::FEConvolveMatrixComponent>(document, "#single");
  EXPECT_THAT(single.kernelUnitLength, testing::Optional(Vector2d(2.5, 2.5)));

  const auto& pair = QueryComponent<components::FEConvolveMatrixComponent>(document, "#pair");
  EXPECT_THAT(pair.kernelUnitLength, testing::Optional(Vector2d(1.5, 3.0)));

  const auto& zero = QueryComponent<components::FEConvolveMatrixComponent>(document, "#zero");
  EXPECT_EQ(zero.kernelUnitLength, std::nullopt);

  const auto& neg = QueryComponent<components::FEConvolveMatrixComponent>(document, "#neg");
  EXPECT_EQ(neg.kernelUnitLength, std::nullopt);

  const auto& extra = QueryComponent<components::FEConvolveMatrixComponent>(document, "#extra");
  EXPECT_EQ(extra.kernelUnitLength, std::nullopt);

  const auto& garbage = QueryComponent<components::FEConvolveMatrixComponent>(document, "#garbage");
  EXPECT_EQ(garbage.divisor, std::nullopt);
  EXPECT_DOUBLE_EQ(garbage.bias, 0.0);
  EXPECT_EQ(garbage.kernelUnitLength, std::nullopt);
}

// --- Animation attribute edge cases ---

TEST(AttributeParserTest, AnimateValueListEdgeCases) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect width="10" height="10">
        <animate id="a1" attributeName="fill" values="red ;; blue " calcMode="linear"/>
        <animate id="a2" attributeName="width" keyTimes="0;0.25 0.5;1"/>
        <animate id="a3" attributeName="width" keyTimes="0;bad;1"/>
      </rect>
    </svg>
  )");

  // Empty items are dropped and surrounding whitespace is trimmed.
  const auto& a1 = QueryComponent<components::AnimateValueComponent>(document, "#a1");
  EXPECT_THAT(a1.values, testing::ElementsAre("red", "blue"));
  EXPECT_EQ(a1.calcMode, components::CalcMode::Linear);

  // A semicolon group may contain multiple whitespace-separated numbers.
  const auto& a2 = QueryComponent<components::AnimateValueComponent>(document, "#a2");
  EXPECT_THAT(a2.keyTimes, testing::ElementsAre(0.0, 0.25, 0.5, 1.0));

  // A malformed entry rejects the entire key-time list.
  const auto& a3 = QueryComponent<components::AnimateValueComponent>(document, "#a3");
  EXPECT_THAT(a3.keyTimes, testing::IsEmpty());
  EXPECT_EQ(a3.valid, false);
}

TEST(AttributeParserTest, AnimationTimingAttributeEdgeCases) {
  SVGParser::Options options;
  options.enableExperimental = true;
  options.disableUserAttributes = false;

  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect width="10" height="10">
        <animate id="a1" attributeName="width" begin="5s; 2s; 10s" end="indefinite"
                 fill="remove" repeatCount="indefinite" restart="always" min="1s" max="4s"
                 data-user="kept"/>
        <animate id="a2" attributeName="width" dur="bad" repeatCount="bad" repeatDur="bad"
                 min="bad" max="bad"/>
        <animate id="a3" attributeName="width" dur="0s"/>
        <animate id="a4" attributeName="width" dur="-1s"/>
      </rect>
    </svg>
  )",
                                           warningSink, options);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  const auto& t1 = QueryComponent<components::AnimationTimingComponent>(document, "#a1");
  // The earliest offset in the begin list wins.
  ASSERT_TRUE(t1.beginOffset.has_value());
  EXPECT_DOUBLE_EQ(t1.beginOffset->seconds(), 2.0);
  // "indefinite" is recorded but produces no end offset.
  EXPECT_EQ(t1.endValue, "indefinite");
  EXPECT_EQ(t1.endOffset, std::nullopt);
  EXPECT_EQ(t1.fill, components::AnimationFill::Remove);
  ASSERT_TRUE(t1.repeatCount.has_value());
  EXPECT_EQ(*t1.repeatCount, std::numeric_limits<double>::infinity());
  EXPECT_EQ(t1.restart, components::AnimationRestart::Always);
  ASSERT_TRUE(t1.min.has_value());
  EXPECT_DOUBLE_EQ(t1.min->seconds(), 1.0);
  ASSERT_TRUE(t1.max.has_value());
  EXPECT_DOUBLE_EQ(t1.max->seconds(), 4.0);

  // Attributes not handled by the animation specialization fall through to the common path.
  auto animate1 = document.querySelector("#a1");
  ASSERT_TRUE(animate1.has_value());
  EXPECT_THAT(animate1->getAttribute("data-user"), testing::Optional(RcString("kept")));

  // Invalid clock and number values leave the timing defaults untouched.
  const auto& t2 = QueryComponent<components::AnimationTimingComponent>(document, "#a2");
  EXPECT_EQ(t2.dur, std::nullopt);
  EXPECT_EQ(t2.repeatCount, std::nullopt);
  EXPECT_EQ(t2.repeatDur, std::nullopt);
  EXPECT_EQ(t2.min, std::nullopt);
  EXPECT_EQ(t2.max, std::nullopt);

  // Non-positive dur values are ignored so the simple duration remains indefinite.
  const auto& t3 = QueryComponent<components::AnimationTimingComponent>(document, "#a3");
  EXPECT_EQ(t3.dur, std::nullopt);
  const auto& t4 = QueryComponent<components::AnimationTimingComponent>(document, "#a4");
  EXPECT_EQ(t4.dur, std::nullopt);
}

TEST(AttributeParserTest, AnimateTransformSkewYHrefAndSetAttributes) {
  SVGParser::Options options;
  options.enableExperimental = true;
  options.disableUserAttributes = false;

  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="r" width="10" height="10"/>
      <animateTransform id="at" attributeName="transform" type="skewY" href="#r"
                        from="0" to="45"/>
      <set id="st" attributeName="width" to="20" href="#r" data-user="kept"/>
    </svg>
  )",
                                           warningSink, options);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  const auto& transformComp =
      QueryComponent<components::AnimateTransformComponent>(document, "#at");
  EXPECT_EQ(transformComp.type, components::TransformAnimationType::SkewY);
  EXPECT_EQ(transformComp.href, "#r");

  const auto& setComp = QueryComponent<components::SetAnimationComponent>(document, "#st");
  EXPECT_EQ(setComp.href, "#r");

  // Attributes not handled by the set specialization fall through to the common path.
  auto set = document.querySelector("#st");
  ASSERT_TRUE(set.has_value());
  EXPECT_THAT(set->getAttribute("data-user"), testing::Optional(RcString("kept")));
}

// --- Text positioning list errors ---

TEST(AttributeParserTest, InvalidPositioningListsWarnAndAreEmpty) {
  ParseWarningSink warningSink;
  auto maybeDocument = SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="text" rotate="45,">one</text>
      <text>
        <a id="link" rotate="45," lengthAdjust="bad" x="1 bad" y="2 bad" dx="3 bad"
           dy="4 bad">two</a>
      </text>
      <text>
        <tspan id="span" rotate="45," lengthAdjust="bad">three</tspan>
      </text>
      <text>
        <textPath id="path-text" rotate="45,">four</textPath>
      </text>
    </svg>
  )",
                                           warningSink);
  ASSERT_TRUE(maybeDocument.hasResult());
  auto document = std::move(maybeDocument).result();

  // One error makes the whole list invalid; it is reported as a warning.
  EXPECT_THAT(QueryElement<SVGTextElement>(document, "#text").rotateList(), testing::IsEmpty());

  auto link = QueryElement<SVGAElement>(document, "#link");
  EXPECT_THAT(link.rotateList(), testing::IsEmpty());
  // Invalid lengthAdjust on <a> keeps the default.
  EXPECT_EQ(link.lengthAdjust(), LengthAdjust::Spacing);
  EXPECT_THAT(link.xList(), testing::IsEmpty());
  EXPECT_THAT(link.yList(), testing::IsEmpty());
  EXPECT_THAT(link.dxList(), testing::IsEmpty());
  EXPECT_THAT(link.dyList(), testing::IsEmpty());

  auto span = QueryElement<SVGTSpanElement>(document, "#span");
  EXPECT_THAT(span.rotateList(), testing::IsEmpty());
  EXPECT_EQ(span.lengthAdjust(), LengthAdjust::Spacing);

  EXPECT_THAT(QueryElement<SVGTextPathElement>(document, "#path-text").rotateList(),
              testing::IsEmpty());

  EXPECT_THAT(warningSink.warnings(),
              testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                               testing::HasSubstr("Unexpected trailing comma")))
                  .Times(4));
}

TEST(AttributeParserTest, FilterIntegerAttributesRejectNonFiniteNumbers) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <filter>
        <feConvolveMatrix id="conv" order="1e20 -1e20"
                          targetX="1e20" targetY="-1e20"/>
        <feTurbulence id="turb" numOctaves="1e20"/>
      </filter>
    </svg>
  )");

  const auto& convolve = QueryComponent<components::FEConvolveMatrixComponent>(document, "#conv");
  EXPECT_EQ(convolve.orderX, 3);
  EXPECT_EQ(convolve.orderY, 3);
  EXPECT_EQ(convolve.targetX, std::nullopt);
  EXPECT_EQ(convolve.targetY, std::nullopt);
  EXPECT_EQ(QueryComponent<components::FETurbulenceComponent>(document, "#turb").numOctaves, 1);
}

TEST(AttributeParserTest, TransferFunctionsParseCommonIdentityAttributes) {
  for (const std::string tag : {"feFuncR", "feFuncG", "feFuncB", "feFuncA"}) {
    SCOPED_TRACE(tag);
    auto document = ParseSVGExperimental(
        "<svg xmlns='http://www.w3.org/2000/svg'><filter><feComponentTransfer><" + tag +
        " id='channel' class='transfer' type='linear'/></feComponentTransfer></filter></svg>");
    auto element = document.querySelector(tag);
    ASSERT_THAT(element, testing::Ne(std::nullopt));
    EXPECT_THAT(element->id().str(), testing::Eq("channel"));
    EXPECT_THAT(element->className().str(), testing::Eq("transfer"));
  }
}

TEST(AttributeParserTest, AElementHrefPrecedesXLinkHrefInBothOrders) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <a id="href-first" href="https://example.test/href" xlink:href="https://example.test/xlink"/>
      <a id="xlink-first" xlink:href="https://example.test/xlink" href="https://example.test/href"/>
      <a id="xlink-only" xlink:href="https://example.test/xlink"/>
      <a id="empty-href" href="" xlink:href="https://example.test/xlink"/>
    </svg>
  )");

  EXPECT_EQ(QueryElement<SVGAElement>(document, "#href-first").href(), "https://example.test/href");
  EXPECT_EQ(QueryElement<SVGAElement>(document, "#xlink-first").href(),
            "https://example.test/href");
  EXPECT_EQ(QueryElement<SVGAElement>(document, "#xlink-only").href(),
            "https://example.test/xlink");
  EXPECT_EQ(QueryElement<SVGAElement>(document, "#empty-href").href(), std::nullopt);
}

TEST(AttributeParserTest, ImageElementHrefPrecedesXLinkHrefInBothOrders) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <image id="href-first" href="href.png" xlink:href="xlink.png"/>
      <image id="xlink-first" xlink:href="xlink.png" href="href.png"/>
      <image id="xlink-only" xlink:href="xlink.png"/>
      <image id="empty-href" href="" xlink:href="xlink.png"/>
    </svg>
  )");

  EXPECT_EQ(QueryElement<SVGImageElement>(document, "#href-first").href(), "href.png");
  EXPECT_EQ(QueryElement<SVGImageElement>(document, "#xlink-first").href(), "href.png");
  EXPECT_EQ(QueryElement<SVGImageElement>(document, "#xlink-only").href(), "xlink.png");
  EXPECT_EQ(QueryElement<SVGImageElement>(document, "#empty-href").href(), "");
}

TEST(AttributeParserTest, FEImageElementHrefPrecedesXLinkHrefInBothOrders) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <filter>
        <feImage id="href-first" href="#href-target" xlink:href="#xlink-target"/>
        <feImage id="xlink-first" xlink:href="#xlink-target" href="#href-target"/>
        <feImage id="xlink-only" xlink:href="#xlink-target"/>
        <feImage id="empty-href" href="" xlink:href="#xlink-target"/>
      </filter>
    </svg>
  )");

  EXPECT_EQ(QueryComponent<components::FEImageComponent>(document, "#href-first").href,
            "#href-target");
  EXPECT_EQ(QueryComponent<components::ImageComponent>(document, "#href-first").href,
            "#href-target");
  EXPECT_EQ(QueryComponent<components::FEImageComponent>(document, "#xlink-first").href,
            "#href-target");
  EXPECT_EQ(QueryComponent<components::ImageComponent>(document, "#xlink-first").href,
            "#href-target");
  EXPECT_EQ(QueryComponent<components::FEImageComponent>(document, "#xlink-only").href,
            "#xlink-target");
  EXPECT_EQ(QueryComponent<components::ImageComponent>(document, "#xlink-only").href,
            "#xlink-target");
  EXPECT_EQ(QueryComponent<components::FEImageComponent>(document, "#empty-href").href, "");
  auto emptyEl = document.querySelector("#empty-href");
  ASSERT_TRUE(emptyEl.has_value());
  EXPECT_FALSE(emptyEl->entityHandle().all_of<components::ImageComponent>());
}

TEST(AttributeParserTest, TextPathElementHrefPrecedesXLinkHrefInBothOrders) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <defs>
        <path id="href-path" d="M 0 0 L 10 0"/>
        <path id="xlink-path" d="M 0 10 L 10 10"/>
      </defs>
      <text>
        <textPath id="href-first" href="#href-path" xlink:href="#xlink-path">a</textPath>
        <textPath id="xlink-first" xlink:href="#xlink-path" href="#href-path">b</textPath>
        <textPath id="xlink-only" xlink:href="#xlink-path">c</textPath>
        <textPath id="empty-href" href="" xlink:href="#xlink-path">d</textPath>
      </text>
    </svg>
  )");

  EXPECT_EQ(QueryElement<SVGTextPathElement>(document, "#href-first").href(), "#href-path");
  EXPECT_EQ(QueryElement<SVGTextPathElement>(document, "#xlink-first").href(), "#href-path");
  EXPECT_EQ(QueryElement<SVGTextPathElement>(document, "#xlink-only").href(), "#xlink-path");
  EXPECT_EQ(QueryElement<SVGTextPathElement>(document, "#empty-href").href(), std::nullopt);
}

TEST(AttributeParserTest, FilterElementHrefPrecedesXLinkHrefInBothOrders) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <defs>
        <filter id="href-first" href="#href-filter" xlink:href="#xlink-filter"/>
        <filter id="xlink-first" xlink:href="#xlink-filter" href="#href-filter"/>
        <filter id="xlink-only" xlink:href="#xlink-filter"/>
        <filter id="empty-href" href="" xlink:href="#xlink-filter"/>
      </defs>
    </svg>
  )");

  const auto hrefOf = [&](const char* selector) -> std::optional<RcString> {
    const auto& filter = QueryComponent<components::FilterComponent>(document, selector);
    return filter.href ? std::optional<RcString>(filter.href->href) : std::nullopt;
  };
  EXPECT_EQ(hrefOf("#href-first"), RcString("#href-filter"));
  EXPECT_EQ(hrefOf("#xlink-first"), RcString("#href-filter"));
  EXPECT_EQ(hrefOf("#xlink-only"), RcString("#xlink-filter"));
  EXPECT_EQ(hrefOf("#empty-href"), std::nullopt);
}

TEST(AttributeParserTest, FilterNumberAttributesRejectInvalidAndAcceptWhitespaceAndCommas) {
  auto document = ParseSVGExperimental(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <filter id="f">
          <feGaussianBlur id="blur-ws" stdDeviation=" 1.5 2.5 "/>
          <feGaussianBlur id="blur-comma" stdDeviation="1,3"/>
          <feGaussianBlur id="blur-bad" stdDeviation="1 foo"/>
          <feDropShadow id="shadow-bad-1" stdDeviation="1 foo"/>
          <feDropShadow id="shadow-bad-2" stdDeviation="1 3 foo"/>
          <feDropShadow id="shadow-bad-3" stdDeviation="1 3 3"/>
          <feDropShadow id="shadow-overflow" stdDeviation="1 1e400"/>
          <feMorphology id="morph-bad-1" radius="1 foo"/>
          <feMorphology id="morph-bad-2" radius="1px"/>
          <feTurbulence id="turb-bad-1" baseFrequency=".1 foo"/>
          <feTurbulence id="turb-bad-2" baseFrequency=".1 .3 foo"/>
          <feColorMatrix id="cm-trailing-bad" values="1 0 foo"/>
          <feColorMatrix id="cm-leading-comma" values=", 1 0"/>
          <feColorMatrix id="cm-double-comma" values="1,,0"/>
          <feConvolveMatrix id="conv-bad-order-1" order="2 foo"/>
          <feConvolveMatrix id="conv-bad-order-2" order="2 2 2"/>
          <feConvolveMatrix id="conv-bad-order-3" order="2 0"/>
          <feConvolveMatrix id="conv-bad-order-4" order="2 -1"/>
          <feConvolveMatrix id="conv-bad-order-5" order="2px"/>
          <feConvolveMatrix id="conv-bad-divisor" divisor="5 foo" bias=".2 foo"/>
          <feConvolveMatrix id="conv-bad-kernel-1" kernelMatrix="1 2 foo"/>
          <feConvolveMatrix id="conv-bad-kernel-2" kernelMatrix=", 1 2"/>
          <feConvolveMatrix id="conv-bad-kernel-3" kernelMatrix="1,,2"/>
          <feComponentTransfer>
            <feFuncR id="func-leading-comma" type="table" tableValues=", 0 1"/>
            <feFuncG id="func-double-comma" type="table" tableValues="0,,1"/>
          </feComponentTransfer>
        </filter>
      </defs>
    </svg>
  )");

  using components::FEConvolveMatrixComponent;
  using components::FEDropShadowComponent;
  using components::FEGaussianBlurComponent;
  using components::FEMorphologyComponent;
  using components::FETurbulenceComponent;
  using testing::AllOf;
  using testing::DoubleEq;
  using testing::Field;

  EXPECT_THAT(QueryComponent<FEGaussianBlurComponent>(document, "#blur-ws"),
              AllOf(Field(&FEGaussianBlurComponent::stdDeviationX, DoubleEq(1.5)),
                    Field(&FEGaussianBlurComponent::stdDeviationY, DoubleEq(2.5))));
  EXPECT_THAT(QueryComponent<FEGaussianBlurComponent>(document, "#blur-comma"),
              AllOf(Field(&FEGaussianBlurComponent::stdDeviationX, DoubleEq(1.0)),
                    Field(&FEGaussianBlurComponent::stdDeviationY, DoubleEq(3.0))));
  EXPECT_THAT(QueryComponent<FEGaussianBlurComponent>(document, "#blur-bad"),
              AllOf(Field(&FEGaussianBlurComponent::stdDeviationX, DoubleEq(0.0)),
                    Field(&FEGaussianBlurComponent::stdDeviationY, DoubleEq(0.0))));

  for (const char* selector :
       {"#shadow-bad-1", "#shadow-bad-2", "#shadow-bad-3", "#shadow-overflow"}) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(QueryComponent<FEDropShadowComponent>(document, selector),
                AllOf(Field(&FEDropShadowComponent::stdDeviationX, DoubleEq(2.0)),
                      Field(&FEDropShadowComponent::stdDeviationY, DoubleEq(2.0))));
  }

  for (const char* selector : {"#morph-bad-1", "#morph-bad-2"}) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(QueryComponent<FEMorphologyComponent>(document, selector),
                AllOf(Field(&FEMorphologyComponent::radiusX, DoubleEq(0.0)),
                      Field(&FEMorphologyComponent::radiusY, DoubleEq(0.0))));
  }

  for (const char* selector : {"#turb-bad-1", "#turb-bad-2"}) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(QueryComponent<FETurbulenceComponent>(document, selector),
                AllOf(Field(&FETurbulenceComponent::baseFrequencyX, DoubleEq(0.0)),
                      Field(&FETurbulenceComponent::baseFrequencyY, DoubleEq(0.0))));
  }

  for (const char* selector : {"#cm-trailing-bad", "#cm-leading-comma", "#cm-double-comma"}) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(QueryComponent<components::FEColorMatrixComponent>(document, selector).values,
                testing::IsEmpty());
  }

  for (const char* selector : {"#conv-bad-order-1", "#conv-bad-order-2", "#conv-bad-order-3",
                               "#conv-bad-order-4", "#conv-bad-order-5"}) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(QueryComponent<FEConvolveMatrixComponent>(document, selector),
                AllOf(Field(&FEConvolveMatrixComponent::orderX, 3),
                      Field(&FEConvolveMatrixComponent::orderY, 3)));
  }

  EXPECT_THAT(QueryComponent<FEConvolveMatrixComponent>(document, "#conv-bad-divisor"),
              AllOf(Field(&FEConvolveMatrixComponent::divisor, std::nullopt),
                    Field(&FEConvolveMatrixComponent::bias, DoubleEq(0.0))));

  for (const char* selector : {"#conv-bad-kernel-1", "#conv-bad-kernel-2", "#conv-bad-kernel-3"}) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(
        QueryComponent<components::FEConvolveMatrixComponent>(document, selector).kernelMatrix,
        testing::IsEmpty());
  }

  for (const Entity entity : document.registry().view<components::FEFuncComponent>()) {
    const auto& func = document.registry().get<components::FEFuncComponent>(entity);
    EXPECT_THAT(func.tableValues, testing::IsEmpty());
  }
}

}  // namespace donner::svg::parser
