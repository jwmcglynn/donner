#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"

namespace donner::svg {
namespace {

SVGDocument ParseDocument(std::string_view input) {
  ParseWarningSink warningSink;
  auto maybeResult = parser::SVGParser::ParseSVG(input, warningSink);
  EXPECT_THAT(maybeResult, NoParseError());
  return std::move(maybeResult).result();
}

SVGGraphicsElement Graphics(SVGDocument& document, std::string_view selector) {
  std::optional<SVGElement> element = document.querySelector(selector);
  UTILS_RELEASE_ASSERT_MSG(element.has_value(), "test document is missing the queried element");
  return element->cast<SVGGraphicsElement>();
}

MATCHER_P4(IsBox, x, y, width, height,
           "is the box {" + testing::PrintToString(x) + ", " + testing::PrintToString(y) + ", " +
               testing::PrintToString(width) + ", " + testing::PrintToString(height) + "}") {
  constexpr double kTolerance = 1e-6;
  const bool matches =
      std::abs(arg.topLeft.x - x) < kTolerance && std::abs(arg.topLeft.y - y) < kTolerance &&
      std::abs(arg.width() - width) < kTolerance && std::abs(arg.height() - height) < kTolerance;
  if (!matches) {
    *result_listener << "which is {" << arg.topLeft.x << ", " << arg.topLeft.y << ", "
                     << arg.width() << ", " << arg.height() << "}";
  }
  return matches;
}

SVGBoundingBoxOptions StrokeOnly() {
  return SVGBoundingBoxOptions{.fill = false, .stroke = true};
}

MATCHER(IsNonEmptyBox, "is a non-empty box") {
  if (arg.isEmpty()) {
    *result_listener << "which is empty {" << arg.topLeft.x << ", " << arg.topLeft.y << ", "
                     << arg.width() << ", " << arg.height() << "}";
    return false;
  }
  return true;
}

auto MatchesBox(const Box2d& expected) {
  return IsBox(expected.topLeft.x, expected.topLeft.y, expected.width(), expected.height());
}

// An element that does not render because of its viewBox adds nothing to the box of an ancestor.
TEST(SVGBoundingBoxTests, ZeroSizeViewBoxContributesNothing) {
  const auto groupBox = [](std::string_view viewBox) {
    SVGDocument document = ParseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
                <symbol id="s" viewBox=")svg" +
        std::string(viewBox) +
        R"svg("><rect width="10" height="10"/></symbol>
                <g id="g">
                  <rect x="1" y="2" width="3" height="4"/>
                  <svg x="50" width="40" height="40" viewBox=")svg" +
        std::string(viewBox) +
        R"svg("><rect width="10" height="10"/></svg>
                  <use href="#s" y="50" width="40" height="40"/>
                </g></svg>)svg");
    return Graphics(document, "#g").getBBox();
  };
  EXPECT_THAT(groupBox("0 0 10 10"), IsBox(0, 0, 90, 90));
  EXPECT_THAT(groupBox("0 0 0 10"), IsBox(1, 2, 3, 4));
  EXPECT_THAT(groupBox("0 0 10 0"), IsBox(1, 2, 3, 4));
}

// The same holds for the content of a `use` in `defs`, which is instanced only for the query.
TEST(SVGBoundingBoxTests, ZeroSizeViewBoxInUseInsideDefsContributesNothing) {
  const auto useBox = [](std::string_view viewBox) {
    SVGDocument document = ParseDocument(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200"><defs>
                <symbol id="s" viewBox=")svg" +
        std::string(viewBox) +
        R"svg("><rect width="10" height="10"/></symbol>
                <g id="content">
                  <rect x="1" y="2" width="3" height="4"/>
                  <svg x="50" width="40" height="40" viewBox=")svg" +
        std::string(viewBox) +
        R"svg("><rect width="10" height="10"/></svg>
                  <use href="#s" y="50" width="40" height="40"/>
                </g>
                <use id="u" href="#content"/></defs></svg>)svg");
    return Graphics(document, "#u").getBBox();
  };
  EXPECT_THAT(useBox("0 0 10 10"), IsBox(0, 0, 90, 90));
  EXPECT_THAT(useBox("0 0 0 10"), IsBox(1, 2, 3, 4));
  EXPECT_THAT(useBox("0 0 10 0"), IsBox(1, 2, 3, 4));
}

// The example in SVG 2 section 8.10 (coords.html#BoundingBoxes), with its result table.
TEST(SVGBoundingBoxTests, SpecExampleTable) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs id="defs-1">
        <rect id="rect-1" x="20" y="20" width="40" height="40" fill="blue" />
      </defs>
      <g id="group-1">
        <use id="use-1" href="#rect-1" x="10" y="10" />
        <g id="group-2" display="none">
          <rect id="rect-2" x="10" y="10" width="100" height="100" fill="red" />
        </g>
      </g>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#defs-1").getBBox(), IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#rect-1").getBBox(), IsBox(20, 20, 40, 40));
  EXPECT_THAT(Graphics(document, "#group-1").getBBox(), IsBox(30, 30, 40, 40));
  EXPECT_THAT(Graphics(document, "#use-1").getBBox(), IsBox(30, 30, 40, 40));
  EXPECT_THAT(Graphics(document, "#group-2").getBBox(), IsBox(10, 10, 100, 100));
  EXPECT_THAT(Graphics(document, "#rect-2").getBBox(), IsBox(10, 10, 100, 100));
}

// The box is in the element's own user space: its `transform` is outside, its children's are
// inside.
TEST(SVGBoundingBoxTests, UserSpaceOfElement) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" width="400" height="400">
      <g id="group" transform="translate(5 5)">
        <rect id="rotated" width="10" height="10" transform="rotate(45)" />
      </g>
      <rect x="10" y="20" width="30" height="40" />
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#rotated").getBBox(), IsBox(0, 0, 10, 10));
  EXPECT_THAT(Graphics(document, "#group").getBBox(),
              IsBox(-std::sqrt(50.0), 0, 2 * std::sqrt(50.0), 2 * std::sqrt(50.0)));
  // The outermost svg reports its content in viewBox units, without the canvas fit.
  EXPECT_THAT(document.svgElement().getBBox(),
              IsBox(5 - std::sqrt(50.0), 5, 35 + std::sqrt(50.0), 55));
}

TEST(SVGBoundingBoxTests, NestedSvgUsesContentSpace) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g id="group">
        <svg id="nested" x="50" y="50" width="100" height="100" viewBox="0 0 50 50">
          <rect width="10" height="20" />
        </svg>
      </g>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#nested").getBBox(), IsBox(0, 0, 10, 20));
  EXPECT_THAT(Graphics(document, "#group").getBBox(), IsBox(50, 50, 20, 40));
}

// `x` and `y` of a `use` are inside its box and its `transform` is outside, as in the spec's
// example table.
TEST(SVGBoundingBoxTests, UseElement) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <rect id="r" x="20" y="20" width="40" height="40" />
        <symbol id="sym" viewBox="0 0 10 10"><rect x="1" y="2" width="3" height="4" /></symbol>
      </defs>
      <use id="moved" href="#r" x="10" y="10" transform="translate(100 0)" />
      <use id="symbolUse" href="#sym" x="5" y="5" width="20" height="20" />
      <use id="missing" href="#doesNotExist" x="10" y="10" />
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#moved").getBBox(), IsBox(30, 30, 40, 40));
  EXPECT_THAT(Graphics(document, "#symbolUse").getBBox(), IsBox(7, 9, 6, 8));
  // An unresolved reference still has a box at its position (SVG 2 section 8.10).
  EXPECT_THAT(Graphics(document, "#missing").getBBox(), IsBox(10, 10, 0, 0));
  EXPECT_THAT(Graphics(document, "#sym").getBBox(), IsBox(1, 2, 3, 4));
}

TEST(SVGBoundingBoxTests, StrokeOption) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect id="dashed" x="10" y="10" width="20" height="20" stroke="black" stroke-width="4"
            stroke-dasharray="1 50" />
      <rect id="unstroked" x="10" y="10" width="20" height="20" stroke="none" stroke-width="4" />
      <line id="line" x1="0" y1="0" x2="10" y2="0" stroke="black" stroke-width="2" />
      <g id="group">
        <rect x="10" y="10" width="20" height="20" stroke="black" stroke-width="4" />
        <rect x="40" y="40" width="5" height="5" />
      </g>
    </svg>
  )svg");

  const SVGGraphicsElement dashed = Graphics(document, "#dashed");
  EXPECT_THAT(dashed.getBBox(), IsBox(10, 10, 20, 20));
  // The dash pattern does not affect the stroke shape used for the box.
  EXPECT_THAT(dashed.getBBox({.stroke = true}), IsBox(8, 8, 24, 24));
  EXPECT_THAT(dashed.getBBox(StrokeOnly()), IsBox(8, 8, 24, 24));
  EXPECT_THAT(dashed.getBBox({.fill = false}), IsBox(0, 0, 0, 0));

  EXPECT_THAT(Graphics(document, "#unstroked").getBBox({.stroke = true}), IsBox(10, 10, 20, 20));
  EXPECT_THAT(Graphics(document, "#unstroked").getBBox(StrokeOnly()), IsBox(0, 0, 0, 0));

  const SVGGraphicsElement line = Graphics(document, "#line");
  EXPECT_THAT(line.getBBox(), IsBox(0, 0, 10, 0));
  EXPECT_THAT(line.getBBox({.stroke = true}), IsBox(0, -1, 10, 2));

  const SVGGraphicsElement group = Graphics(document, "#group");
  EXPECT_THAT(group.getBBox(), IsBox(10, 10, 35, 35));
  EXPECT_THAT(group.getBBox({.stroke = true}), IsBox(8, 8, 37, 37));
}

