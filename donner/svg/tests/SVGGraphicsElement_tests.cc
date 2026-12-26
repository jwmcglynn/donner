#include "donner/svg/SVGGraphicsElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cctype>
#include <cmath>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGMarkerElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"

using testing::Eq;
using testing::Ne;
using testing::Optional;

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

/// Matches a box whose corners are each within 1e-6 of \p expected's.
MATCHER_P(BoxNear, expected,
          std::string(negation ? "is not" : "is") + " within 1e-6 of " +
              testing::PrintToString(expected)) {
  constexpr double kTolerance = 1e-6;
  return std::abs(arg.topLeft.x - expected.topLeft.x) <= kTolerance &&
         std::abs(arg.topLeft.y - expected.topLeft.y) <= kTolerance &&
         std::abs(arg.bottomRight.x - expected.bottomRight.x) <= kTolerance &&
         std::abs(arg.bottomRight.y - expected.bottomRight.y) <= kTolerance;
}

// Canvas mapping of the outermost svg below: the 100x100 viewBox fits the 400x200 viewport with
// scale 2 and a horizontal centering offset of 100 (xMidYMid meet), then the root's own
// `translate(5 7)` moves the result, so a document point p lands at 2p + (105, 7).
//
// The nested svg maps its 10x10 viewBox into its 40x20 viewport with xMaxYMid meet: scale 2, the
// 20x20 content is pushed 20 to the right, and the viewport origin adds (10, 15), so a content
// point q lands at 2q + (30, 15) before its own `scale(0.5)`.
constexpr std::string_view kNestedViewports = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" id="root" width="400" height="200"
       viewBox="0 0 100 100" transform="translate(5 7)">
    <g id="group" transform="translate(10 20)">
      <rect id="rotated" width="10" height="5" transform="rotate(90)"/>
      <svg id="inner" x="10" y="15" width="40" height="20" viewBox="0 0 10 10"
           preserveAspectRatio="xMaxYMid meet" transform="scale(0.5)">
        <rect id="innerRect" width="1" height="1" transform="translate(1 2)"/>
      </svg>
    </g>
  </svg>
)svg";

TEST(SVGGraphicsElementTests, ElementFromWorldIsDocumentFromElement) {
  SVGDocument document = ParseDocument(kNestedViewports);

  // The outermost viewBox fit and root transform are not part of elementFromWorld.
  EXPECT_THAT(document.svgElement().elementFromWorld(), TransformIsIdentity());
  // rotate(90), then translate(10 20).
  EXPECT_THAT(Graphics(document, "#rotated").elementFromWorld(),
              TransformIs(0.0, 1.0, -1.0, 0.0, 10.0, 20.0));
  // (1, 2) -> (32, 19) -> (16, 9.5) -> (26, 29.5).
  EXPECT_THAT(Graphics(document, "#innerRect").elementFromWorld(),
              TransformIs(1.0, 0.0, 0.0, 1.0, 26.0, 29.5));
}

TEST(SVGGraphicsElementTests, GetCTMOfOutermostSvgIsItsCanvasMapping) {
  SVGDocument document = ParseDocument(kNestedViewports);
  SVGGraphicsElement root = document.svgElement();

  EXPECT_THAT(root.getCTM(), Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 105.0, 7.0)));
  EXPECT_THAT(root.getScreenCTM(), Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 105.0, 7.0)));
  EXPECT_THAT(root.getScreenCTM(), Optional(TransformEq(document.canvasFromDocumentTransform())));
}

TEST(SVGGraphicsElementTests, GetCTMUnderOutermostSvgMapsToCanvas) {
  SVGDocument document = ParseDocument(kNestedViewports);

  // translate(10 20), then 2p + (105, 7).
  EXPECT_THAT(Graphics(document, "#group").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 125.0, 47.0)));
  // rotate(90) scaled by 2, with the group and canvas offsets.
  EXPECT_THAT(Graphics(document, "#rotated").getCTM(),
              Optional(TransformIs(0.0, 2.0, -2.0, 0.0, 125.0, 47.0)));
  EXPECT_THAT(Graphics(document, "#rotated").getScreenCTM(),
              Optional(TransformIs(0.0, 2.0, -2.0, 0.0, 125.0, 47.0)));
}

TEST(SVGGraphicsElementTests, GetCTMStopsAtNestedViewport) {
  SVGDocument document = ParseDocument(kNestedViewports);
  SVGGraphicsElement innerRect = Graphics(document, "#innerRect");

  // Into the group's user space, where the nested svg is placed: (1, 2) -> (32, 19) -> (16, 9.5).
  EXPECT_THAT(innerRect.getCTM(), Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 16.0, 9.5)));
  // Continue through the group and the canvas mapping: (26, 29.5) -> (157, 66).
  EXPECT_THAT(innerRect.getScreenCTM(), Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 157.0, 66.0)));

  // The nested svg's own matrix includes its viewBox mapping and transform, and its nearest
  // viewport is the outermost svg: q -> q + (15, 7.5) -> + (10, 20) -> 2(.) + (105, 7).
  EXPECT_THAT(Graphics(document, "#inner").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 155.0, 62.0)));
}