TEST(SVGBoundingBoxTests, StrokeOptionIsExactForCirclesAndEllipses) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" stroke="black" stroke-width="40">
      <circle id="circle" cx="50" cy="50" r="1" />
      <ellipse id="ellipse" cx="50" cy="50" rx="10" ry="5" />
      <rect id="rounded" x="40" y="40" width="20" height="10" rx="2" />
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#circle").getBBox({.stroke = true}), IsBox(29, 29, 42, 42));
  EXPECT_THAT(Graphics(document, "#ellipse").getBBox({.stroke = true}), IsBox(20, 25, 60, 50));
  EXPECT_THAT(Graphics(document, "#rounded").getBBox({.stroke = true}), IsBox(20, 20, 60, 50));
}

/// The end of a thin ellipse is a tight turn, not a corner, so the join does not change its stroke.
TEST(SVGBoundingBoxTests, StrokeOptionOfThinRotatedEllipseIgnoresTheJoin) {
  for (const std::string join : {"miter", "bevel", "round"}) {
    SCOPED_TRACE(join);
    // An ellipse with the radii 40 and 0.8 around (100, 100), rotated by 30 degrees.
    SVGDocument document = ParseDocument(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" stroke="black"
                stroke-width="30" stroke-linejoin=")" +
        join + R"("><path id="path" d="M100.4 99.3072A40 0.8 30 0 1 99.6 100.6928A40 0.8 30 0 1)" +
        R"( 100.4 99.3072Z"/></svg>)");

    // Half of the box of the ellipse is 34.6433 by 20.0120, and the stroke adds 15. The flattening
    // tolerance for bounds is 0.25, and the errors of the curve and of its joins add up.
    const Box2d box = Graphics(document, "#path").getBBox({.stroke = true});
    const auto isNear = [](double x, double y) {
      return testing::AllOf(testing::Field("x", &Vector2d::x, testing::DoubleNear(x, 0.75)),
                            testing::Field("y", &Vector2d::y, testing::DoubleNear(y, 0.75)));
    };
    EXPECT_THAT(box.topLeft, isNear(50.3567, 64.988));
    EXPECT_THAT(box.bottomRight, isNear(149.6433, 135.012));
  }
}

/// A closed subpath of one point has caps, and a lone moveto has no stroke.
TEST(SVGBoundingBoxTests, StrokeOptionIncludesCapsOfClosedPoint) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" stroke="black"
         stroke-width="60">
      <path id="square" d="M100 100Z" stroke-linecap="square" />
      <path id="round" d="M100 100Z" stroke-linecap="round" />
      <path id="open" d="M100 100" stroke-linecap="square" />
      <polygon id="polygon" points="100,100" stroke-linecap="square" />
      <path id="gap" d="M100 100Z" stroke-linecap="square" stroke-dasharray="1 1"
            stroke-dashoffset="1.5" />
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#square").getBBox(StrokeOnly()), IsBox(70, 70, 60, 60));
  EXPECT_THAT(Graphics(document, "#round").getBBox(StrokeOnly()), IsBox(70, 70, 60, 60));
  EXPECT_THAT(Graphics(document, "#open").getBBox(StrokeOnly()), IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#polygon").getBBox(StrokeOnly()), IsBox(70, 70, 60, 60));
  // SVG 2 section 8.10 computes the box as if the element had no dash pattern.
  EXPECT_THAT(Graphics(document, "#gap").getBBox(StrokeOnly()), IsBox(70, 70, 60, 60));
}

TEST(SVGBoundingBoxTests, MarkersOption) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <marker id="userSpace" markerWidth="10" markerHeight="10" refX="5" refY="5"
              markerUnits="userSpaceOnUse">
        <rect width="10" height="10" stroke="black" stroke-width="2" />
        <circle cx="100" cy="100" r="5" display="none" />
        <defs><rect x="-100" y="-100" width="10" height="10" /></defs>
      </marker>
      <marker id="scaled" viewBox="0 0 10 10" markerWidth="2" markerHeight="2" orient="auto">
        <rect width="10" height="10" />
      </marker>
      <path id="end" d="M 100 100 L 150 100" marker-end="url(#userSpace)" stroke="black"
            stroke-width="2" />
      <path id="start" d="M 10 10 L 10 50" marker-start="url(#scaled)" stroke-width="3" />
      <g id="group"><use href="#end" /></g>
    </svg>
  )svg");

  const SVGGraphicsElement end = Graphics(document, "#end");
  EXPECT_THAT(end.getBBox(), IsBox(100, 100, 50, 0));
  // The marker content contributes its fill and stroke, placed at the last vertex.
  EXPECT_THAT(end.getBBox({.markers = true}), IsBox(100, 94, 56, 12));
  EXPECT_THAT(end.getBBox({.fill = false, .markers = true}), IsBox(144, 94, 12, 12));

  // markerUnits="strokeWidth" scales by 3, the viewBox maps 10 units to 2, and orient="auto"
  // turns the marker 90 degrees along the downward path.
  const SVGGraphicsElement start = Graphics(document, "#start");
  EXPECT_THAT(start.getBBox(), IsBox(10, 10, 0, 40));
  EXPECT_THAT(start.getBBox({.markers = true}), IsBox(4, 10, 6, 40));

  // The option reaches descendants, including content instanced by `use`.
  EXPECT_THAT(Graphics(document, "#group").getBBox({.markers = true}), IsBox(100, 94, 56, 12));
}

// The markers of a path of one moveto alone are the only part of it with an area.
TEST(SVGBoundingBoxTests, MarkersOfOneMoveToAlone) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <marker id="start" markerWidth="10" markerHeight="10" refX="10" refY="5"
              markerUnits="userSpaceOnUse">
        <rect width="10" height="10" />
      </marker>
      <marker id="end" markerWidth="20" markerHeight="4" refY="2" markerUnits="userSpaceOnUse"
              orient="auto">
        <rect width="20" height="4" />
      </marker>
      <path id="point" d="M 100 100" marker-start="url(#start)" marker-end="url(#end)"
            stroke="black" stroke-width="2" stroke-linecap="square" />
    </svg>
  )svg");

  const SVGGraphicsElement point = Graphics(document, "#point");
  EXPECT_THAT(point.getBBox({.fill = false, .markers = true}), IsBox(90, 95, 30, 10));
  EXPECT_THAT(point.getBBox({.markers = true}), IsBox(90, 95, 30, 10));
  // The markers do not change the boxes without them.
  EXPECT_THAT(point.getBBox(), IsBox(100, 100, 0, 0));
}

TEST(SVGBoundingBoxTests, ClippedOption) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <clipPath id="user"><rect width="15" height="15" /></clipPath>
      <clipPath id="moved" transform="translate(20 20)"><rect width="15" height="15" /></clipPath>
      <clipPath id="relative" clipPathUnits="objectBoundingBox">
        <rect width="0.5" height="0.5" />
      </clipPath>
      <rect id="userClip" x="10" y="10" width="20" height="20" clip-path="url(#user)" />
      <rect id="movedClip" x="10" y="10" width="20" height="20" clip-path="url(#moved)" />
      <rect id="relativeClip" x="10" y="10" width="20" height="20" clip-path="url(#relative)" />
      <g id="group"><rect x="10" y="10" width="20" height="20" clip-path="url(#user)" /></g>
      <g id="overflowGroup">
        <svg id="nested" x="10" y="10" width="20" height="20" viewBox="0 0 10 10">
          <rect x="-5" y="-5" width="20" height="20" />
        </svg>
      </g>
    </svg>
  )svg");

  const SVGGraphicsElement userClip = Graphics(document, "#userClip");
  EXPECT_THAT(userClip.getBBox(), IsBox(10, 10, 20, 20));
  EXPECT_THAT(userClip.getBBox({.clipped = true}), IsBox(10, 10, 5, 5));
  EXPECT_THAT(Graphics(document, "#movedClip").getBBox({.clipped = true}), IsBox(20, 20, 10, 10));
  EXPECT_THAT(Graphics(document, "#relativeClip").getBBox({.clipped = true}),
              IsBox(10, 10, 10, 10));

  const SVGGraphicsElement group = Graphics(document, "#group");
  EXPECT_THAT(group.getBBox(), IsBox(10, 10, 20, 20));
  EXPECT_THAT(group.getBBox({.clipped = true}), IsBox(10, 10, 5, 5));

  // A nested svg clips to its viewport (`overflow: hidden` by default).
  const SVGGraphicsElement overflowGroup = Graphics(document, "#overflowGroup");
  EXPECT_THAT(overflowGroup.getBBox(), IsBox(0, 0, 40, 40));
  EXPECT_THAT(overflowGroup.getBBox({.clipped = true}), IsBox(10, 10, 20, 20));
  EXPECT_THAT(Graphics(document, "#nested").getBBox({.clipped = true}), IsBox(0, 0, 10, 10));
}

TEST(SVGBoundingBoxTests, ContainerSkipsChildrenThatAreNotRendered) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g id="group">
        <defs><rect width="300" height="300" /></defs>
        <symbol><rect width="300" height="300" /></symbol>
        <clipPath><rect width="300" height="300" /></clipPath>
        <mask><rect width="300" height="300" /></mask>
        <pattern width="10" height="10"><rect width="300" height="300" /></pattern>
        <linearGradient><rect width="300" height="300" /></linearGradient>
        <rect width="300" height="300" display="none" />
        <rect width="300" height="300" requiredExtensions="http://example.com/unsupported" />
        <g></g>
        <rect x="2" y="3" width="4" height="5" visibility="hidden" />
      </g>
      <switch id="switch">
        <rect systemLanguage="xx" width="300" height="300" />
        <rect x="60" y="60" width="5" height="5" />
        <rect x="70" y="70" width="5" height="5" />
      </switch>
      <g id="withLine">
        <line x1="0" y1="0" x2="10" y2="0" />
        <rect x="0" y="20" width="5" height="5" />
      </g>
      <g id="empty"></g>
      <a id="link"><rect x="7" y="8" width="9" height="10" /></a>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#group").getBBox(), IsBox(2, 3, 4, 5));
  EXPECT_THAT(Graphics(document, "#switch").getBBox(), IsBox(60, 60, 5, 5));
  // A zero-height child still contributes.
  EXPECT_THAT(Graphics(document, "#withLine").getBBox(), IsBox(0, 0, 10, 25));
  EXPECT_THAT(Graphics(document, "#empty").getBBox(), IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#link").getBBox(), IsBox(7, 8, 9, 10));
}

TEST(SVGBoundingBoxTests, ClippedMarkersStopAtTheMarkerViewport) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <marker id="hidden" markerWidth="10" markerHeight="10" markerUnits="userSpaceOnUse">
        <rect width="100" height="100" />
      </marker>
      <marker id="visible" markerWidth="10" markerHeight="10" markerUnits="userSpaceOnUse"
              overflow="visible">
        <rect width="100" height="100" />
      </marker>
      <path id="clippedMarker" d="M 50 50 L 60 50" marker-end="url(#hidden)" />
      <path id="overflowingMarker" d="M 50 50 L 60 50" marker-end="url(#visible)" />
    </svg>
  )svg");

  // The marker content spans (60, 50) to (160, 150), and its 10x10 viewport is at (60, 50).
  const SVGGraphicsElement clipped = Graphics(document, "#clippedMarker");
  EXPECT_THAT(clipped.getBBox({.markers = true}), IsBox(50, 50, 110, 100));
  EXPECT_THAT(clipped.getBBox({.markers = true, .clipped = true}), IsBox(50, 50, 20, 10));
  EXPECT_THAT(Graphics(document, "#overflowingMarker").getBBox({.markers = true, .clipped = true}),
              IsBox(50, 50, 110, 100));
}

// The viewport, not the viewBox, clips: with `meet`, a 4x2 viewport around a 10x10 viewBox is wider
// than the content. The stroke-width scale applies to both the content and the clip.
TEST(SVGBoundingBoxTests, ClippedMarkersUseTheViewportUnderViewBoxAndStrokeWidth) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <marker id="fitted" viewBox="0 0 10 10" markerWidth="4" markerHeight="2">
        <rect width="100" height="100" />
      </marker>
      <path id="path" d="M 50 50 L 60 50" stroke-width="2" marker-end="url(#fitted)" />
    </svg>
  )svg");

  // The viewBox scale 0.2 and stroke width 2 map content p to 0.4p + (60, 50): the rect spans
  // (60, 50) to (100, 90). The viewport is (-5, 0) to (15, 10) in content units, which lands at
  // (58, 50) to (66, 54).
  const SVGGraphicsElement path = Graphics(document, "#path");
  EXPECT_THAT(path.getBBox({.markers = true}), IsBox(50, 50, 50, 40));
  EXPECT_THAT(path.getBBox({.markers = true, .clipped = true}), IsBox(50, 50, 16, 4));
}

TEST(SVGBoundingBoxTests, PositionedElementsIgnoreFillStrokeAndMarkers) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <image id="image" x="1" y="2" width="30" height="40" />
      <foreignObject id="foreignObject" x="3" y="4" width="50" height="60" />
    </svg>
  )svg");

  const SVGGraphicsElement image = Graphics(document, "#image");
  EXPECT_THAT(image.getBBox(), IsBox(1, 2, 30, 40));
  EXPECT_THAT(image.getBBox({.fill = false}), IsBox(1, 2, 30, 40));
  EXPECT_THAT(Graphics(document, "#foreignObject").getBBox(), IsBox(3, 4, 50, 60));
}

TEST(SVGBoundingBoxTests, MissingOrInvalidGeometry) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <path id="noData" />
      <rect id="negative" x="5" y="5" width="-3" height="4" />
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#noData").getBBox(), IsBox(0, 0, 0, 0));
  // Invalid geometry that disables rendering returns a zero box (SVG 2 getBBox).
  EXPECT_THAT(Graphics(document, "#negative").getBBox(), IsBox(0, 0, 0, 0));
}

TEST(SVGBoundingBoxTests, ReflectsCurrentAttributes) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g id="group"><rect id="rect" x="1" y="2" width="3" height="4" /></g>
    </svg>
  )svg");

  SVGGraphicsElement rect = Graphics(document, "#rect");
  EXPECT_THAT(rect.getBBox(), IsBox(1, 2, 3, 4));
  rect.setAttribute("width", "30");
  EXPECT_THAT(rect.getBBox(), IsBox(1, 2, 30, 4));
  EXPECT_THAT(Graphics(document, "#group").getBBox(), IsBox(1, 2, 30, 4));
}

// An element that is not in the document tree still has a box (SVG 2 section 8.10).
TEST(SVGBoundingBoxTests, DetachedElement) {
  SVGDocument document = ParseDocument(R"svg(<svg xmlns="http://www.w3.org/2000/svg" />)svg");

  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setAttribute("x", "3");
  rect.setAttribute("y", "4");
  rect.setAttribute("width", "5");
  rect.setAttribute("height", "6");
  EXPECT_THAT(rect.getBBox(), IsBox(3, 4, 5, 6));
}

// Text boxes are the glyph cells, as the text engine's object bounding box already computes.
TEST(SVGBoundingBoxTests, TextUsesObjectBoundingBox) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g id="group">
        <text id="text" x="10" y="150" font-size="20">Hi<tspan id="span">There</tspan></text>
      </g>
    </svg>
  )svg");

  const SVGGraphicsElement text = Graphics(document, "#text");
  const Box2d expectedText = text.cast<SVGTextElement>().objectBoundingBox();
  ASSERT_FALSE(expectedText.isEmpty());
  EXPECT_THAT(text.getBBox(), IsBox(expectedText.topLeft.x, expectedText.topLeft.y,
                                    expectedText.width(), expectedText.height()));
  EXPECT_THAT(Graphics(document, "#group").getBBox(),
              IsBox(expectedText.topLeft.x, expectedText.topLeft.y, expectedText.width(),
                    expectedText.height()));

  // The span covers the cells of "There": inside the text's box, starting after "Hi".
  const Box2d span = Graphics(document, "#span").getBBox();
  EXPECT_GT(span.topLeft.x, expectedText.topLeft.x);
  EXPECT_NEAR(span.bottomRight.x, expectedText.bottomRight.x, 1e-6);
  EXPECT_NEAR(span.topLeft.y, expectedText.topLeft.y, 1e-6);
  EXPECT_NEAR(span.height(), expectedText.height(), 1e-6);
}

// A text content element with `display: none` is not laid out, so it has no glyph cells to measure.
// This is a documented limitation: other elements are measured as if they were rendered.
TEST(SVGBoundingBoxTests, HiddenTextReportsAnEmptyBox) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="hiddenText" x="10" y="150" font-size="20" display="none">Hi</text>
      <text x="10" y="150" font-size="20">Hi<tspan id="hiddenSpan" display="none">There</tspan></text>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#hiddenText").getBBox(), IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#hiddenSpan").getBBox(), IsBox(0, 0, 0, 0));
}

// Text is placed by its own transform and by `use`, and the stroke option widens its box.
TEST(SVGBoundingBoxTests, TextTransformsUseAndStroke) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <g id="group" transform="scale(2)">
        <text id="text" transform="translate(100, 0)" x="10" y="150" font-size="20"
              stroke="black" stroke-width="4">Hi</text>
      </g>
      <use id="use" href="#text" x="50" y="5" />
    </svg>
  )svg");

  const Box2d text = Graphics(document, "#text").getBBox();
  ASSERT_FALSE(text.isEmpty());
  // The group's box holds the text's box moved by the text's own transform.
  EXPECT_THAT(Graphics(document, "#group").getBBox(),
              IsBox(text.topLeft.x + 100, text.topLeft.y, text.width(), text.height()));
  // The `use` box holds the referenced text placed by its transform and the use's x and y.
  EXPECT_THAT(Graphics(document, "#use").getBBox(),
              IsBox(text.topLeft.x + 150, text.topLeft.y + 5, text.width(), text.height()));

  // The stroke box adds the stroked glyph outlines to the glyph cells.
  const Box2d strokeOnly = Graphics(document, "#text").getBBox(StrokeOnly());
  ASSERT_FALSE(strokeOnly.isEmpty());
  const Box2d stroked = Graphics(document, "#text").getBBox(SVGBoundingBoxOptions{.stroke = true});
  EXPECT_THAT(stroked, IsBox(std::min(text.topLeft.x, strokeOnly.topLeft.x),
                             std::min(text.topLeft.y, strokeOnly.topLeft.y),
                             std::max(text.bottomRight.x, strokeOnly.bottomRight.x) -
                                 std::min(text.topLeft.x, strokeOnly.topLeft.x),
                             std::max(text.bottomRight.y, strokeOnly.bottomRight.y) -
                                 std::min(text.topLeft.y, strokeOnly.topLeft.y)));
}