TEST(SVGGraphicsElementTests, GetScreenCTMFollowsCanvasSize) {
  SVGDocument document = ParseDocument(kNestedViewports);
  document.setCanvasSize(800, 400);
  const Transform2d canvasFromDocument = document.canvasFromDocumentTransform();
  // The 100x100 viewBox now fits the 800x400 viewport with scale 4 and a horizontal centering
  // offset of 200, and the root's `translate(5 7)` moves the result.
  ASSERT_THAT(canvasFromDocument, TransformIs(4.0, 0.0, 0.0, 4.0, 205.0, 7.0));

  EXPECT_THAT(Graphics(document, "#innerRect").getScreenCTM(),
              Optional(TransformEq(Transform2d::Translate(26.0, 29.5) * canvasFromDocument)));
  // Nested viewport mapping does not depend on the canvas size.
  EXPECT_THAT(Graphics(document, "#innerRect").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 16.0, 9.5)));
}

// SVG 2 is ambiguous about whether a use element's x/y belong to its own matrix. Like Chromium,
// the use matrix leaves x/y out, and the use element's bounding box includes them.
TEST(SVGGraphicsElementTests, GetCTMOfUseExcludesPosition) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <defs>
        <rect id="source" width="4" height="4" transform="translate(3 4)"/>
      </defs>
      <use id="instance" href="#source" x="5" y="6" transform="scale(3)"/>
    </svg>
  )svg");

  // The use's transform list, then the canvas doubles; x/y are not applied.
  EXPECT_THAT(Graphics(document, "#instance").getCTM(),
              Optional(TransformIs(6.0, 0.0, 0.0, 6.0, 0.0, 0.0)));
  EXPECT_THAT(Graphics(document, "#instance").getScreenCTM(),
              Optional(TransformIs(6.0, 0.0, 0.0, 6.0, 0.0, 0.0)));
  // The referenced definition is not rendered in place; its matrix follows its tree position.
  EXPECT_THAT(Graphics(document, "#source").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 6.0, 8.0)));
}

// A viewBox on the referenced symbol or svg belongs to the instance, not to the use matrix.
TEST(SVGGraphicsElementTests, GetCTMOfUseOfViewportElementIsItsTransformOnly) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <defs>
        <symbol id="sym" viewBox="0 0 10 10" width="20" height="20">
          <rect width="10" height="10"/>
        </symbol>
        <svg id="nested" viewBox="0 0 10 10" width="20" height="20">
          <rect width="10" height="10"/>
        </svg>
      </defs>
      <use id="symbolUse" href="#sym" x="5" y="6" transform="scale(3)"/>
      <use id="svgUse" href="#nested" x="5" y="6" transform="scale(3)"/>
    </svg>
  )svg");

  // scale(3), then the canvas doubles; neither x/y nor the target's viewBox scale is applied.
  EXPECT_THAT(Graphics(document, "#symbolUse").getCTM(),
              Optional(TransformIs(6.0, 0.0, 0.0, 6.0, 0.0, 0.0)));
  EXPECT_THAT(Graphics(document, "#svgUse").getCTM(),
              Optional(TransformIs(6.0, 0.0, 0.0, 6.0, 0.0, 0.0)));
}

// The use element's transform-origin still applies when its x/y do not.
TEST(SVGGraphicsElementTests, GetCTMOfUseIncludesTransformOrigin) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <defs>
        <rect id="source" width="4" height="4"/>
      </defs>
      <use id="instance" href="#source" x="5" y="6" transform="scale(3)" transform-origin="10 10"/>
    </svg>
  )svg");

  // scale(3) about (10, 10) maps p to 3p - (20, 20), and the root viewBox doubles it.
  EXPECT_THAT(Graphics(document, "#instance").getCTM(),
              Optional(TransformIs(6.0, 0.0, 0.0, 6.0, -40.0, -40.0)));
}

// The use box, which includes x/y, mapped through the use matrix lands where the instance renders.
TEST(SVGGraphicsElementTests, GetCTMOfUseMapsItsBoxToTheRenderedPosition) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <defs>
        <rect id="source" width="4" height="4" transform="translate(3 4)"/>
      </defs>
      <g transform="translate(2 1)">
        <use id="instance" href="#source" x="5" y="6" transform="scale(3)"/>
      </g>
    </svg>
  )svg");
  const SVGUseElement use = Graphics(document, "#instance").cast<SVGUseElement>();

  // The referenced rect, (3, 4) to (7, 8), moved by the use's x/y.
  const Box2d useBox = Box2d::FromXYWH(8, 10, 4, 4);
  EXPECT_THAT(use.getBBox(), BoxNear(useBox));
  const std::optional<Box2d> rendered = use.worldBounds();
  ASSERT_THAT(rendered, Ne(std::nullopt));
  const Box2d renderedOnCanvas = document.canvasFromDocumentTransform().transformBox(*rendered);

  const std::optional<Transform2d> screenCTM = use.getScreenCTM();
  ASSERT_THAT(screenCTM, Ne(std::nullopt));
  EXPECT_THAT(screenCTM->transformBox(useBox), BoxNear(renderedOnCanvas));
  const std::optional<Transform2d> ctm = use.getCTM();
  ASSERT_THAT(ctm, Ne(std::nullopt));
  EXPECT_THAT(ctm->transformBox(useBox), BoxNear(renderedOnCanvas));
}

// A chain that overflows is zero scale rather than infinite, whether two finite scales multiply out
// of range or one element's own transform does; the outer translations do not show through. The own
// transform needs a relative length, because parsing already rejects one that overflows without it.
TEST(SVGGraphicsElementTests, GetCTMOfOverflowingTransformsIsZeroScale) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 50 50">
      <g transform="translate(10 20) scale(1e200)">
        <rect id="product" width="1" height="1" transform="scale(1e200)"/>
      </g>
      <g transform="translate(10 20)">
        <rect id="ownTransform" width="1" height="1"
              style="transform: scale(1e200) translate(1em) scale(1e200)"/>
      </g>
      <svg x="5" y="5" width="20" height="20">
        <g transform="translate(10 20) scale(1e200)">
          <rect id="inNestedViewport" width="1" height="1" transform="scale(1e200)"/>
        </g>
      </svg>
    </svg>
  )svg");

  for (const std::string_view selector : {"#product", "#ownTransform", "#inNestedViewport"}) {
    SCOPED_TRACE(selector);
    const SVGGraphicsElement element = Graphics(document, selector);
    EXPECT_THAT(element.elementFromWorld(), TransformIs(0.0, 0.0, 0.0, 0.0, 0.0, 0.0));
    EXPECT_THAT(element.getCTM(), Optional(TransformIs(0.0, 0.0, 0.0, 0.0, 0.0, 0.0)));
    EXPECT_THAT(element.getScreenCTM(), Optional(TransformIs(0.0, 0.0, 0.0, 0.0, 0.0, 0.0)));
  }
}

TEST(SVGGraphicsElementTests, GetCTMOfNestedSvgWithoutViewBoxUsesPosition) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <svg id="plain" x="3" y="4" width="20" height="20">
        <rect id="plainRect" width="1" height="1" transform="translate(1 1)"/>
      </svg>
    </svg>
  )svg");

  // The nested svg without a viewBox only offsets its content; the root viewBox then doubles it.
  EXPECT_THAT(Graphics(document, "#plainRect").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 4.0, 5.0)));
  EXPECT_THAT(Graphics(document, "#plainRect").getScreenCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 8.0, 10.0)));
}

TEST(SVGGraphicsElementTests, GetCTMStopsAtTheClosestOfTwoNestedViewports) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <svg id="outerNested" x="10" width="50" height="50">
        <svg id="innerNested" y="5" width="20" height="20">
          <rect id="deep" width="1" height="1" transform="translate(1 0)"/>
        </svg>
      </svg>
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#deep").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 1.0, 5.0)));
  EXPECT_THAT(Graphics(document, "#innerNested").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 10.0, 5.0)));
  EXPECT_THAT(Graphics(document, "#deep").getScreenCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 11.0, 5.0)));
}

TEST(SVGGraphicsElementTests, GetCTMIncludesAncestorTransformOrigin) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <g transform="scale(2)" transform-origin="10 10">
        <rect id="originRect" width="1" height="1" transform="translate(1 0)"/>
      </g>
    </svg>
  )svg");

  // scale(2) about (10, 10) maps p to 2p - (10, 10); after translate(1 0) that is 2p - (8, 10),
  // and the root viewBox doubles it.
  EXPECT_THAT(Graphics(document, "#originRect").getCTM(),
              Optional(TransformIs(4.0, 0.0, 0.0, 4.0, -16.0, -20.0)));
}

TEST(SVGGraphicsElementTests, GetCTMReflectsTransformChanges) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <g id="mover"><rect id="moved" width="1" height="1"/></g>
    </svg>
  )svg");
  SVGGraphicsElement moved = Graphics(document, "#moved");
  ASSERT_THAT(moved.getCTM(), Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 0.0, 0.0)));

  document.querySelector("#mover")->setAttribute("transform", "translate(7 0)");
  EXPECT_THAT(moved.getCTM(), Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 14.0, 0.0)));
  EXPECT_THAT(moved.getScreenCTM(), Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 14.0, 0.0)));
}