// The box is in the element's user space, so a transform that cannot be inverted on the element or
// an ancestor does not affect it.
TEST(SVGBoundingBoxTests, NonInvertibleTransforms) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g transform="scale(0)">
        <rect id="inside" x="1" y="2" width="10" height="20" />
      </g>
      <rect id="collapsed" transform="scale(0)" x="3" y="4" width="5" height="6" />
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#inside").getBBox(), IsBox(1, 2, 10, 20));
  EXPECT_THAT(Graphics(document, "#collapsed").getBBox(), IsBox(3, 4, 5, 6));
}

// Sized elements with a zero width or height are not rendered, so they do not contribute.
TEST(SVGBoundingBoxTests, ZeroSizedElementsDoNotContribute) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="withImage">
        <rect x="50" y="50" width="10" height="10" />
        <image x="0" y="0" width="0" height="0" />
      </g>
      <g id="withSvg">
        <rect x="50" y="50" width="10" height="10" />
        <svg x="0" y="0" width="0" height="10"><rect width="100" height="100" /></svg>
      </g>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#withImage").getBBox(), IsBox(50, 50, 10, 10));
  EXPECT_THAT(Graphics(document, "#withSvg").getBBox(), IsBox(50, 50, 10, 10));
}

// A `use` the render tree leaves unexpanded, inside `defs`, still measures its target.
TEST(SVGBoundingBoxTests, UseInsideDefs) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <rect id="r" x="20" y="20" width="40" height="40" />
        <use id="u" href="#r" x="10" y="10" />
        <g id="g"><use href="#r" x="10" y="10" /></g>
        <symbol id="sym"><rect width="5" height="5" /></symbol>
        <use id="symbolUse" href="#sym" x="7" y="8" />
      </defs>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#u").getBBox(), IsBox(30, 30, 40, 40));
  EXPECT_THAT(Graphics(document, "#g").getBBox(), IsBox(30, 30, 40, 40));
  // A `symbol` target without an instance keeps the position of the `use`.
  EXPECT_THAT(Graphics(document, "#symbolUse").getBBox(), IsBox(7, 8, 0, 0));
}

// A `use` in `defs` is not rendered, but its content still inherits from it.
TEST(SVGBoundingBoxTests, UseInsideDefsInheritsStylesFromUse) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <defs>
        <text id="t" x="10" y="100">Hi</text>
        <rect id="r" x="10" y="10" width="20" height="20" />
        <rect id="emRect" width="2em" height="1em" />
        <g id="content"><use href="#r" x="100" /><use href="#emRect" /></g>
        <symbol id="sym"><rect width="100%" height="100%" /></symbol>
        <g id="symbolContent"><use href="#sym" width="2em" height="1em" /></g>
        <image id="emImage" width="2em" height="1em" />

        <use id="defsFont" href="#t" font-size="40" />
        <use id="defsTextStroke" href="#t" stroke="black" stroke-width="4" />
        <use id="defsRectStroke" href="#r" stroke="black" stroke-width="4" />
        <g stroke="black" stroke-width="4">
          <g id="group"><use id="fromAncestor" href="#r" x="5" /></g>
        </g>
        <use id="nested" href="#content" font-size="10" stroke="black" stroke-width="4" />
        <use id="nestedSymbol" href="#symbolContent" font-size="10" />
        <use id="image" href="#emImage" font-size="10" />
      </defs>
      <text id="directFont" x="10" y="100" font-size="40">Hi</text>
      <text id="directTextStroke" x="10" y="100" stroke="black" stroke-width="4">Hi</text>
      <use id="liveRectStroke" href="#r" stroke="black" stroke-width="4" />
    </svg>
  )svg");

  const Box2d directFont = Graphics(document, "#directFont").getBBox();
  const Box2d directTextStroke = Graphics(document, "#directTextStroke").getBBox(StrokeOnly());
  ASSERT_THAT(directFont, IsNonEmptyBox());
  ASSERT_THAT(directTextStroke, IsNonEmptyBox());
  EXPECT_THAT(Graphics(document, "#defsFont").getBBox(), MatchesBox(directFont));
  EXPECT_THAT(Graphics(document, "#defsTextStroke").getBBox(StrokeOnly()),
              MatchesBox(directTextStroke));

  EXPECT_THAT(Graphics(document, "#liveRectStroke").getBBox(StrokeOnly()), IsBox(8, 8, 24, 24));
  EXPECT_THAT(Graphics(document, "#defsRectStroke").getBBox(StrokeOnly()), IsBox(8, 8, 24, 24));
  EXPECT_THAT(Graphics(document, "#defsRectStroke").getBBox(), IsBox(10, 10, 20, 20));
  EXPECT_THAT(Graphics(document, "#fromAncestor").getBBox(StrokeOnly()), IsBox(13, 8, 24, 24));
  EXPECT_THAT(Graphics(document, "#group").getBBox(StrokeOnly()), IsBox(13, 8, 24, 24));

  EXPECT_THAT(Graphics(document, "#nested").getBBox(), IsBox(0, 0, 130, 30));
  EXPECT_THAT(Graphics(document, "#nested").getBBox(StrokeOnly()), IsBox(-2, -2, 134, 34));
  EXPECT_THAT(Graphics(document, "#nestedSymbol").getBBox(), IsBox(0, 0, 20, 10));
  EXPECT_THAT(Graphics(document, "#image").getBBox(), IsBox(0, 0, 20, 10));

  // The referenced elements keep their own styles.
  EXPECT_THAT(Graphics(document, "#r").getBBox(StrokeOnly()), IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#t").getBBox(StrokeOnly()), IsBox(0, 0, 0, 0));
}

TEST(SVGBoundingBoxTests, UseInsideDefsFollowsEdits) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <rect id="r" x="10" y="10" width="20" height="20" />
        <path id="p" d="M 40 40 h 20 v 20 h -20 z" />
        <g id="group"><use id="u" href="#r" stroke="black" stroke-width="4" /></g>
      </defs>
    </svg>
  )svg");
  SVGGraphicsElement use = Graphics(document, "#u");

  EXPECT_THAT(use.getBBox(StrokeOnly()), IsBox(8, 8, 24, 24));
  EXPECT_THAT(use.getBBox(StrokeOnly()), IsBox(8, 8, 24, 24));
  use.setAttribute("stroke-width", "10");
  EXPECT_THAT(use.getBBox(StrokeOnly()), IsBox(5, 5, 30, 30));
  use.removeAttribute("stroke-width");
  Graphics(document, "#group").setAttribute("stroke-width", "6");
  EXPECT_THAT(use.getBBox(StrokeOnly()), IsBox(7, 7, 26, 26));
  Graphics(document, "#r").setAttribute("width", "40");
  EXPECT_THAT(use.getBBox(StrokeOnly()), IsBox(7, 7, 46, 26));
  use.setAttribute("href", "#p");
  EXPECT_THAT(use.getBBox(StrokeOnly()), IsBox(37, 37, 26, 26));
  Graphics(document, "#p").remove();
  // An unresolved reference keeps the position.
  EXPECT_THAT(use.getBBox(), IsBox(0, 0, 0, 0));
}

/// An element outside the document, given as the source text of its tree, and its boxes.
struct DetachedCase {
  std::string_view name;
  std::string_view element;
  Box2d box;
  Box2d strokeBox;
};

void PrintTo(const DetachedCase& value, std::ostream* os) {
  *os << value.name;
}

class SVGBoundingBoxDetachedUseTests
    : public testing::TestWithParam<std::tuple<DetachedCase, bool>> {
protected:
  /// A document with the element of the test, which is outside it, and which was either removed or
  /// never inserted.
  SVGBoundingBoxDetachedUseTests()
      : document_(ParseDocument(std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <rect id="r" x="10" y="10" width="20" height="20" />
          <g id="inner"><use href="#r" x="100" /><rect width="5" height="5" /></g>
          <g id="outer"><use href="#inner" y="100" /><use href="#s" width="10" height="10" /></g>
          <g id="cycle"><rect width="3" height="3" /><use href="#cycle" x="9" /></g>
          <symbol id="s" viewBox="0 0 10 10"><rect width="10" height="10" /></symbol>
          <svg id="nestedSvg" width="30" height="30" viewBox="0 0 10 10">
            <rect width="10" height="10" /></svg>)svg") +
                                std::string(std::get<0>(GetParam()).element) + "</svg>")),
        element_(Graphics(document_, "#e")) {
    const bool neverInserted = std::get<1>(GetParam());
    SVGGraphicsElement original = element_;
    if (neverInserted) {
      element_ = original.cloneNode(/*deep=*/true).cast<SVGGraphicsElement>();
    }
    original.remove();
  }

  SVGDocument document_;
  SVGGraphicsElement element_;
};