TEST(SVGGraphicsElementTests, GetCTMOfNonRenderedElementsUsesTreePosition) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 50 50">
      <g display="none" transform="translate(1 2)">
        <rect id="hidden" width="1" height="1" transform="translate(3 4)"/>
      </g>
      <mask id="mask">
        <rect id="masked" width="1" height="1" transform="translate(5 6)"/>
      </mask>
      <symbol id="symbol" viewBox="0 0 10 10">
        <rect id="symbolRect" width="1" height="1" transform="translate(7 8)"/>
      </symbol>
      <g transform="translate(10 0)">
        <clipPath id="clip">
          <rect id="clipRect" width="1" height="1" transform="translate(1 1)"/>
        </clipPath>
      </g>
    </svg>
  )svg");

  // display: none still resolves style, so the matrix is the one implied by the tree.
  EXPECT_THAT(Graphics(document, "#hidden").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 8.0, 12.0)));
  // Mask content keeps its tree position; elementFromWorld is relative to the mask.
  EXPECT_THAT(Graphics(document, "#masked").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 10.0, 12.0)));
  EXPECT_THAT(Graphics(document, "#masked").elementFromWorld(),
              TransformIs(1.0, 0.0, 0.0, 1.0, 5.0, 6.0));
  // A symbol that no use instantiates has no viewport size: it ends the walk without a mapping.
  EXPECT_THAT(Graphics(document, "#symbolRect").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 7.0, 8.0)));
  EXPECT_THAT(Graphics(document, "#symbolRect").getScreenCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 14.0, 16.0)));
  // clipPath content does not inherit the group's transform when rendered, but its DOM matrices
  // follow the tree: (1, 1) + (10, 0), then the root viewBox doubles it.
  EXPECT_THAT(Graphics(document, "#clipRect").elementFromWorld(),
              TransformIs(1.0, 0.0, 0.0, 1.0, 1.0, 1.0));
  EXPECT_THAT(Graphics(document, "#clipRect").getScreenCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 22.0, 2.0)));
}

TEST(SVGGraphicsElementTests, GetCTMOfDisconnectedElementIsNull) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g id="removed"><rect id="child" width="1" height="1"/></g>
    </svg>
  )svg");

  SVGRectElement created = SVGRectElement::Create(document);
  EXPECT_THAT(created.getCTM(), Eq(std::nullopt));
  EXPECT_THAT(created.getScreenCTM(), Eq(std::nullopt));

  SVGGraphicsElement child = Graphics(document, "#child");
  ASSERT_THAT(child.getCTM(), Ne(std::nullopt));
  document.querySelector("#removed")->remove();
  EXPECT_THAT(child.getCTM(), Eq(std::nullopt));
  EXPECT_THAT(child.getScreenCTM(), Eq(std::nullopt));

  // An element appended under a detached parent is still not in the document.
  SVGGElement detachedGroup = SVGGElement::Create(document);
  SVGRectElement detachedChild = SVGRectElement::Create(document);
  detachedGroup.appendChild(detachedChild);
  EXPECT_THAT(detachedChild.getCTM(), Eq(std::nullopt));
}

TEST(SVGGraphicsElementTests, OwnerSVGElementAndViewportElement) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="root">
      <g id="group">
        <rect id="rect" width="1" height="1"/>
        <svg id="inner"><g><rect id="innerRect" width="1" height="1"/></g></svg>
      </g>
      <symbol id="symbol"><rect id="symbolRect" width="1" height="1"/></symbol>
      <foreignObject width="10" height="10" transform="translate(3 0)">
        <rect id="foreignRect" width="1" height="1" transform="translate(0 2)"/>
      </foreignObject>
    </svg>
  )svg");
  // querySelector searches below the root, so take the root from the document.
  const SVGElement root = document.svgElement();
  const SVGElement inner = document.querySelector("#inner").value();
  const SVGElement symbol = document.querySelector("#symbol").value();

  EXPECT_THAT(root.ownerSVGElement(), Eq(std::nullopt));
  EXPECT_THAT(root.viewportElement(), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#rect")->ownerSVGElement(), Optional(root));
  EXPECT_THAT(document.querySelector("#rect")->viewportElement(), Optional(root));
  EXPECT_THAT(inner.ownerSVGElement(), Optional(root));
  EXPECT_THAT(inner.viewportElement(), Optional(root));
  EXPECT_THAT(document.querySelector("#innerRect")->ownerSVGElement(), Optional(inner));
  EXPECT_THAT(document.querySelector("#innerRect")->viewportElement(), Optional(inner));
  // A symbol establishes a viewport but is not an svg element.
  EXPECT_THAT(document.querySelector("#symbolRect")->viewportElement(), Optional(symbol));
  EXPECT_THAT(document.querySelector("#symbolRect")->ownerSVGElement(), Optional(root));
  // foreignObject establishes a CSS containing block, not an SVG viewport.
  EXPECT_THAT(document.querySelector("#foreignRect")->viewportElement(), Optional(root));
  EXPECT_THAT(Graphics(document, "#foreignRect").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 3.0, 2.0)));

  EXPECT_THAT(SVGRectElement::Create(document).ownerSVGElement(), Eq(std::nullopt));
}

struct SteppedAngle {
  std::string css;
  double degrees;
};

std::ostream& operator<<(std::ostream& os, const SteppedAngle& angle) {
  return os << angle.css << " = " << angle.degrees << "deg";
}

class SteppedAngleTest : public testing::TestWithParam<SteppedAngle> {};

// `round()`, `mod()` and `rem()` jump at multiples of their step, so an angle that is a multiple of
// the step only keeps its value if angles are computed in degrees, the canonical unit.
// Gradians and radians are not always exact in degrees, so the same functions can lose a step
// there, as they do in browsers that compute in degrees. The last digit of `asin(0.5)` and
// `acos(0.5)` depends on the math library, so only inverse functions with an exact result are
// listed.
//
// Computing in radians gives the same result for eight of the cases, which only guard against
// regressions: `round(down, 21grad, 3grad)`, `round(down, 45grad, 9grad)`, `mod(100grad, 10grad)`,
// `mod(0.5turn, 0.1turn)`, the three inverse functions and `calc(60deg * 2)`.
TEST_P(SteppedAngleTest, IsComputedInDegrees) {
  const std::string& css = GetParam().css;
  const double degrees = GetParam().degrees;
  const double radians = degrees * MathConstants<double>::kDegToRad;
  SVGDocument document = ParseDocument(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
        <marker id="marker" orient=")svg" +
      css + R"svg("/>
        <rect id="rotate" style="transform: rotate()svg" +
      css + R"svg()"/>
        <rect id="skew" style="transform: skewX()svg" +
      css + R"svg()"/>
        <rect id="filter" style="filter: hue-rotate()svg" +
      css + R"svg()"/>
      </svg>)svg");

  EXPECT_THAT(Graphics(document, "#rotate").transform(), TransformEq(Transform2d::Rotate(radians)));
  EXPECT_THAT(Graphics(document, "#skew").transform(), TransformEq(Transform2d::SkewX(radians)));

  const auto filter = Graphics(document, "#filter").getComputedStyle().filter.get();
  ASSERT_THAT(filter, Optional(testing::SizeIs(1)));
  EXPECT_THAT(filter->front().get<FilterEffect::HueRotate>().angleDegrees,
              testing::DoubleNear(degrees, 1e-9));

  const MarkerOrient orient = document.querySelector("#marker")->cast<SVGMarkerElement>().orient();
  EXPECT_THAT(orient.computeAngleRadians(Vector2d()) * MathConstants<double>::kRadToDeg,
              testing::DoubleNear(degrees, 1e-9));
}

INSTANTIATE_TEST_SUITE_P(
    CssMath, SteppedAngleTest,
    testing::Values(
        SteppedAngle{"mod(60deg, 20deg)", 0.0}, SteppedAngle{"mod(30deg, 10deg)", 0.0},
        SteppedAngle{"rem(60deg, 20deg)", 0.0}, SteppedAngle{"round(down, 9deg, 3deg)", 9.0},
        SteppedAngle{"round(down, 1rad, 0.1rad)", 0.9 * MathConstants<double>::kRadToDeg},
        SteppedAngle{"round(down, 11rad, 1rad)", 10.0 * MathConstants<double>::kRadToDeg},
        SteppedAngle{"round(down, 9grad, 3grad)", 5.4},
        SteppedAngle{"round(down, 18grad, 6grad)", 10.8},
        SteppedAngle{"round(down, 21grad, 3grad)", 18.9},
        SteppedAngle{"round(down, 45grad, 9grad)", 40.5}, SteppedAngle{"mod(100grad, 10grad)", 0.0},
        SteppedAngle{"mod(0.5turn, 0.1turn)", 0.0},
        SteppedAngle{"round(down, 0.7turn, 0.1turn)", 216.0},
        SteppedAngle{"round(down, asin(1), 15deg)", 90.0},
        SteppedAngle{"round(down, acos(-1), 15deg)", 180.0},
        SteppedAngle{"round(down, atan(1), 15deg)", 45.0}, SteppedAngle{"calc(60deg * 2)", 120.0}),
    [](const testing::TestParamInfo<SteppedAngle>& info) {
      std::string name;
      for (const char c : info.param.css) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
          name += c;
        }
      }
      return name;
    });