// Elements outside the document are measured, also if a `use` gives them their content.
TEST_P(SVGBoundingBoxDetachedUseTests, IsMeasuredLikeInTheDocument) {
  const DetachedCase& expected = std::get<0>(GetParam());
  EXPECT_THAT(element_.getBBox(), MatchesBox(expected.box));
  EXPECT_THAT(element_.getBBox({.stroke = true}), MatchesBox(expected.strokeBox));

  document_.svgElement().appendChild(element_);
  EXPECT_THAT(element_.getBBox(), MatchesBox(expected.box));
  EXPECT_THAT(element_.getBBox({.stroke = true}), MatchesBox(expected.strokeBox));
}

INSTANTIATE_TEST_SUITE_P(
    , SVGBoundingBoxDetachedUseTests,
    testing::Combine(
        testing::Values(
            DetachedCase{
                "Use",
                R"svg(<use id="e" href="#r" x="5" y="6" stroke="black" stroke-width="4" />)svg",
                Box2d::FromXYWH(15, 16, 20, 20), Box2d::FromXYWH(13, 14, 24, 24)},
            DetachedCase{
                "TransformedUse",
                R"svg(<use id="e" href="#r" x="5" transform="translate(9) scale(2)" />)svg",
                Box2d::FromXYWH(15, 10, 20, 20), Box2d::FromXYWH(15, 10, 20, 20)},
            DetachedCase{"Group", R"svg(<g id="e" stroke="black" stroke-width="4">
                <use href="#r" x="5" transform="scale(2)" /><rect width="2" height="2" /></g>)svg",
                         Box2d::FromXYWH(0, 0, 70, 60), Box2d::FromXYWH(-2, -2, 76, 66)},
            DetachedCase{"NestedGroup", R"svg(<g id="e"><g transform="translate(7 8)">
                <use href="#r" x="5" /></g></g>)svg",
                         Box2d::FromXYWH(22, 18, 20, 20), Box2d::FromXYWH(22, 18, 20, 20)},
            DetachedCase{"Symbol",
                         R"svg(<use id="e" href="#s" x="3" y="4" width="40" height="60" />)svg",
                         Box2d::FromXYWH(3, 14, 40, 40), Box2d::FromXYWH(3, 14, 40, 40)},
            DetachedCase{"NestedSvg",
                         R"svg(<use id="e" href="#nestedSvg" x="3" y="4" width="40" />)svg",
                         Box2d::FromXYWH(8, 4, 30, 30), Box2d::FromXYWH(8, 4, 30, 30)},
            DetachedCase{"NestedUses", R"svg(<use id="e" href="#outer" x="1" y="1" />)svg",
                         Box2d::FromXYWH(1, 1, 130, 130), Box2d::FromXYWH(1, 1, 130, 130)},
            DetachedCase{"Cycle", R"svg(<use id="e" href="#cycle" x="2" />)svg",
                         Box2d::FromXYWH(2, 0, 3, 3), Box2d::FromXYWH(2, 0, 3, 3)},
            DetachedCase{"UseInSymbol", R"svg(<symbol id="e"><use href="#r" x="5" /></symbol>)svg",
                         Box2d::FromXYWH(15, 10, 20, 20), Box2d::FromXYWH(15, 10, 20, 20)},
            DetachedCase{"FillBoxTransform", R"svg(<g id="e"><g transform="rotate(90)"
                style="transform-box: fill-box; transform-origin: center">
                <use href="#r" /><path d="M0 0H10" /></g></g>)svg",
                         Box2d::FromXYWH(0, 0, 30, 30), Box2d::FromXYWH(0, 0, 30, 30)}),
        testing::Bool()),
    [](const auto& info) {
      return std::string(std::get<0>(info.param).name) +
             (std::get<1>(info.param) ? "NeverInserted" : "Removed");
    });

/// Loader that has the same content for each URL.
class SingleResourceLoader : public ResourceLoaderInterface {
public:
  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view /*url*/) override {
    constexpr std::string_view kSource =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r" width="20" height="20" />
        </svg>)svg";
    return std::vector<uint8_t>(kSource.begin(), kSource.end());
  }
};

// The content of another file is not part of the box, inside and outside the document.
TEST(SVGBoundingBoxTests, DetachedUseWithExternalReference) {
  SVGDocument::Settings settings;
  settings.resourceLoader = std::make_unique<SingleResourceLoader>();
  int parsedFiles = 0;
  settings.svgParseCallback =
      [&parsedFiles](const std::vector<uint8_t>& bytes,
                     ParseWarningSink& /*warnings*/) -> std::optional<SVGDocumentHandle> {
    ++parsedFiles;
    return ParseDocument(
               std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()))
        .handle();
  };
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
        <g id="g"><use id="u" href="other.svg#r" x="3" y="4" />
          <rect x="1" y="2" width="9" height="5" /></g></svg>)svg",
      warnings, parser::SVGParser::Options(), std::move(settings));
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();
  SVGGraphicsElement group = Graphics(document, "#g");
  EXPECT_THAT(group.getBBox(), IsBox(1, 2, 9, 5));
  EXPECT_THAT(Graphics(document, "#u").getBBox(), IsBox(3, 4, 0, 0));

  const SVGGraphicsElement copy = group.cloneNode(/*deep=*/true).cast<SVGGraphicsElement>();
  group.remove();
  for (SVGGraphicsElement detached : {group, copy}) {
    EXPECT_THAT(detached.getBBox(), IsBox(1, 2, 9, 5));
    EXPECT_THAT(detached.querySelector("#u")->cast<SVGGraphicsElement>().getBBox(),
                IsBox(3, 4, 0, 0));
  }
  EXPECT_THAT(parsedFiles, testing::Ge(1));
}

// Paint servers, masks and markers on a `use` in `defs`, its own or inherited, do not replace its
// content.
TEST(SVGBoundingBoxTests, UseInsideDefsWithOffscreenResources) {
  constexpr std::string_view kAttributes[] = {
      R"svg(fill="url(#pattern)")svg", R"svg(stroke="url(#pattern)")svg",
      R"svg(mask="url(#mask)")svg", R"svg(marker-start="url(#marker)")svg"};
  for (const std::string_view attribute : kAttributes) {
    for (const bool inherited : {false, true}) {
      SCOPED_TRACE(std::string(attribute) + (inherited ? " on the group" : " on the use"));
      const std::string groupAttribute(inherited ? attribute : "");
      const std::string useAttribute(inherited ? "" : attribute);
      SVGDocument document = ParseDocument(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg"><defs>
            <pattern id="pattern" width="4" height="4" patternUnits="userSpaceOnUse">
              <rect width="2" height="2" /></pattern>
            <mask id="mask"><rect width="9" height="9" fill="white" /></mask>
            <marker id="marker"><rect width="2" height="2" /></marker>
            <path id="p" d="M 10 10 h 20 v 20 h -20 z" /><g )svg" +
          groupAttribute + R"svg(><use id="u" href="#p" stroke-width="4" )svg" + useAttribute +
          "/></g></defs></svg>");
      EXPECT_THAT(Graphics(document, "#u").getBBox(), IsBox(10, 10, 20, 20));
      EXPECT_THAT(Graphics(document, "#u").getBBox(), IsBox(10, 10, 20, 20));
    }
  }
}

// A query leaves the document as it was, so other queries do not depend on it.
TEST(SVGBoundingBoxTests, UseInsideDefsQueryLeavesNoInstance) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <rect id="r" x="10" y="10" width="20" height="20" />
        <use id="u" href="#r" fill="url(#pattern)" />
        <pattern id="pattern" width="4" height="4"><rect width="2" height="2" /></pattern>
      </defs>
      <use href="#r" />
    </svg>
  )svg");
  ParseWarningSink warnings;
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);
  SVGUseElement use = document.querySelector("#u")->cast<SVGUseElement>();
  const auto copies = [&document] {
    return document.registry().view<components::ShadowEntityComponent>().size();
  };
  const std::size_t copiesBefore = copies();
  EXPECT_THAT(use.worldBounds(), testing::Eq(std::nullopt));
  EXPECT_THAT(use.instanceReference(), testing::Eq(std::nullopt));

  EXPECT_THAT(use.getBBox(), IsBox(10, 10, 20, 20));

  EXPECT_THAT(use.worldBounds(), testing::Eq(std::nullopt));
  EXPECT_THAT(use.instanceReference(), testing::Eq(std::nullopt));
  EXPECT_THAT(copies(), testing::Eq(copiesBefore));
}

// A use of a pattern or marker with `display: none` draws nothing, so it has no bounds.
TEST(SVGBoundingBoxTests, UseOfDisplayNonePatternOrMarkerHasNoBounds) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <pattern id="p" display="none" width="60" height="60" patternUnits="userSpaceOnUse">
        <rect width="60" height="60" /></pattern>
      <marker id="m" display="none"><rect width="60" height="60" /></marker>
      <use id="usePattern" href="#p" /><use id="useMarker" href="#m" />
    </svg>
  )svg");
  for (const char* selector : {"#usePattern", "#useMarker"}) {
    SCOPED_TRACE(selector);
    const SVGUseElement use = document.querySelector(selector)->cast<SVGUseElement>();
    EXPECT_THAT(use.worldBounds(), testing::Eq(std::nullopt));
  }
}