TEST(SVGGraphicsElementTests, ConditionalProcessingListsReadTheAttributes) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="unset"/>
      <rect id="empty" requiredExtensions="" systemLanguage=" , "/>
      <rect id="set" requiredExtensions=" http://a.test/x&#9;http://b.test/y "
            systemLanguage="en-GB , de,,fr"/>
    </svg>
  )svg");

  // A missing attribute and an empty list differ: only the first one lets the element render.
  EXPECT_THAT(Graphics(document, "#unset").requiredExtensions(), HoldsValue(Eq(std::nullopt)));
  EXPECT_THAT(Graphics(document, "#unset").systemLanguage(), HoldsValue(Eq(std::nullopt)));
  EXPECT_THAT(Graphics(document, "#empty").requiredExtensions(),
              HoldsValue(Optional(testing::IsEmpty())));
  EXPECT_THAT(Graphics(document, "#empty").systemLanguage(),
              HoldsValue(Optional(testing::IsEmpty())));
  EXPECT_THAT(Graphics(document, "#set").requiredExtensions(),
              HoldsValue(Optional(testing::ElementsAre("http://a.test/x", "http://b.test/y"))));
  EXPECT_THAT(Graphics(document, "#set").systemLanguage(),
              HoldsValue(Optional(testing::ElementsAre("en-GB", "de", "fr"))));
}

TEST(SVGGraphicsElementTests, ConditionalProcessingSettersChangeWhatRenders) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">
      <rect id="rect" width="20" height="20"/>
    </svg>
  )svg");
  document.setUserLanguages({"en"});
  document.setSupportedExtensions({"http://a.test/x"});
  SVGGraphicsElement rect = Graphics(document, "#rect");
  DonnerController controller(document);
  const auto hitElement = [&controller] { return controller.findIntersecting(Vector2d(10, 10)); };
  ASSERT_THAT(hitElement(), testing::Ne(std::nullopt));

  rect.setSystemLanguage(std::vector<RcString>{"de", "fr"});
  EXPECT_THAT(rect.getAttribute("systemLanguage"), Optional(RcString("de, fr")));
  EXPECT_THAT(hitElement(), testing::Eq(std::nullopt));
  rect.setSystemLanguage(std::vector<RcString>{"de", "en"});
  EXPECT_THAT(hitElement(), testing::Ne(std::nullopt));
  rect.setSystemLanguage(std::vector<RcString>());
  EXPECT_THAT(rect.systemLanguage(), HoldsValue(Optional(testing::IsEmpty())));
  EXPECT_THAT(hitElement(), testing::Eq(std::nullopt));
  rect.setSystemLanguage(std::nullopt);
  EXPECT_THAT(rect.systemLanguage(), HoldsValue(Eq(std::nullopt)));
  EXPECT_THAT(hitElement(), testing::Ne(std::nullopt));

  rect.setRequiredExtensions(std::vector<RcString>{"http://a.test/x", "http://b.test/y"});
  EXPECT_THAT(rect.getAttribute("requiredExtensions"),
              Optional(RcString("http://a.test/x http://b.test/y")));
  EXPECT_THAT(hitElement(), testing::Eq(std::nullopt));
  rect.setRequiredExtensions(std::vector<RcString>{"http://a.test/x"});
  EXPECT_THAT(hitElement(), testing::Ne(std::nullopt));
  rect.setRequiredExtensions(std::nullopt);
  EXPECT_THAT(rect.requiredExtensions(), HoldsValue(Eq(std::nullopt)));
  EXPECT_THAT(hitElement(), testing::Ne(std::nullopt));
}

struct ListAttribute {
  std::string_view name;       // Refers to a string literal.
  std::string_view separator;  // Refers to a string literal, the separator that the setter writes.
  Expected<std::optional<std::vector<RcString>>, DomError> (SVGGraphicsElement::*get)() const;
  Expected<void, DomError> (SVGGraphicsElement::*set)(const std::optional<std::vector<RcString>>&);
};

std::ostream& operator<<(std::ostream& os, const ListAttribute& attribute) {
  return os << attribute.name;
}

constexpr std::size_t kSmallPayloadLimit = 64 * 1024;

/// The longest value of \p name that fits \ref kSmallPayloadLimit: 64 bytes for each byte of the
/// name and the value, and 128 bytes for the attribute.
std::size_t LongestValue(std::string_view name) {
  return (kSmallPayloadLimit - 128) / 64 - name.size();
}

/// The longest value of \p name that the parser accepts in \ref ParseWithSmallLimit's document,
/// where the attribute of the root takes a part of the limit.
std::size_t LongestParsedValue(std::string_view name) {
  constexpr std::size_t kRootBytes =
      64 * std::string_view("xmlnshttp://www.w3.org/2000/svg").size() + 128;
  return (kSmallPayloadLimit - kRootBytes - 128) / 64 - name.size();
}

/// A document whose only other attribute is the namespace of the root.
SVGDocument ParseWithSmallLimit(std::string_view attributes, ParseWarningSink& warnings) {
  parser::SVGParser::Options options;
  options.maximumParsedPayloadSize = kSmallPayloadLimit;
  auto result = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect )" + std::string(attributes) + "/></svg>",
      warnings, options);
  EXPECT_THAT(result, NoParseError());
  return std::move(result).result();
}

class ListAttributeLimitTest : public testing::TestWithParam<ListAttribute> {};

INSTANTIATE_TEST_SUITE_P(Attributes, ListAttributeLimitTest,
                         testing::Values(ListAttribute{"requiredExtensions", " ",
                                                       &SVGGraphicsElement::requiredExtensions,
                                                       &SVGGraphicsElement::setRequiredExtensions},
                                         ListAttribute{"systemLanguage", ", ",
                                                       &SVGGraphicsElement::systemLanguage,
                                                       &SVGGraphicsElement::setSystemLanguage}),
                         testing::PrintToStringParamName());

TEST_P(ListAttributeLimitTest, GetterRefusesAValueOverTheLimit) {
  const ListAttribute& attribute = GetParam();
  const std::size_t longest = LongestValue(attribute.name);
  const std::size_t longestParsed = LongestParsedValue(attribute.name);
  for (const std::size_t size : {longestParsed, longestParsed + 1, longest, longest + 1}) {
    SCOPED_TRACE(size);
    const bool isParsed = size <= longestParsed;
    std::string value;
    while (value.size() < size) {
      value += value.size() % 2 == 0 ? 'x' : attribute.separator[0];
    }
    ParseWarningSink warnings;
    SVGDocument document =
        ParseWithSmallLimit(std::string(attribute.name) + "=\"" + value + "\"", warnings);
    const SVGGraphicsElement rect = Graphics(document, "rect");

    EXPECT_THAT(warnings.warnings(), testing::SizeIs(isParsed ? 0 : 1));
    EXPECT_THAT(rect.getAttribute(attribute.name), Optional(Eq(value)));
    // Rendering evaluates this component, so it ignores an attribute that is refused.
    const auto* rendered =
        rect.entityHandle().try_get<components::ConditionalProcessingComponent>();
    EXPECT_THAT(rendered != nullptr, Eq(isParsed));
    if (size <= longest) {
      EXPECT_THAT((rect.*attribute.get)(),
                  HoldsValue(Optional(
                      testing::AllOf(testing::SizeIs((size + 1) / 2), testing::Each(Eq("x"))))));
    } else {
      EXPECT_THAT((rect.*attribute.get)(), IsDomError(DomErrorType::OperationError));
    }
  }
}

TEST_P(ListAttributeLimitTest, SetterRefusesWhatTheGetterWouldRefuse) {
  const ListAttribute& attribute = GetParam();
  ParseWarningSink warnings;
  SVGDocument document = ParseWithSmallLimit("", warnings);
  SVGGraphicsElement rect = Graphics(document, "rect");

  // Many entries and one that fills the rest, so that the separators count too.
  constexpr std::size_t kShortEntries = 300;
  std::vector<RcString> values(kShortEntries, RcString("x"));
  const std::size_t parsedRest =
      LongestParsedValue(attribute.name) - kShortEntries * (1 + attribute.separator.size());
  values.emplace_back(std::string(parsedRest, 'y'));
  EXPECT_THAT((rect.*attribute.set)(values), Succeeds());
  EXPECT_THAT((rect.*attribute.get)(), HoldsValue(Optional(Eq(values))));

  std::vector<RcString> parsedTooLong = values;
  parsedTooLong.back() = RcString(std::string(parsedRest + 1, 'y'));
  EXPECT_THAT((rect.*attribute.set)(parsedTooLong), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT((rect.*attribute.get)(), HoldsValue(Optional(Eq(values))));

  // An element that is not in the source is bounded only by ListAttributeFits.
  std::vector<RcString> detachedValues(kShortEntries, RcString("x"));
  const std::size_t detachedRest =
      LongestValue(attribute.name) - kShortEntries * (1 + attribute.separator.size());
  detachedValues.emplace_back(std::string(detachedRest, 'y'));
  std::vector<RcString> detachedTooLong = detachedValues;
  detachedTooLong.back() = RcString(std::string(detachedRest + 1, 'y'));
  SVGGraphicsElement detached = SVGRectElement::Create(document);
  EXPECT_THAT((detached.*attribute.set)(detachedValues), Succeeds());
  EXPECT_THAT((detached.*attribute.get)(), HoldsValue(Optional(Eq(detachedValues))));
  EXPECT_THAT((detached.*attribute.set)(std::nullopt), Succeeds());
  EXPECT_THAT((detached.*attribute.set)(detachedTooLong), IsDomError(DomErrorType::OperationError));
  EXPECT_THAT(detached.getAttribute(attribute.name), Eq(std::nullopt));

  EXPECT_THAT((rect.*attribute.set)(std::nullopt), Succeeds());
  EXPECT_THAT((rect.*attribute.get)(), HoldsValue(Eq(std::nullopt)));
}

TEST(SVGGraphicsElementTests, TransformBoxAffectsCTMAndPercentages) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
      <rect id="fillBox" x="20" y="30" width="100" height="50" stroke="black" stroke-width="10"
            style="transform-box: fill-box; transform-origin: 50% 50%; transform: scale(2)" />
      <rect id="contentBox" x="20" y="30" width="100" height="50" stroke="black" stroke-width="10"
            style="transform-box: content-box; transform-origin: 50% 50%; transform: scale(2)" />
      <rect id="strokeBox" x="20" y="30" width="100" height="50" stroke="black" stroke-width="10"
            style="transform-box: stroke-box; transform-origin: 0% 0%; transform: translate(50%, 100%)" />
      <rect id="borderBox" x="20" y="30" width="100" height="50" stroke="black" stroke-width="10"
            style="transform-box: border-box; transform-origin: 0% 0%; transform: translate(50%, 100%)" />
      <rect id="viewBox" x="20" y="30" width="100" height="50" stroke="black" stroke-width="10"
            style="transform-box: view-box; transform-origin: 50% 50%; transform: scale(2)" />
      <rect id="attrFillBox" x="20" y="30" width="100" height="50"
            transform-box="fill-box" transform-origin="50% 50%" transform="scale(2)" />
    </svg>
  )svg");

  EXPECT_THAT(Graphics(document, "#fillBox").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, -70.0, -55.0)));
  EXPECT_THAT(Graphics(document, "#contentBox").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, -70.0, -55.0)));
  EXPECT_THAT(Graphics(document, "#strokeBox").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 55.0, 60.0)));
  EXPECT_THAT(Graphics(document, "#borderBox").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 55.0, 60.0)));
  EXPECT_THAT(Graphics(document, "#viewBox").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, -100.0, -100.0)));
  EXPECT_THAT(Graphics(document, "#attrFillBox").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, -70.0, -55.0)));
}