/// Groups `g0` to `g<depth>`, each with two uses of the one before: `g<n>` expands to over 2^n
/// elements.
std::string DoublingGroups(int depth) {
  std::string groups = R"svg(<g id="g0"><rect width="10" height="10" /></g>)svg";
  for (int i = 1; i <= depth; ++i) {
    const std::string use = "<use href=\"#g" + std::to_string(i - 1) + "\" />";
    groups += "<g id=\"g" + std::to_string(i) + "\">" + use + use + "</g>";
  }
  return groups;
}

// The expansion limit applies to each query on its own, whatever the frame or other queries used.
TEST(SVGBoundingBoxTests, UseInsideDefsLimitsApplyPerQuery) {
  constexpr std::size_t kUses = 3;
  std::string uses;
  for (std::size_t i = 0; i < kUses; ++i) {
    uses += "<use id=\"u" + std::to_string(i) + "\" href=\"#target\" x=\"" + std::to_string(i) +
            "\" stroke=\"black\" stroke-width=\"4\" />";
  }
  for (const bool frameExceedsLimit : {false, true}) {
    SCOPED_TRACE(frameExceedsLimit);
    SVGDocument document = ParseDocument(
        "<svg xmlns=\"http://www.w3.org/2000/svg\"><defs>" + DoublingGroups(15) +
        "<use id=\"overLimit\" href=\"#g15\" /><rect id=\"target\" width=\"10\" height=\"10\" />" +
        uses + "</defs>" + (frameExceedsLimit ? "<use href=\"#g15\" />" : "") + "</svg>");
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);

    EXPECT_THAT(Graphics(document, "#overLimit").getBBox(), IsBox(0, 0, 0, 0));
    for (std::size_t i = 0; i < kUses; ++i) {
      SVGGraphicsElement use = Graphics(document, "#u" + std::to_string(i));
      ASSERT_THAT(use.getBBox(StrokeOnly()), IsBox(static_cast<double>(i) - 2, -2, 14, 14)) << i;
    }
  }
}

// A percentage in the content resolves as it does in a rendered instance.
TEST(SVGBoundingBoxTests, UseInsideDefsResolvesPercentagesLikeRenderedUse) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <rect id="r" width="50%" height="50%" />
        <use id="defsUse" href="#r" width="20" height="10" />
      </defs>
      <use id="liveUse" href="#r" width="20" height="10" />
    </svg>
  )svg");
  EXPECT_THAT(Graphics(document, "#liveUse").getBBox(), IsBox(0, 0, 100, 50));
  EXPECT_THAT(Graphics(document, "#defsUse").getBBox(), IsBox(0, 0, 100, 50));
}

// Content inherits the animated value of the `use`, at the current document time.
TEST(SVGBoundingBoxTests, UseInsideDefsInheritsAnimatedStyles) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <rect id="r" width="10" height="10" />
        <rect id="em" width="1em" height="1em" />
        <use id="stroked" href="#r" stroke="black">
          <animate attributeName="stroke-width" from="2" to="6" dur="1s" fill="freeze" />
        </use>
        <use id="sized" href="#em">
          <animate attributeName="font-size" from="10px" to="30px" dur="1s" fill="freeze" />
        </use>
      </defs>
    </svg>
  )svg");
  // The last sample goes back in time.
  for (const double time : {0.0, 0.5, 1.0, 0.25}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    const double strokeWidth = 2 + 4 * time;
    EXPECT_THAT(Graphics(document, "#stroked").getBBox(StrokeOnly()),
                IsBox(-strokeWidth / 2, -strokeWidth / 2, 10 + strokeWidth, 10 + strokeWidth));
    const double fontSize = 10 + 20 * time;
    EXPECT_THAT(Graphics(document, "#sized").getBBox(), IsBox(0, 0, fontSize, fontSize));
  }
}

// `clip-path` on a `use` or a nested `svg` is in the coordinates their content is placed in.
TEST(SVGBoundingBoxTests, ClippedUseAndNestedSvg) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <rect id="r" x="20" y="20" width="40" height="40" />
        <clipPath id="c"><rect width="50" height="50" /></clipPath>
      </defs>
      <use id="use" href="#r" x="100" clip-path="url(#c)" />
      <svg id="nested" x="10" y="10" width="100" height="100" viewBox="0 0 50 50"
           clip-path="url(#c)">
        <rect x="20" y="20" width="40" height="40" />
      </svg>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#use").getBBox(SVGBoundingBoxOptions{.clipped = true}),
              IsBox(120, 20, 30, 30));
  // The nested viewport also clips its content to the viewBox, 0 to 50.
  EXPECT_THAT(Graphics(document, "#nested").getBBox(SVGBoundingBoxOptions{.clipped = true}),
              IsBox(20, 20, 30, 30));
}

// A `use` the renderer refuses to expand, such as one in a reference cycle, renders nothing and
// so contributes nothing.
TEST(SVGBoundingBoxTests, CyclicUseContributesNothing) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="g">
        <rect width="10" height="10" />
        <use href="#g" x="100" />
      </g>
      <use id="self" href="#self" x="5" y="5" />
      <defs>
        <g id="defsGroup">
          <rect x="1" y="1" width="2" height="2" />
          <use href="#defsGroup" x="100" />
        </g>
      </defs>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#g").getBBox(), IsBox(0, 0, 10, 10));
  EXPECT_THAT(Graphics(document, "#self").getBBox(), IsBox(0, 0, 0, 0));
  // Inside `defs`, the cycle back to the queried group is cut as well.
  EXPECT_THAT(Graphics(document, "#defsGroup").getBBox(), IsBox(1, 1, 2, 2));
}

/// A chain of markers, each drawing a polyline that carries the next marker. With
/// \p everyVertex, every vertex carries a marker, so the content fans out at every level;
/// otherwise only the last vertex does.
std::string MarkerChain(int depth, int verticesPerPath, bool everyVertex) {
  std::string points;
  for (int i = 0; i < verticesPerPath; ++i) {
    points += std::to_string(i * 2) + "," + std::to_string(i * 2) + " ";
  }
  const auto markerAttributes = [&](const std::string& reference) {
    const std::string startAndMid =
        everyVertex ? " marker-start=\"" + reference + "\" marker-mid=\"" + reference + "\"" : "";
    return startAndMid + " marker-end=\"" + reference + "\"";
  };
  std::string markers;
  for (int i = 0; i < depth; ++i) {
    const std::string next = i + 1 < depth ? "url(#m" + std::to_string(i + 1) + ")" : "none";
    markers += "<marker id=\"m" + std::to_string(i) +
               "\" markerUnits=\"userSpaceOnUse\" markerWidth=\"4\" markerHeight=\"4\" "
               "overflow=\"visible\"><polyline points=\"" +
               points + "\"" + markerAttributes(next) + " /></marker>";
  }
  return "<svg xmlns=\"http://www.w3.org/2000/svg\"><defs>" + markers +
         "</defs><polyline id=\"shape\" points=\"" + points + "\"" + markerAttributes("url(#m0)") +
         " /></svg>";
}

// Long marker chains end at the nesting limit, and marker fan-out is bounded, while many markers
// on ordinary shapes are all measured.
TEST(SVGBoundingBoxTests, MarkerChainsAreBounded) {
  {
    // Three shapes of 6000 vertices, all but the ends carrying a marker: more markers than the
    // nested reference work limit allows.
    std::string points;
    for (int i = 0; i < 6000; ++i) {
      points += std::to_string(i) + ",0 ";
    }
    std::string shapes;
    for (int i = 0; i < 3; ++i) {
      shapes += "<polyline points=\"" + points + "\" marker-mid=\"url(#m)\" />";
    }
    SVGDocument document = ParseDocument(
        "<svg xmlns=\"http://www.w3.org/2000/svg\"><defs><marker id=\"m\" "
        "markerUnits=\"userSpaceOnUse\" overflow=\"visible\"><rect x=\"-1\" y=\"-1\" "
        "width=\"2\" height=\"2\" /></marker></defs><g id=\"shapes\">" +
        shapes + "</g></svg>");
    EXPECT_THAT(Graphics(document, "#shapes").getBBox(SVGBoundingBoxOptions{.markers = true}),
                IsBox(0, -1, 5999, 2));
  }
  {
    SVGDocument document = ParseDocument(MarkerChain(80, 2, false));
    const Box2d box = Graphics(document, "#shape").getBBox(SVGBoundingBoxOptions{.markers = true});
    EXPECT_FALSE(box.isEmpty());
  }
  {
    // Three markers per level over 30 levels would visit 3^30 elements without the limit on
    // nested reference work; a query that runs out of work reports the empty box.
    SVGDocument document = ParseDocument(MarkerChain(30, 3, true));
    EXPECT_THAT(Graphics(document, "#shape").getBBox(SVGBoundingBoxOptions{.markers = true}),
                IsBox(0, 0, 0, 0));
  }
}