TEST(SVGGraphicsElementTests, TransformBoxOnGroupsNestedSvgAndUnstrokedShapes) {
  SVGDocument document = ParseDocument(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
      <rect id="noStroke" x="20" y="30" width="100" height="50" stroke="none" stroke-width="10"
            style="transform-box: stroke-box; transform: translate(50%, 100%)" />
      <g id="groupFill" style="transform-box: fill-box; transform-origin: 50% 50%; transform: scale(2)">
        <rect x="10" y="20" width="30" height="40" />
        <rect x="60" y="20" width="30" height="40" transform="translate(10 0)" />
      </g>
      <g id="groupStroke" style="transform-box: stroke-box; transform: translate(50%, 0)">
        <rect x="10" y="20" width="40" height="20" stroke="black" stroke-width="10" />
      </g>
      <g id="emptyGroup" style="transform-box: fill-box; transform-origin: 50% 50%; transform: translate(50%, 50%) scale(2)" />
      <svg id="nestedFill" x="50" y="50" width="100" height="100" viewBox="0 0 50 50"
           style="transform-box: fill-box; transform-origin: 50% 50%; transform: scale(2)">
        <rect x="0" y="0" width="10" height="20" />
      </svg>
      <svg id="nestedView" x="50" y="50" width="100" height="100" viewBox="0 0 50 50"
           style="transform-box: view-box; transform-origin: 50% 50%; transform: scale(2)">
        <rect x="0" y="0" width="10" height="20" />
      </svg>
    </svg>
  )svg");

  // Unstroked rect: stroke-box equals fill-box (100x50).
  EXPECT_THAT(Graphics(document, "#noStroke").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 50.0, 50.0)));

  // Group fill-box spans [10, 100] x [20, 60], center (55, 40).
  EXPECT_THAT(Graphics(document, "#groupFill").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, -55.0, -40.0)));

  // Group stroke-box spans [5, 55] x [15, 45], width 50 => translate(50%, 0) = (25, 0).
  EXPECT_THAT(Graphics(document, "#groupStroke").getCTM(),
              Optional(TransformIs(1.0, 0.0, 0.0, 1.0, 25.0, 0.0)));

  // Empty group has a 0x0 box at (0, 0): percentage translate is 0 and scale pivots at (0, 0).
  EXPECT_THAT(Graphics(document, "#emptyGroup").getCTM(),
              Optional(TransformIs(2.0, 0.0, 0.0, 2.0, 0.0, 0.0)));

  // Nested <svg> maps child rect (0, 0, 10, 20) via scale(2) + translate(50, 50) to [50, 70] x
  // [50, 90] in nested entity space, center (60, 70). Its getCTM includes its viewBox transform
  // (scale(2) * translate(50, 50)) followed by scale(2) about (60, 70) => scale(4) + (40, 30).
  EXPECT_THAT(Graphics(document, "#nestedFill").getCTM(),
              Optional(TransformIs(4.0, 0.0, 0.0, 4.0, 40.0, 30.0)));

  // Under view-box, nested <svg> pivots about parent viewport center (100, 100) =>
  // scale(2) + translate(50, 50) followed by scale(2) about (100, 100) => scale(4) + (0, 0).
  EXPECT_THAT(Graphics(document, "#nestedView").getCTM(),
              Optional(TransformIs(4.0, 0.0, 0.0, 4.0, 0.0, 0.0)));
}

}  // namespace
}  // namespace donner::svg