// The markers of repeated closepaths count against the nested reference work limit.
TEST(SVGBoundingBoxTests, MarkersOfRepeatedClosePathsAreBounded) {
  const auto parse = [](std::size_t closes) {
    return ParseDocument(
        "<svg xmlns=\"http://www.w3.org/2000/svg\"><defs><marker id=\"inner\" "
        "markerUnits=\"userSpaceOnUse\" overflow=\"visible\"><rect width=\"1\" height=\"1\" />"
        "</marker><marker id=\"outer\" markerUnits=\"userSpaceOnUse\" overflow=\"visible\">"
        "<path d=\"M0 0H4" +
        std::string(closes, 'Z') +
        "\" marker-mid=\"url(#inner)\" /></marker></defs>"
        "<path id=\"shape\" d=\"M0 0H10\" marker-start=\"url(#outer)\" /></svg>");
  };
  const SVGBoundingBoxOptions options{.markers = true};

  SVGDocument few = parse(100);
  EXPECT_FALSE(Graphics(few, "#shape").getBBox(options).isEmpty());
  // A query that runs out of work reports the empty box.
  SVGDocument many = parse(17000);
  EXPECT_THAT(Graphics(many, "#shape").getBBox(options), IsBox(0, 0, 0, 0));
}

// Clip path chains that never end fail closed at the nesting limit.
TEST(SVGBoundingBoxTests, ClipPathChainsAreBounded) {
  std::string clips;
  for (int i = 0; i < 80; ++i) {
    clips += "<clipPath id=\"c" + std::to_string(i) + "\"><rect width=\"100\" height=\"100\" " +
             "clip-path=\"url(#c" + std::to_string(i + 1) + ")\" /></clipPath>";
  }
  SVGDocument document = ParseDocument("<svg xmlns=\"http://www.w3.org/2000/svg\"><defs>" + clips +
                                       "</defs><rect id=\"shape\" width=\"10\" height=\"10\" "
                                       "clip-path=\"url(#c0)\" /></svg>");
  // The chain is cut where it exceeds the limit, which clips everything away.
  EXPECT_THAT(Graphics(document, "#shape").getBBox(SVGBoundingBoxOptions{.clipped = true}),
              IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#shape").getBBox(), IsBox(0, 0, 10, 10));
}

// A `clip-path` on the `clipPath` element itself narrows its region, as when rendering: in the
// `clipPath`'s content coordinates for `userSpaceOnUse`, and ignored when it points back into the
// chain.
TEST(SVGBoundingBoxTests, ClipPathElementsApplyTheirOwnClipPath) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <clipPath id="inner"><rect width="10" height="10" /></clipPath>
        <clipPath id="outer" clip-path="url(#inner)"><rect width="100" height="100" /></clipPath>
        <clipPath id="moved" transform="translate(20 0)" clip-path="url(#inner)">
          <rect width="100" height="100" />
        </clipPath>
        <clipPath id="selfReference" clip-path="url(#selfReference)">
          <rect width="30" height="30" />
        </clipPath>
        <clipPath id="notAClip" clip-path="url(#missing)"><rect width="40" height="40" /></clipPath>
      </defs>
      <rect id="clipped" width="200" height="200" clip-path="url(#outer)" />
      <rect id="movedClip" width="200" height="200" clip-path="url(#moved)" />
      <rect id="cyclic" width="200" height="200" clip-path="url(#selfReference)" />
      <rect id="unresolved" width="200" height="200" clip-path="url(#notAClip)" />
    </svg>
  )svg");

  const SVGBoundingBoxOptions clipped{.clipped = true};
  EXPECT_THAT(Graphics(document, "#clipped").getBBox(), IsBox(0, 0, 200, 200));
  EXPECT_THAT(Graphics(document, "#clipped").getBBox(clipped), IsBox(0, 0, 10, 10));
  // The inner clip moves with the outer `clipPath`'s transform: (20, 0) to (30, 10).
  EXPECT_THAT(Graphics(document, "#movedClip").getBBox(clipped), IsBox(20, 0, 10, 10));
  EXPECT_THAT(Graphics(document, "#cyclic").getBBox(clipped), IsBox(0, 0, 30, 30));
  EXPECT_THAT(Graphics(document, "#unresolved").getBBox(clipped), IsBox(0, 0, 40, 40));
}

// Deeper in a chain of `clipPath` elements' own clips, a `userSpaceOnUse` clip follows the
// `clipPath` it is set on, and an `objectBoundingBox` clip, which has no box of its own, stays in
// the space the outermost `clipPath` is applied in, as when rendering. A clip child whose own
// `clip-path` points back to the active `clipPath` keeps its geometry, as when rendering.
TEST(SVGBoundingBoxTests, ClipPathElementClipsDeeperInTheChain) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <clipPath id="last" clipPathUnits="objectBoundingBox">
          <rect width="30" height="10" />
        </clipPath>
        <clipPath id="middle" clip-path="url(#last)"><rect width="50" height="50" /></clipPath>
        <clipPath id="first" transform="translate(20 0)" clip-path="url(#middle)">
          <rect width="100" height="100" />
        </clipPath>
        <clipPath id="backReference">
          <rect width="25" height="25" clip-path="url(#backReference)" />
        </clipPath>
      </defs>
      <rect id="chained" width="200" height="200" clip-path="url(#first)" />
      <rect id="backReferenced" width="200" height="200" clip-path="url(#backReference)" />
    </svg>
  )svg");

  const SVGBoundingBoxOptions clipped{.clipped = true};
  // first spans (20, 0) to (120, 100) and middle (20, 0) to (70, 50); last stays at (0, 0) to
  // (30, 10) instead of moving with first's transform.
  EXPECT_THAT(Graphics(document, "#chained").getBBox(clipped), IsBox(20, 0, 10, 10));
  EXPECT_THAT(Graphics(document, "#backReferenced").getBBox(clipped), IsBox(0, 0, 25, 25));
}

TEST(SVGBoundingBoxTests, ClipPathElementChainsAreBounded) {
  std::string clips;
  for (int i = 0; i < 80; ++i) {
    clips += "<clipPath id=\"c" + std::to_string(i) + "\" clip-path=\"url(#c" +
             std::to_string(i + 1) + ")\"><rect width=\"100\" height=\"100\" /></clipPath>";
  }
  SVGDocument document = ParseDocument("<svg xmlns=\"http://www.w3.org/2000/svg\"><defs>" + clips +
                                       "</defs><rect id=\"shape\" width=\"10\" height=\"10\" "
                                       "clip-path=\"url(#c0)\" /></svg>");
  // The chain is cut where it exceeds the limit, which clips everything away.
  EXPECT_THAT(Graphics(document, "#shape").getBBox(SVGBoundingBoxOptions{.clipped = true}),
              IsBox(0, 0, 0, 0));
}

TEST(SVGBoundingBoxTests, UseTextInheritsStylesFromUseAndAncestors) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <defs><text id="definition" x="10" y="100">Hi</text></defs>
      <g id="group"><use id="use" href="#definition" font-size="40" /></g>
      <text id="direct" x="10" y="100" font-size="40">Hi</text>

      <g id="ancestorStyled" font-size="36" letter-spacing="4">
        <use id="inheritedFromGroup" href="#definition" x="25" y="15" />
      </g>
      <text id="directStyled" x="10" y="100" font-size="36" letter-spacing="4">Hi</text>

      <use id="strokeUse" href="#definition" font-size="40" stroke="black" stroke-width="4" />
      <text id="strokeDirect" x="10" y="100" font-size="40" stroke="black"
            stroke-width="4">Hi</text>
    </svg>
  )svg");

  const Box2d definitionBox = Graphics(document, "#definition").getBBox();
  const Box2d directBox = Graphics(document, "#direct").getBBox();
  ASSERT_THAT(definitionBox, IsNonEmptyBox());
  ASSERT_THAT(directBox, IsNonEmptyBox());
  EXPECT_THAT(directBox.width(), testing::Gt(definitionBox.width()));

  EXPECT_THAT(Graphics(document, "#use").getBBox(), MatchesBox(directBox));
  EXPECT_THAT(Graphics(document, "#group").getBBox(), MatchesBox(directBox));

  const Box2d directStyledBox = Graphics(document, "#directStyled").getBBox();
  ASSERT_THAT(directStyledBox, IsNonEmptyBox());
  const Box2d expectedMovedStyled =
      Box2d::FromXYWH(directStyledBox.topLeft.x + 25, directStyledBox.topLeft.y + 15,
                      directStyledBox.width(), directStyledBox.height());
  EXPECT_THAT(Graphics(document, "#inheritedFromGroup").getBBox(), MatchesBox(expectedMovedStyled));
  EXPECT_THAT(Graphics(document, "#ancestorStyled").getBBox(), MatchesBox(expectedMovedStyled));

  const Box2d directStrokeOnly = Graphics(document, "#strokeDirect").getBBox(StrokeOnly());
  const Box2d directFillAndStroke =
      Graphics(document, "#strokeDirect").getBBox(SVGBoundingBoxOptions{.stroke = true});
  ASSERT_THAT(directStrokeOnly, IsNonEmptyBox());
  ASSERT_THAT(directFillAndStroke, IsNonEmptyBox());

  EXPECT_THAT(Graphics(document, "#definition").getBBox(StrokeOnly()), IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#strokeUse").getBBox(StrokeOnly()), MatchesBox(directStrokeOnly));
  EXPECT_THAT(Graphics(document, "#strokeUse").getBBox(SVGBoundingBoxOptions{.stroke = true}),
              MatchesBox(directFillAndStroke));
}

TEST(SVGBoundingBoxTests, MultipleUseTextInstancesKeepIndependentCachedGeometry) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <defs><text id="definition" x="10" y="100">Hi</text></defs>
      <use id="smallUse" href="#definition" font-size="24" stroke="black" stroke-width="2" />
      <use id="largeUse" href="#definition" font-size="56" stroke="black" stroke-width="10" />
      <text id="smallDirect" x="10" y="100" font-size="24" stroke="black" stroke-width="2">Hi</text>
      <text id="largeDirect" x="10" y="100" font-size="56" stroke="black"
            stroke-width="10">Hi</text>
      <text id="defaultDirect" x="10" y="100">Hi</text>
    </svg>
  )svg");

  const Box2d defaultBox = Graphics(document, "#defaultDirect").getBBox();
  const Box2d smallFill = Graphics(document, "#smallDirect").getBBox();
  const Box2d largeFill = Graphics(document, "#largeDirect").getBBox();
  const Box2d smallStroke = Graphics(document, "#smallDirect").getBBox(StrokeOnly());
  const Box2d largeStroke = Graphics(document, "#largeDirect").getBBox(StrokeOnly());
  ASSERT_THAT(defaultBox, IsNonEmptyBox());
  ASSERT_THAT(smallFill, IsNonEmptyBox());
  ASSERT_THAT(largeFill, IsNonEmptyBox());
  ASSERT_THAT(smallStroke, IsNonEmptyBox());
  ASSERT_THAT(largeStroke, IsNonEmptyBox());
  EXPECT_THAT(smallFill.width(), testing::Gt(defaultBox.width()));
  EXPECT_THAT(largeFill.width(), testing::Gt(smallFill.width()));
  EXPECT_THAT(largeStroke.width(), testing::Gt(smallStroke.width()));

  EXPECT_THAT(Graphics(document, "#largeUse").getBBox(), MatchesBox(largeFill));
  EXPECT_THAT(Graphics(document, "#largeUse").getBBox(StrokeOnly()), MatchesBox(largeStroke));
  EXPECT_THAT(Graphics(document, "#smallUse").getBBox(), MatchesBox(smallFill));
  EXPECT_THAT(Graphics(document, "#smallUse").getBBox(StrokeOnly()), MatchesBox(smallStroke));
  EXPECT_THAT(Graphics(document, "#definition").getBBox(), MatchesBox(defaultBox));
  EXPECT_THAT(Graphics(document, "#definition").getBBox(StrokeOnly()), IsBox(0, 0, 0, 0));
  EXPECT_THAT(Graphics(document, "#largeUse").getBBox(), MatchesBox(largeFill));

  SVGGraphicsElement smallUse = Graphics(document, "#smallUse");
  smallUse.setAttribute("font-size", "56");
  smallUse.setAttribute("stroke-width", "10");
  EXPECT_THAT(smallUse.getBBox(), MatchesBox(largeFill));
  EXPECT_THAT(smallUse.getBBox(StrokeOnly()), MatchesBox(largeStroke));
  EXPECT_THAT(Graphics(document, "#definition").getBBox(), MatchesBox(defaultBox));
}

TEST(SVGBoundingBoxTests, UseTextWithTSpanInheritsAndOverridesPerSpanStyles) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 600 400">
      <defs>
        <text id="definition" x="10" y="120">Hi<tspan font-size="60" stroke="red"
              stroke-width="8">There</tspan><tspan stroke="none">!</tspan></text>
      </defs>
      <use id="use" href="#definition" font-size="32" stroke="black" stroke-width="3" />
      <text id="direct" x="10" y="120" font-size="32" stroke="black" stroke-width="3">Hi<tspan
            font-size="60" stroke="red" stroke-width="8">There</tspan><tspan
            stroke="none">!</tspan></text>
    </svg>
  )svg");

  const Box2d directFill = Graphics(document, "#direct").getBBox();
  const Box2d directStrokeOnly = Graphics(document, "#direct").getBBox(StrokeOnly());
  const Box2d directFillAndStroke =
      Graphics(document, "#direct").getBBox(SVGBoundingBoxOptions{.stroke = true});
  ASSERT_THAT(directFill, IsNonEmptyBox());
  ASSERT_THAT(directStrokeOnly, IsNonEmptyBox());
  ASSERT_THAT(directFillAndStroke, IsNonEmptyBox());

  EXPECT_THAT(Graphics(document, "#use").getBBox(), MatchesBox(directFill));
  EXPECT_THAT(Graphics(document, "#use").getBBox(StrokeOnly()), MatchesBox(directStrokeOnly));
  EXPECT_THAT(Graphics(document, "#use").getBBox(SVGBoundingBoxOptions{.stroke = true}),
              MatchesBox(directFillAndStroke));
}

TEST(SVGBoundingBoxTests, NestedUseAndClipPathUseInheritTextStyles) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <defs>
        <text id="definition" x="10" y="100">Hi</text>
        <use id="innerUse" href="#definition" x="5" y="6" stroke-width="4" />
        <clipPath id="useClip">
          <use href="#definition" font-size="40" />
        </clipPath>
        <clipPath id="directClip">
          <text x="10" y="100" font-size="40">Hi</text>
        </clipPath>
      </defs>
      <use id="outerUse" href="#innerUse" x="20" y="30" font-size="40" stroke="black" />
      <text id="direct" x="10" y="100" font-size="40" stroke="black" stroke-width="4">Hi</text>
      <rect id="clippedByUse" width="300" height="300" clip-path="url(#useClip)" />
      <rect id="clippedByDirect" width="300" height="300" clip-path="url(#directClip)" />
    </svg>
  )svg");

  const Box2d definitionBox = Graphics(document, "#definition").getBBox();
  const Box2d directFill = Graphics(document, "#direct").getBBox();
  const Box2d directStrokeOnly = Graphics(document, "#direct").getBBox(StrokeOnly());
  const Box2d directFillAndStroke =
      Graphics(document, "#direct").getBBox(SVGBoundingBoxOptions{.stroke = true});
  ASSERT_THAT(directFill, IsNonEmptyBox());
  ASSERT_THAT(directStrokeOnly, IsNonEmptyBox());
  ASSERT_THAT(directFillAndStroke, IsNonEmptyBox());

  const auto translateBox = [](const Box2d& box, double dx, double dy) {
    return Box2d::FromXYWH(box.topLeft.x + dx, box.topLeft.y + dy, box.width(), box.height());
  };
  EXPECT_THAT(Graphics(document, "#outerUse").getBBox(),
              MatchesBox(translateBox(directFill, 25, 36)));
  EXPECT_THAT(Graphics(document, "#outerUse").getBBox(StrokeOnly()),
              MatchesBox(translateBox(directStrokeOnly, 25, 36)));
  EXPECT_THAT(Graphics(document, "#outerUse").getBBox(SVGBoundingBoxOptions{.stroke = true}),
              MatchesBox(translateBox(directFillAndStroke, 25, 36)));

  const SVGBoundingBoxOptions clipped{.clipped = true};
  const Box2d expectedClipped = Graphics(document, "#clippedByDirect").getBBox(clipped);
  ASSERT_THAT(expectedClipped, IsNonEmptyBox());
  EXPECT_THAT(expectedClipped.width(), testing::Gt(definitionBox.width()));
  EXPECT_THAT(Graphics(document, "#clippedByUse").getBBox(clipped), MatchesBox(expectedClipped));
}

TEST(SVGBoundingBoxTests, GroupBBoxExcludesConditionallyHiddenChildren) {
  struct ConditionalCase {
    std::string_view name;
    std::string_view extraMarkup;
  };
  constexpr std::array<ConditionalCase, 7> kCases = {{
      {"none", ""},
      {"display_none", R"svg(<rect x="30" y="10" width="20" height="20" display="none"/>)svg"},
      {"system_language_unmatched",
       R"svg(<rect x="30" y="10" width="20" height="20" systemLanguage="xx"/>)svg"},
      {"required_extensions_unknown",
       R"svg(<rect x="30" y="10" width="20" height="20" requiredExtensions="https://example.invalid/ext"/>)svg"},
      {"group_system_language_unmatched",
       R"svg(<g systemLanguage="xx"><rect x="30" y="10" width="20" height="20"/></g>)svg"},
      {"switch_unselected_child",
       R"svg(<switch><rect x="10" y="10" width="0" height="0"/><rect x="30" y="10" width="20" height="20"/></switch>)svg"},
      {"use_system_language_unmatched",
       R"svg(<defs><rect id="hiddenRef" x="30" y="10" width="20" height="20" systemLanguage="xx"/></defs><use href="#hiddenRef"/>)svg"},
  }};

  for (const auto& testCase : kCases) {
    SCOPED_TRACE(testCase.name);
    const std::string svg =
        std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="40">
          <clipPath id="half" clipPathUnits="objectBoundingBox">
            <rect width="0.5" height="1"/>
          </clipPath>
          <g id="grp" clip-path="url(#half)">
            <rect x="10" y="10" width="20" height="20" fill="green"/>)svg") +
        std::string(testCase.extraMarkup) + "</g></svg>";
    SVGDocument document = ParseDocument(svg);
    EXPECT_THAT(Graphics(document, "#grp").getBBox(), IsBox(10, 10, 20, 20));
  }
}

}  // namespace
}  // namespace donner::svg
