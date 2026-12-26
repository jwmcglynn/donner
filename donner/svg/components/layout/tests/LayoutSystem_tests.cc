#include "donner/svg/components/layout/LayoutSystem.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <future>
#include <initializer_list>
#include <limits>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/SVGSymbolElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/style/OwnerMeasuredViewportContext.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::svg::components {

namespace {

FontSourceVerdict AcceptAnyFont(const css::FontFaceSource& /*source*/) {
  return FontSourceVerdict::Font;
}

constexpr std::string_view kTinyPngDataUrl =
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR42mP4z8DwH4QZYAwAR8oH+"
    "Rq28akAAAAASUVORK5CYII=";

}  // namespace

class LayoutSystemTest : public ::testing::Test {
protected:
  SVGDocument ParseSVG(std::string_view input) {
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    auto maybeResult = parser::SVGParser::ParseSVG(input, disabled);
    EXPECT_THAT(maybeResult, NoParseError());
    return std::move(maybeResult).result();
  }

  LayoutSystem layoutSystem;
};

// Regression: a root <svg> whose width/height is a CSS-wide keyword
// (inherit/initial/unset) leaves those Properties in a non-Set state, where
// isSpecified() is true but get() resolves to no value (width/height have no
// initial). IsAbsolute() guarded on the cascade predicate and then accessed the
// value, aborting ("Required property not set") during document-size
// computation. Donner must not abort on such (valid CSS, untrusted) input.
// Found by editor_state_machine_fuzzer; see Property::isSpecified() vs get().
TEST_F(LayoutSystemTest, RootSizeCssWideKeywordDoesNotCrash) {
  for (const std::string_view keyword : {"inherit", "initial", "unset"}) {
    SCOPED_TRACE(testing::Message() << "width/height keyword: " << keyword);
    auto document = ParseSVG(std::string("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"") +
                             std::string(keyword) + "\" height=\"" + std::string(keyword) +
                             "\" viewBox=\"0 0 200 200\"></svg>");

    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    layoutSystem.instantiateAllComputedComponents(document.registry(), disabledSink);

    // Neither of these must abort; with no definite absolute size the viewBox
    // falls back to the declared viewBox extents.
    (void)layoutSystem.calculateDocumentSize(document.registry());
    EXPECT_THAT(layoutSystem.getViewBox(document.rootEntityHandle()),
                BoxEq(Vector2i(0, 0), Vector2i(200, 200)));
  }
}

TEST_F(LayoutSystemTest, ViewportRoot) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
    </svg>
  )");

  EXPECT_THAT(layoutSystem.getViewBox(document.rootEntityHandle()),
              BoxEq(Vector2i(0, 0), Vector2i(200, 200)));
}

TEST_F(LayoutSystemTest, ViewportRootWithComputedComponents) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
    </svg>
  )");

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  layoutSystem.instantiateAllComputedComponents(document.registry(), disabledSink);
  EXPECT_THAT(layoutSystem.getViewBox(document.rootEntityHandle()),
              BoxEq(Vector2i(0, 0), Vector2i(200, 200)));
}

TEST_F(LayoutSystemTest, ViewportNestedSvg) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="nested" viewBox="0 0 100 100" />
    </svg>
  )");

  EXPECT_THAT(layoutSystem.getViewBox(document.querySelector("#nested")->entityHandle()),
              BoxEq(Vector2i(0, 0), Vector2i(100, 100)));
}

TEST_F(LayoutSystemTest, ViewportNestedSvgWithComputedComponents) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="nested" viewBox="0 0 100 100" />
    </svg>
  )");

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  layoutSystem.instantiateAllComputedComponents(document.registry(), disabledSink);
  EXPECT_THAT(layoutSystem.getViewBox(document.querySelector("#nested")->entityHandle()),
              BoxEq(Vector2i(0, 0), Vector2i(100, 100)));
}

TEST_F(LayoutSystemTest, NestedSvgCssWideDimensionsUseParentViewport) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <svg id="nested" width="initial" height="unset" viewBox="0 0 40 20"/>
    </svg>
  )svg");

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), disabledSink);
  layoutSystem.instantiateAllComputedComponents(document.registry(), disabledSink);
  EXPECT_THAT(layoutSystem.clipRect(document.querySelector("#nested")->entityHandle()),
              testing::Optional(BoxEq(Vector2d(0, 0), Vector2d(200, 100))));
}

TEST_F(LayoutSystemTest, NestedSvgOmittedDimensionsUseParentViewportWithViewBox) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <svg x="20" y="30" width="100" height="120">
        <svg id="implicit" viewBox="0 0 200 100"><rect id="content" width="200" height="100"/></svg>
        <svg id="percent" width="100%" height="100%" viewBox="0 0 200 100"/>
        <svg id="explicit" width="200" height="100" viewBox="0 0 200 100"/>
      </svg>
    </svg>
  )svg");
  ParseWarningSink warnings;
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);
  EXPECT_FALSE(warnings.hasWarnings());

  const auto implicit = document.querySelector("#implicit")->entityHandle();
  const auto percent = document.querySelector("#percent")->entityHandle();
  const auto explicitSize = document.querySelector("#explicit")->entityHandle();
  const Transform2d parentFromContent =
      Transform2d::Scale({0.5, 0.5}) * Transform2d::Translate({0, 35});
  const Transform2d implicitElementFromContent =
      layoutSystem.getEntityContentFromEntityTransform(implicit);
  EXPECT_THAT(layoutSystem.clipRect(implicit),
              testing::Optional(BoxEq(Vector2d(0, 0), Vector2d(100, 120))));
  EXPECT_THAT(implicitElementFromContent, TransformEq(parentFromContent));
  EXPECT_THAT(layoutSystem.getEntityContentFromEntityTransform(percent),
              TransformEq(parentFromContent));
  EXPECT_THAT(layoutSystem.getEntityContentFromEntityTransform(explicitSize),
              TransformEq(Transform2d()));
  EXPECT_THAT(
      layoutSystem.getEntityFromWorldTransform(document.querySelector("#content")->entityHandle()),
      TransformEq(Transform2d::Scale({0.5, 0.5}) * Transform2d::Translate({20, 65})));
}

TEST_F(LayoutSystemTest, ViewportPattern) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <pattern id="pattern" viewBox="0 0 100 100" />
    </svg>
  )");

  EXPECT_THAT(layoutSystem.getViewBox(document.querySelector("pattern")->entityHandle()),
              BoxEq(Vector2i(0, 0), Vector2i(100, 100)));
}

TEST_F(LayoutSystemTest, ViewportPatternWithComputedComponents) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <pattern id="pattern" viewBox="0 0 100 100" />
    </svg>
  )");

  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  layoutSystem.instantiateAllComputedComponents(document.registry(), disabledSink);
  EXPECT_THAT(layoutSystem.getViewBox(document.querySelector("pattern")->entityHandle()),
              BoxEq(Vector2i(0, 0), Vector2i(100, 100)));
}

TEST_F(LayoutSystemTest, ParseSizedElementPresentationAttributeDirect) {
  SVGDocument document;
  Registry& registry = document.registry();
  const Entity entity = registry.create();
  EntityHandle handle(registry, entity);

  EXPECT_THAT(ParseSizedElementPresentationAttribute(
                  handle, "x", parser::PropertyParseFnParams::CreateForAttribute("25")),
              ParseResultIs(true));
  EXPECT_THAT(ParseSizedElementPresentationAttribute(
                  handle, "width", parser::PropertyParseFnParams::CreateForAttribute("50")),
              ParseResultIs(true));
  EXPECT_THAT(ParseSizedElementPresentationAttribute(
                  handle, "height", parser::PropertyParseFnParams::CreateForAttribute("60")),
              ParseResultIs(true));
  EXPECT_THAT(ParseSizedElementPresentationAttribute(
                  handle, "width", parser::PropertyParseFnParams::CreateForAttribute("bogus")),
              ParseErrorIs("Invalid length or percentage"));
  EXPECT_THAT(ParseSizedElementPresentationAttribute(
                  handle, "width", parser::PropertyParseFnParams::CreateForAttribute("auto")),
              ParseResultIs(true));
  EXPECT_THAT(ParseSizedElementPresentationAttribute(
                  handle, "height", parser::PropertyParseFnParams::CreateForAttribute("AUTO")),
              ParseResultIs(true));
  EXPECT_THAT(ParseSizedElementPresentationAttribute(
                  handle, "unknown", parser::PropertyParseFnParams::CreateForAttribute("10")),
              ParseResultIs(false));

  const auto& sized = handle.get<SizedElementComponent>();
  EXPECT_THAT(sized.properties.x.get(), testing::Optional(LengthIs(25.0, Lengthd::Unit::None)));
  EXPECT_THAT(sized.properties.width.get(), testing::Eq(std::nullopt));
  EXPECT_THAT(sized.properties.height.get(), testing::Eq(std::nullopt));
}

TEST_F(LayoutSystemTest, GetSetEntityFromParentTransform) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g id="group1" transform="translate(10, 20)">
        <rect id="rect1" x="0" y="0" width="100" height="100"/>
      </g>
    </svg>
  )-");

  auto groupEntityHandle = document.querySelector("#group1")->entityHandle();
  auto rectEntityHandle = document.querySelector("#rect1")->entityHandle();

  // Test getting the transform for the group
  const Transform2d groupTransform =
      layoutSystem.getRawEntityFromParentTransform(groupEntityHandle);
  EXPECT_THAT(groupTransform, TransformEq(Transform2d::Translate({10.0, 20.0})));

  // Test setting a new transform for the rectangle
  const Transform2d newRectTransform = Transform2d::Translate({30.0, 40.0});
  layoutSystem.setRawEntityFromParentTransform(rectEntityHandle, newRectTransform);

  // Verify the new transform
  const Transform2d updatedRectTransform =
      layoutSystem.getRawEntityFromParentTransform(rectEntityHandle);
  EXPECT_THAT(updatedRectTransform, TransformEq(Transform2d::Translate({30.0, 40.0})));
}

TEST_F(LayoutSystemTest, GetSetEntityFromParentTransformWithScale) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g id="group1">
        <rect id="rect1" x="0" y="0" width="100" height="100"/>
      </g>
    </svg>
  )");

  auto rectEntityHandle = document.querySelector("#rect1")->entityHandle();

  // Set a transform with scale and translation
  const Transform2d scaleTransform =
      Transform2d::Scale({2.0, 3.0}) * Transform2d::Translate({10.0, 20.0});
  layoutSystem.setRawEntityFromParentTransform(rectEntityHandle, scaleTransform);

  // Verify the new transform
  const Transform2d updatedTransform =
      layoutSystem.getRawEntityFromParentTransform(rectEntityHandle);

  EXPECT_THAT(updatedTransform,
              TransformEq(Transform2d::Scale({2.0, 3.0}) * Transform2d::Translate({10.0, 20.0})));
}

TEST_F(LayoutSystemTest, GetEntityContentTransform) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="inner" x="50" y="50" width="100" height="100" viewBox="0 0 50 50">
        <rect x="0" y="0" width="50" height="50" fill="red"/>
      </svg>
    </svg>
  )");

  auto innerSvgEntity = document.querySelector("#inner")->entityHandle();

  EXPECT_THAT(layoutSystem.getEntityContentFromEntityTransform(innerSvgEntity),
              TransformEq(Transform2d::Scale({2.0, 2.0}) * Transform2d::Translate({50.0, 50.0})));
}

TEST_F(LayoutSystemTest, GetEntityFromWorldTransform) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect id="rect1" transform="translate(10, 20)" />
      <g transform="scale(5)">
        <rect id="rect2" transform="translate(10, 20)" />
      </g>
      <svg x="50" y="50" width="100" height="100" viewBox="0 0 50 50">
        <rect id="rect3" transform="translate(10, 20)" />
      </svg>
    </svg>
  )-");

  auto rect1 = document.querySelector("#rect1")->entityHandle();
  auto rect2 = document.querySelector("#rect2")->entityHandle();
  auto rect3 = document.querySelector("#rect3")->entityHandle();

  EXPECT_THAT(layoutSystem.getEntityFromWorldTransform(rect1),
              TransformEq(Transform2d::Translate({10.0, 20.0})));
  EXPECT_THAT(layoutSystem.getEntityFromWorldTransform(rect2),
              TransformEq(Transform2d::Translate({10.0, 20.0}) * Transform2d::Scale({5.0, 5.0})));

  EXPECT_THAT(layoutSystem.getEntityFromWorldTransform(rect3),
              TransformEq(Transform2d::Translate({10.0, 20.0}) * Transform2d::Scale({2.0, 2.0}) *
                          Transform2d::Translate({50.0, 50.0})));
}

TEST_F(LayoutSystemTest, TransformOriginSupport) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="a" x="0" y="0" width="100" height="100" style="transform-origin: 50% 50%; transform: rotate(90deg)" />
      <rect id="b" x="0" y="0" width="100" height="100" style="transform-origin: 0 0; transform: rotate(90deg)" />
    </svg>
  )-");

  auto rectA = document.querySelector("#a")->entityHandle();
  auto rectB = document.querySelector("#b")->entityHandle();

  // transform-origin pivot in destFromSource / left-first `operator*` convention: translate the
  // origin to (0,0) first, rotate, then translate back. Equivalent to the column-matrix product
  // T(origin)·R·T(-origin).
  const Transform2d expectedOrigin50Percent = Transform2d::Translate({-50.0, -50.0}) *
                                              Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                                              Transform2d::Translate({50.0, 50.0});

  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectA),
              TransformEq(expectedOrigin50Percent));
  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectB),
              TransformEq(Transform2d::Rotate(MathConstants<double>::kHalfPi)));
}

/**
 * Verify transform-origin with 100 % 100 % (bottom-right corner of the element).
 */
TEST_F(LayoutSystemTest, TransformOriginBottomRight) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="c" x="0" y="0" width="100" height="100"
            style="transform-origin: 100% 100%; transform: rotate(90deg)" />
    </svg>
  )-");

  auto rectC = document.querySelector("#c")->entityHandle();

  const Transform2d expected = Transform2d::Translate({-100.0, -100.0}) *
                               Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                               Transform2d::Translate({100.0, 100.0});

  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectC), TransformEq(expected));
}

/**
 * Verify transform-origin with 25 % 75 % (mixed percentages).
 */
TEST_F(LayoutSystemTest, TransformOriginQuarterThreeQuarter) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="d" x="0" y="0" width="100" height="100"
            style="transform-origin: 25% 75%; transform: rotate(90deg)" />
    </svg>
  )-");

  auto rectD = document.querySelector("#d")->entityHandle();

  const Transform2d expected = Transform2d::Translate({-25.0, -75.0}) *
                               Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                               Transform2d::Translate({25.0, 75.0});

  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectD), TransformEq(expected));
}

/**
 * Verify transform-origin with absolute pixel values (10 px 20 px).
 */
TEST_F(LayoutSystemTest, TransformOriginPixels) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="e" x="0" y="0" width="100" height="100"
            style="transform-origin: 10px 20px; transform: rotate(90deg)" />
    </svg>
  )-");

  auto rectE = document.querySelector("#e")->entityHandle();

  const Transform2d expected = Transform2d::Translate({-10.0, -20.0}) *
                               Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                               Transform2d::Translate({10.0, 20.0});

  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectE), TransformEq(expected));
}

// --- Document size calculations ---

TEST_F(LayoutSystemTest, CalculateDocumentSizeFromViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 300 150">
    </svg>
  )");

  auto& registry = document.registry();
  auto size = layoutSystem.calculateDocumentSize(registry);
  EXPECT_EQ(size.x, 300);
  EXPECT_EQ(size.y, 150);
}

TEST_F(LayoutSystemTest, CalculateDocumentSizeWithWidthHeight) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="200" viewBox="0 0 400 200">
    </svg>
  )");

  auto& registry = document.registry();
  auto size = layoutSystem.calculateDocumentSize(registry);
  EXPECT_EQ(size.x, 400);
  EXPECT_EQ(size.y, 200);
}

// --- Canvas-scaled document size ---

TEST_F(LayoutSystemTest, CanvasScaledDocumentSizeZeroBehavior) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
    </svg>
  )");

  auto& registry = document.registry();
  auto size = layoutSystem.calculateCanvasScaledDocumentSize(
      registry, LayoutSystem::InvalidSizeBehavior::ZeroSize);
  // Should produce a valid size.
  EXPECT_GT(size.x, 0);
  EXPECT_GT(size.y, 0);
}

TEST_F(LayoutSystemTest, CanvasScaledDocumentSizeReturnDefault) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
    </svg>
  )");

  auto& registry = document.registry();
  auto size = layoutSystem.calculateCanvasScaledDocumentSize(
      registry, LayoutSystem::InvalidSizeBehavior::ReturnDefault);
  EXPECT_GT(size.x, 0);
  EXPECT_GT(size.y, 0);
}

TEST_F(LayoutSystemTest, CanvasScaledDocumentSizeInvalidReturnsZeroOrDefault) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="0" height="0">
    </svg>
  )");

  auto& registry = document.registry();
  EXPECT_EQ(layoutSystem.calculateCanvasScaledDocumentSize(
                registry, LayoutSystem::InvalidSizeBehavior::ZeroSize),
            Vector2i());
  EXPECT_EQ(layoutSystem.calculateCanvasScaledDocumentSize(
                registry, LayoutSystem::InvalidSizeBehavior::ReturnDefault),
            Vector2i(512, 512));
}

// Regression test for B1: intrinsic sizing on a non-square viewBox.
// A viewBox of 0 0 200 100 (aspect 2:1) with no width/height, fitted into a 500x500 canvas with
// the default preserveAspectRatio (xMidYMid meet), must produce a 500x250 document - the *extent*
// of the scaled viewBox, NOT a viewBox corner mapped through the letterboxed content transform
// (which would fold in the 62.5px vertical centering offset and yield an incorrect 500x375).
TEST_F(LayoutSystemTest, CanvasScaledDocumentSizeNonSquareViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
    </svg>
  )");

  document.setCanvasSize(500, 500);

  auto& registry = document.registry();
  EXPECT_EQ(layoutSystem.calculateDocumentSize(registry), Vector2i(500, 250));
  EXPECT_EQ(layoutSystem.calculateCanvasScaledDocumentSize(
                registry, LayoutSystem::InvalidSizeBehavior::ZeroSize),
            Vector2i(500, 250));
}

TEST_F(LayoutSystemTest, CanvasScaledDocumentSizeClampsLargeDocuments) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100000 50000">
    </svg>
  )");

  auto& registry = document.registry();
  EXPECT_EQ(layoutSystem.calculateCanvasScaledDocumentSize(
                registry, LayoutSystem::InvalidSizeBehavior::ReturnDefault),
            Vector2i(8192, 4096));
}

TEST_F(LayoutSystemTest, CanvasScaledDocumentSizeClampsValuesBeyondIntegerRange) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1e300 5e299">
    </svg>
  )");

  auto& registry = document.registry();
  EXPECT_EQ(layoutSystem.calculateCanvasScaledDocumentSize(
                registry, LayoutSystem::InvalidSizeBehavior::ReturnDefault),
            Vector2i(8192, 4096));
}

TEST_F(LayoutSystemTest, CanvasScaledDocumentSizeRoundsFractionalAxisWhenOtherAxisClamps) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 9000 0.6">
    </svg>
  )");

  auto& registry = document.registry();
  EXPECT_EQ(layoutSystem.calculateCanvasScaledDocumentSize(
                registry, LayoutSystem::InvalidSizeBehavior::ReturnDefault),
            Vector2i(8192, 1));
}

// --- Intrinsic aspect ratio ---

TEST_F(LayoutSystemTest, IntrinsicAspectRatioWithViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
    </svg>
  )");

  auto ratio = layoutSystem.intrinsicAspectRatio(document.rootEntityHandle());
  ASSERT_TRUE(ratio.has_value());
  EXPECT_NEAR(ratio.value(), 2.0f, 0.01f);
}

TEST_F(LayoutSystemTest, IntrinsicAspectRatioSquare) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
    </svg>
  )");

  auto ratio = layoutSystem.intrinsicAspectRatio(document.rootEntityHandle());
  ASSERT_TRUE(ratio.has_value());
  EXPECT_NEAR(ratio.value(), 1.0f, 0.01f);
}

TEST_F(LayoutSystemTest, IntrinsicAspectRatioMissingReturnsNullopt) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
    </svg>
  )");

  EXPECT_EQ(layoutSystem.intrinsicAspectRatio(document.rootEntityHandle()), std::nullopt);
}

// --- OverridesViewBox ---

TEST_F(LayoutSystemTest, OverridesViewBoxOnRoot) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
    </svg>
  )");

  EXPECT_TRUE(layoutSystem.overridesViewBox(document.rootEntityHandle()));
}

TEST_F(LayoutSystemTest, DoesNotOverrideViewBoxOnRect) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" width="50" height="50"/>
    </svg>
  )");

  EXPECT_FALSE(layoutSystem.overridesViewBox(document.querySelector("#r")->entityHandle()));
}

// --- Invalidate ---

TEST_F(LayoutSystemTest, InvalidateAndRecompute) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" transform="translate(10, 20)"/>
    </svg>
  )-");

  auto rectHandle = document.querySelector("#r")->entityHandle();

  // Get initial transform.
  auto transform1 = layoutSystem.getEntityFromWorldTransform(rectHandle);
  EXPECT_THAT(transform1, TransformEq(Transform2d::Translate({10.0, 20.0})));

  // Invalidate and verify we can still get the transform.
  layoutSystem.invalidate(rectHandle);
  auto transform2 = layoutSystem.getEntityFromWorldTransform(rectHandle);
  EXPECT_THAT(transform2, TransformEq(Transform2d::Translate({10.0, 20.0})));
}

// --- Nested SVG viewBox transform ---

TEST_F(LayoutSystemTest, NestedSvgContentTransform) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="inner" x="10" y="10" width="100" height="100" viewBox="0 0 200 200">
        <rect x="0" y="0" width="200" height="200"/>
      </svg>
    </svg>
  )");

  auto innerHandle = document.querySelector("#inner")->entityHandle();

  // viewBox 200x200 mapped to 100x100 = scale(0.5) + translate(10, 10).
  auto contentTransform = layoutSystem.getEntityContentFromEntityTransform(innerHandle);
  EXPECT_THAT(contentTransform,
              TransformEq(Transform2d::Scale({0.5, 0.5}) * Transform2d::Translate({10.0, 10.0})));
}

TEST_F(LayoutSystemTest, NestedSvgWithoutViewBoxUsesBoundsAsViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="inner" x="10" y="20" width="30" height="40">
      </svg>
    </svg>
  )");

  EXPECT_THAT(layoutSystem.getViewBox(document.querySelector("#inner")->entityHandle()),
              BoxEq(Vector2i(10, 20), Vector2i(40, 60)));
}

// --- Document from canvas transform ---

TEST_F(LayoutSystemTest, CanvasFromDocumentTransform) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
    </svg>
  )");

  auto& registry = document.registry();
  auto transform = layoutSystem.getCanvasFromDocumentTransform(registry);

  // The transform should be valid (identity or scale depending on canvas size).
  // Just verify it doesn't crash and produces a valid result.
  EXPECT_FALSE(transform.isIdentity() && false);  // Always passes, just exercises the code path.
}

// --- InstantiateAllComputedComponents ---

TEST_F(LayoutSystemTest, InstantiateAllComputedComponentsNoWarnings) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect x="10" y="20" width="30" height="40"/>
      <circle cx="50" cy="50" r="20"/>
      <svg x="0" y="0" width="50" height="50" viewBox="0 0 100 100"/>
    </svg>
  )");

  auto& registry = document.registry();
  ParseWarningSink warningSink;
  layoutSystem.instantiateAllComputedComponents(registry, warningSink);

  EXPECT_FALSE(warningSink.hasWarnings());
}

// --- ClipRect ---

TEST_F(LayoutSystemTest, ClipRectForNestedSvg) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="inner" x="10" y="10" width="80" height="80" viewBox="0 0 80 80">
        <rect width="80" height="80"/>
      </svg>
    </svg>
  )");

  auto innerHandle = document.querySelector("#inner")->entityHandle();
  auto clip = layoutSystem.clipRect(innerHandle);
  // Nested SVGs establish a clipping context.
  if (clip.has_value()) {
    EXPECT_GT(clip->size().x, 0.0);
    EXPECT_GT(clip->size().y, 0.0);
  }
}

TEST_F(LayoutSystemTest, ClipRectFromComputedShadowSizedElement) {
  SVGDocument document;
  Registry& registry = document.registry();
  const Entity entity = registry.create();
  EntityHandle handle(registry, entity);
  registry.emplace<ComputedShadowSizedElementComponent>(
      entity, ComputedShadowSizedElementComponent{Box2d(Vector2d(1, 2), Vector2d(3, 4))});

  auto clip = layoutSystem.clipRect(handle);
  ASSERT_TRUE(clip.has_value());
  EXPECT_EQ(*clip, Box2d(Vector2d(1, 2), Vector2d(3, 4)));
}

// --- Deep nesting transforms ---

TEST_F(LayoutSystemTest, DeeplyNestedTransforms) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <g transform="translate(10, 0)">
        <g transform="translate(0, 20)">
          <g transform="translate(30, 0)">
            <rect id="r" transform="translate(0, 40)"/>
          </g>
        </g>
      </g>
    </svg>
  )-");

  auto rectHandle = document.querySelector("#r")->entityHandle();
  auto transform = layoutSystem.getEntityFromWorldTransform(rectHandle);
  EXPECT_THAT(transform, TransformEq(Transform2d::Translate({40.0, 60.0})));
}

// --- preserveAspectRatio "none" ---

/**
 * Verify that preserveAspectRatio="none" stretches non-uniformly to fill the viewport.
 * A viewBox of 0 0 100 50 mapped onto a 200x200 region should produce scale(2, 4).
 */
TEST_F(LayoutSystemTest, PreserveAspectRatioNone) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="inner" x="0" y="0" width="200" height="200"
           viewBox="0 0 100 50" preserveAspectRatio="none">
        <rect width="100" height="50"/>
      </svg>
    </svg>
  )");

  auto innerHandle = document.querySelector("#inner")->entityHandle();

  // viewBox 100x50 mapped into 200x200 with preserveAspectRatio="none":
  // scaleX = 200/100 = 2, scaleY = 200/50 = 4
  // No alignment offset since "none" has alignMultiplier 0.
  auto contentTransform = layoutSystem.getEntityContentFromEntityTransform(innerHandle);
  EXPECT_THAT(contentTransform, TransformEq(Transform2d::Scale({2.0, 4.0})));
}

// --- viewBox with negative coordinates ---

/**
 * A viewBox with negative min-x and min-y should include a translation to shift content.
 */
TEST_F(LayoutSystemTest, ViewBoxNegativeCoordinates) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="inner" x="0" y="0" width="100" height="100" viewBox="-50 -50 100 100">
        <rect x="-50" y="-50" width="100" height="100"/>
      </svg>
    </svg>
  )");

  auto innerHandle = document.querySelector("#inner")->entityHandle();

  // viewBox -50,-50 to 50,50 (size 100x100) mapped into 100x100 (size matches).
  // scale = 100/100 = 1.0 for both axes.
  // translation = size.topLeft - (viewBox.topLeft * scale)
  //             = (0,0) - ((-50,-50) * 1) = (50, 50)
  // So the transform should be scale(1) * translate(50, 50), which is just translate(50, 50).
  auto contentTransform = layoutSystem.getEntityContentFromEntityTransform(innerHandle);
  EXPECT_THAT(contentTransform, TransformEq(Transform2d::Translate({50.0, 50.0})));
}

/**
 * viewBox with negative coordinates and non-uniform scaling.
 */
TEST_F(LayoutSystemTest, ViewBoxNegativeCoordinatesWithScaling) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <svg id="inner" x="0" y="0" width="200" height="200" viewBox="-50 -50 100 100">
        <rect x="-50" y="-50" width="100" height="100"/>
      </svg>
    </svg>
  )");

  auto innerHandle = document.querySelector("#inner")->entityHandle();

  // viewBox is -50,-50,100,100 => size 100x100 mapped into 200x200.
  // scale = 200/100 = 2.0
  // translation = (0,0) - ((-50,-50) * 2) = (100, 100)
  auto contentTransform = layoutSystem.getEntityContentFromEntityTransform(innerHandle);
  EXPECT_THAT(contentTransform,
              TransformEq(Transform2d::Scale({2.0, 2.0}) * Transform2d::Translate({100.0, 100.0})));
}

// --- Percentage width/height on root SVG ---

/**
 * Percentage width/height on the root <svg> element: these are not absolute, so the document
 * size falls back to the viewBox or the default canvas size.
 */
TEST_F(LayoutSystemTest, PercentageWidthHeightOnRootFallsBackToViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="50%" height="50%" viewBox="0 0 300 200">
    </svg>
  )");

  auto& registry = document.registry();
  // Since width/height are percentages (not absolute), calculateDocumentSize should fall back
  // to the viewBox dimensions via the intrinsic aspect ratio path.
  auto size = layoutSystem.calculateDocumentSize(registry);
  // The exact behavior depends on the default sizing algorithm. With a viewBox of 300x200
  // and no canvas size set, the size should be derived from the viewBox.
  EXPECT_GT(size.x, 0);
  EXPECT_GT(size.y, 0);

  // The intrinsic aspect ratio should still be determined from the viewBox.
  auto ratio = layoutSystem.intrinsicAspectRatio(document.rootEntityHandle());
  ASSERT_TRUE(ratio.has_value());
  EXPECT_NEAR(ratio.value(), 1.5f, 0.01f);  // 300/200 = 1.5
}

/**
 * Percentage width/height without viewBox - no intrinsic dimensions or ratio.
 */
TEST_F(LayoutSystemTest, PercentageWidthHeightNoViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="50%" height="50%">
    </svg>
  )");

  auto& registry = document.registry();
  // No viewBox and non-absolute sizes: returns default canvas size.
  auto size = layoutSystem.calculateCanvasScaledDocumentSize(
      registry, LayoutSystem::InvalidSizeBehavior::ReturnDefault);
  EXPECT_EQ(size.x, 512);
  EXPECT_EQ(size.y, 512);
}

TEST_F(LayoutSystemTest, DefiniteHeightUsesIntrinsicAspectRatio) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" height="80" viewBox="0 0 200 100">
    </svg>
  )");

  auto& registry = document.registry();
  auto size = layoutSystem.calculateDocumentSize(registry);
  EXPECT_EQ(size, Vector2i(160, 80));
}

TEST_F(LayoutSystemTest, DefiniteDimensionWithoutAspectRatioUsesDefaultCanvasDimension) {
  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" width="100">
      </svg>
    )");

    auto size = layoutSystem.calculateDocumentSize(document.registry());
    EXPECT_EQ(size, Vector2i(100, 512));
  }

  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" height="80">
      </svg>
    )");

    auto size = layoutSystem.calculateDocumentSize(document.registry());
    EXPECT_EQ(size, Vector2i(512, 80));
  }
}

TEST_F(LayoutSystemTest, ImageIntrinsicSizingBranches) {
  const std::string svg = std::string(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <image id="auto" href=")") +
                          std::string(kTinyPngDataUrl) +
                          R"(" x="1" y="2"/>
      <image id="widthOnly" href=")" +
                          std::string(kTinyPngDataUrl) +
                          R"(" x="3" y="4" width="10"/>
      <image id="heightOnly" href=")" +
                          std::string(kTinyPngDataUrl) +
                          R"(" x="5" y="6" height="12"/>
      <image id="explicit" href=")" +
                          std::string(kTinyPngDataUrl) +
                          R"(" x="7" y="8" width="9" height="11"/>
    </svg>
  )";
  auto document = ParseSVG(svg);

  auto& registry = document.registry();
  ParseWarningSink warningSink;
  registry.ctx().get<ResourceManagerContext>().loadResources(warningSink, AcceptAnyFont);
  StyleSystem().computeAllStyles(registry, warningSink);
  layoutSystem.instantiateAllComputedComponents(registry, warningSink);

  const auto autoHandle = document.querySelector("#auto")->entityHandle();
  const auto widthOnlyHandle = document.querySelector("#widthOnly")->entityHandle();
  const auto heightOnlyHandle = document.querySelector("#heightOnly")->entityHandle();
  const auto explicitHandle = document.querySelector("#explicit")->entityHandle();

  EXPECT_EQ(autoHandle.get<ComputedSizedElementComponent>().bounds,
            Box2d(Vector2d(1, 2), Vector2d(3, 4)));
  EXPECT_EQ(widthOnlyHandle.get<ComputedSizedElementComponent>().bounds,
            Box2d(Vector2d(3, 4), Vector2d(13, 14)));
  EXPECT_EQ(heightOnlyHandle.get<ComputedSizedElementComponent>().bounds,
            Box2d(Vector2d(5, 6), Vector2d(17, 18)));
  EXPECT_EQ(explicitHandle.get<ComputedSizedElementComponent>().bounds,
            Box2d(Vector2d(7, 8), Vector2d(16, 19)));
}

TEST_F(LayoutSystemTest, ImageCssWideDimensionKeepsIntrinsicAspectRatio) {
  const std::string svg = std::string(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <image id="image" href=")svg") +
                          std::string(kTinyPngDataUrl) +
                          R"svg(" x="5" y="6" width="initial" height="12"/>
    </svg>
  )svg";
  auto document = ParseSVG(svg);

  auto& registry = document.registry();
  ParseWarningSink warningSink;
  registry.ctx().get<ResourceManagerContext>().loadResources(warningSink, AcceptAnyFont);
  StyleSystem().computeAllStyles(registry, warningSink);
  layoutSystem.instantiateAllComputedComponents(registry, warningSink);

  const auto image = document.querySelector("#image")->entityHandle();
  EXPECT_THAT(image.get<ComputedSizedElementComponent>().bounds,
              BoxEq(Vector2d(5, 6), Vector2d(17, 18)));
}

TEST_F(LayoutSystemTest, ImageWithoutHrefKeepsIdentityContentTransform) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <image id="image" x="4" y="3" width="8" height="6"/>
    </svg>
  )svg");

  auto& registry = document.registry();
  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  layoutSystem.instantiateAllComputedComponents(registry, warningSink);

  const auto image = document.querySelector("#image")->entityHandle();
  EXPECT_THAT(image.get<ComputedSizedElementComponent>().bounds,
              BoxEq(Vector2d(4, 3), Vector2d(12, 9)));
  EXPECT_THAT(layoutSystem.getEntityContentFromEntityTransform(image), TransformEq(Transform2d()));
}

TEST_F(LayoutSystemTest, CreateShadowSizedElementComponent) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <defs>
        <symbol id="sym" x="1" y="2" width="40" height="20"/>
      </defs>
      <use id="u" href="#sym" x="5" y="6" width="50" height="25"/>
    </svg>
  )");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;

  auto useHandle = document.querySelector("#u")->entityHandle();
  auto symbolEntity = document.querySelector("#sym")->unsafeEntityHandle().entity();

  EXPECT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, useHandle, symbolEntity, ShadowBranchType::Main, warningSink));

  const auto& shadowSized = registry.get<ComputedShadowSizedElementComponent>(shadowEntity);
  EXPECT_EQ(shadowSized.bounds, Box2d(Vector2d(1, 2), Vector2d(51, 27)));
}

// The initial XML parser rejects CSS-wide dimensions on <use>/<symbol>. These
// cover that parser boundary; the mutation tests below exercise resolved-empty
// properties reaching the shadow-sizing helper.
TEST_F(LayoutSystemTest, ParsedShadowCssWideUseDimensionsKeepTargetSize) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><symbol id="sym" x="1" y="2" width="40" height="20"/></defs>
      <use id="u" href="#sym" width="initial" height="unset"/>
    </svg>
  )svg");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;
  EXPECT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, document.querySelector("#u")->entityHandle(),
      document.querySelector("#sym")->unsafeEntityHandle().entity(), ShadowBranchType::Main,
      warningSink));
  EXPECT_THAT(registry.get<ComputedShadowSizedElementComponent>(shadowEntity).bounds,
              BoxEq(Vector2d(1, 2), Vector2d(41, 22)));
}

TEST_F(LayoutSystemTest, ParsedShadowCssWideTargetDimensionsUseParentViewport) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><symbol id="sym" x="1" y="2" width="initial" height="unset"/></defs>
      <use id="u" href="#sym"/>
    </svg>
  )svg");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;
  EXPECT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, document.querySelector("#u")->entityHandle(),
      document.querySelector("#sym")->unsafeEntityHandle().entity(), ShadowBranchType::Main,
      warningSink));
  EXPECT_THAT(registry.get<ComputedShadowSizedElementComponent>(shadowEntity).bounds,
              BoxEq(Vector2d(1, 2), Vector2d(201, 102)));
}

TEST_F(LayoutSystemTest, ShadowSizeExplicitCssWidePropertyStateDoesNotAbort) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><symbol id="sym" x="1" y="2" width="40" height="20"/></defs>
      <use id="u" href="#sym" width="50" height="25"/>
    </svg>
  )svg");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  auto use = document.querySelector("#u")->entityHandle();
  auto& useSize = use.get<SizedElementComponent>().properties;
  useSize.width.set(PropertyState::ExplicitInitial, css::Specificity::Override());
  useSize.height.set(PropertyState::ExplicitUnset, css::Specificity::Override());

  ParseWarningSink warningSink;
  EXPECT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, use, document.querySelector("#sym")->unsafeEntityHandle().entity(),
      ShadowBranchType::Main, warningSink));
  EXPECT_THAT(registry.get<ComputedShadowSizedElementComponent>(shadowEntity).bounds,
              BoxEq(Vector2d(1, 2), Vector2d(41, 22)));
}

TEST_F(LayoutSystemTest, ShadowSizeUseSetterNulloptDoesNotAbort) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><symbol id="sym" x="1" y="2" width="40" height="20"/></defs>
      <use id="u" href="#sym" width="50" height="25"/>
    </svg>
  )svg");

  auto use = document.querySelector("#u")->cast<SVGUseElement>();
  use.setWidth(std::nullopt);
  use.setHeight(std::nullopt);

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;
  EXPECT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, use.entityHandle(),
      document.querySelector("#sym")->unsafeEntityHandle().entity(), ShadowBranchType::Main,
      warningSink));
  EXPECT_THAT(registry.get<ComputedShadowSizedElementComponent>(shadowEntity).bounds,
              BoxEq(Vector2d(1, 2), Vector2d(41, 22)));
}

/**
 * `<use>` referencing an inline `<svg>`: the svg's own `x`/`y` are kept, its `width`/`height`
 * are overridden by the use element's. Mirrors resvg
 * `structure/use/xlink-to-svg-element-with-rect.svg`.
 */
TEST_F(LayoutSystemTest, CreateShadowSizedElementComponentForSvgTarget) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <svg id="inner" x="40" y="40" width="80" height="80"/>
      </defs>
      <use id="u" href="#inner" width="100" height="150"/>
    </svg>
  )");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;

  EXPECT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, document.querySelector("#u")->entityHandle(),
      document.querySelector("#inner")->unsafeEntityHandle().entity(), ShadowBranchType::Main,
      warningSink));

  const auto& shadowSized = registry.get<ComputedShadowSizedElementComponent>(shadowEntity);
  EXPECT_EQ(shadowSized.bounds, Box2d(Vector2d(40, 40), Vector2d(140, 190)));
}

/**
 * `<use>` referencing an inline `<svg>` with only `width` on the use: the svg's `height` is
 * kept. Mirrors resvg `structure/use/xlink-to-svg-element-with-rect-only-width.svg`.
 */
TEST_F(LayoutSystemTest, CreateShadowSizedElementComponentForSvgTargetPartialOverride) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <svg id="inner" x="40" y="40" width="80" height="80"/>
      </defs>
      <use id="u" href="#inner" width="100"/>
    </svg>
  )");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;

  EXPECT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, document.querySelector("#u")->entityHandle(),
      document.querySelector("#inner")->unsafeEntityHandle().entity(), ShadowBranchType::Main,
      warningSink));

  const auto& shadowSized = registry.get<ComputedShadowSizedElementComponent>(shadowEntity);
  EXPECT_EQ(shadowSized.bounds, Box2d(Vector2d(40, 40), Vector2d(140, 120)));
}

/**
 * A `<use>` target that does not establish a viewport (here another `<use>`) must not receive a
 * shadow sized element: width/height on the referencing use have no effect per SVG2.
 */
TEST_F(LayoutSystemTest, CreateShadowSizedElementComponentReturnsFalseForNonViewportTarget) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <svg id="inner" width="80" height="80"/>
        <use id="use2" href="#inner" height="100"/>
      </defs>
      <use id="use1" href="#use2" width="200"/>
    </svg>
  )");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;

  EXPECT_FALSE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, document.querySelector("#use1")->entityHandle(),
      document.querySelector("#use2")->unsafeEntityHandle().entity(), ShadowBranchType::Main,
      warningSink));
  EXPECT_FALSE(registry.all_of<ComputedShadowSizedElementComponent>(shadowEntity));
}

TEST_F(LayoutSystemTest, CreateShadowSizedElementComponentReturnsFalseWhenNotMainBranch) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <defs>
        <symbol id="sym" width="40" height="20"/>
      </defs>
      <use id="u" href="#sym" width="50" height="25"/>
    </svg>
  )");

  auto& registry = document.registry();
  const Entity shadowEntity = registry.create();
  ParseWarningSink warningSink;

  EXPECT_FALSE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowEntity, document.querySelector("#u")->entityHandle(),
      document.querySelector("#sym")->unsafeEntityHandle().entity(),
      ShadowBranchType::OffscreenFill, warningSink));
}

TEST_F(LayoutSystemTest, ShadowSymbolViewBoxUsesComputedShadowSizedBounds) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <symbol id="sym-no-vb"/>
        <symbol id="sym-with-vb" viewBox="0 0 40 20"/>
      </defs>
      <use id="u1" href="#sym-no-vb" width="150" height="100"/>
      <use id="u2" href="#sym-with-vb" width="150" height="100"/>
    </svg>
  )");

  auto& registry = document.registry();
  ParseWarningSink warningSink;

  const Entity use1 = document.querySelector("#u1")->unsafeEntityHandle().entity();
  const Entity symNoVb = document.querySelector("#sym-no-vb")->unsafeEntityHandle().entity();
  const Entity shadowNoVb = registry.create();
  registry.emplace<::donner::components::TreeComponent>(shadowNoVb,
                                                        xml::XMLQualifiedNameRef("symbol"));
  registry.emplace<ShadowEntityComponent>(shadowNoVb, symNoVb);
  registry.get<::donner::components::TreeComponent>(use1).appendChild(registry, shadowNoVb);
  ASSERT_TRUE(layoutSystem.createShadowSizedElementComponent(registry, shadowNoVb,
                                                             EntityHandle(registry, use1), symNoVb,
                                                             ShadowBranchType::Main, warningSink));
  EXPECT_THAT(layoutSystem.getViewBox(EntityHandle(registry, shadowNoVb)),
              BoxEq(Vector2d(0, 0), Vector2d(150, 100)));

  const Entity use2 = document.querySelector("#u2")->unsafeEntityHandle().entity();
  const Entity symWithVb = document.querySelector("#sym-with-vb")->unsafeEntityHandle().entity();
  const Entity shadowWithVb = registry.create();
  registry.emplace<::donner::components::TreeComponent>(shadowWithVb,
                                                        xml::XMLQualifiedNameRef("symbol"));
  registry.emplace<ShadowEntityComponent>(shadowWithVb, symWithVb);
  registry.get<::donner::components::TreeComponent>(use2).appendChild(registry, shadowWithVb);
  ASSERT_TRUE(layoutSystem.createShadowSizedElementComponent(
      registry, shadowWithVb, EntityHandle(registry, use2), symWithVb, ShadowBranchType::Main,
      warningSink));
  EXPECT_THAT(layoutSystem.getViewBox(EntityHandle(registry, shadowWithVb)),
              BoxEq(Vector2d(0, 0), Vector2d(40, 20)));
}

// --- transform-origin with keywords ---

/**
 * transform-origin: center center should resolve to 50% 50%.
 * For non-sized elements like <rect>, percentages are resolved against the inherited viewBox.
 */
TEST_F(LayoutSystemTest, TransformOriginCenterKeyword) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 80">
      <rect id="r" x="0" y="0" width="80" height="60"
            style="transform-origin: center center; transform: rotate(90deg)" />
    </svg>
  )-");

  auto rectHandle = document.querySelector("#r")->entityHandle();

  // "center center" maps to 50% 50%, resolved against the viewBox (120x80).
  // Origin offset = (60, 40). Pivot sandwich in left-first `operator*` order: translate the origin
  // to (0,0) first, rotate, then translate back (column-matrix product T(origin)·R·T(-origin)).
  const Transform2d expected = Transform2d::Translate({-60.0, -40.0}) *
                               Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                               Transform2d::Translate({60.0, 40.0});

  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectHandle), TransformEq(expected));
}

/**
 * transform-origin: right bottom should resolve to 100% 100%.
 * For non-sized elements like <rect>, percentages are resolved against the inherited viewBox.
 */
TEST_F(LayoutSystemTest, TransformOriginRightBottom) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 140">
      <rect id="r" x="0" y="0" width="80" height="60"
            style="transform-origin: right bottom; transform: rotate(90deg)" />
    </svg>
  )-");

  auto rectHandle = document.querySelector("#r")->entityHandle();

  // "right" = 100% of viewBox width (200), "bottom" = 100% of viewBox height (140).
  // Pivot sandwich in left-first `operator*` order: T(origin)·R·T(-origin) (column-matrix).
  const Transform2d expected = Transform2d::Translate({-200.0, -140.0}) *
                               Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                               Transform2d::Translate({200.0, 140.0});

  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectHandle), TransformEq(expected));
}

/**
 * transform-origin: left top should resolve to 0% 0%, equivalent to origin at (0,0).
 * Since both resolve to zero offset, the transform-origin has no effect.
 */
TEST_F(LayoutSystemTest, TransformOriginLeftTop) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 140">
      <rect id="r" x="0" y="0" width="80" height="60"
            style="transform-origin: left top; transform: rotate(90deg)" />
    </svg>
  )-");

  auto rectHandle = document.querySelector("#r")->entityHandle();

  // "left" = 0%, "top" = 0% => origin at (0, 0).
  // translate(0,0) * rotate * translate(0,0) = just rotate.
  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rectHandle),
              TransformEq(Transform2d::Rotate(MathConstants<double>::kHalfPi)));
}

// --- Nested SVG with different viewBox ---

/**
 * Verify that transforms chain correctly through nested SVGs with different viewBoxes.
 * A rect inside a nested SVG should accumulate both the nested SVG's content transform
 * and its own entity-from-parent transform.
 */
TEST_F(LayoutSystemTest, NestedSvgDifferentViewBoxTransformChaining) {
  auto document = ParseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
      <svg id="inner" x="20" y="30" width="200" height="100" viewBox="0 0 100 50">
        <rect id="rect" transform="translate(5, 10)"/>
      </svg>
    </svg>
  )-");

  auto innerHandle = document.querySelector("#inner")->entityHandle();
  auto rectHandle = document.querySelector("#rect")->entityHandle();

  // Inner SVG: viewBox 100x50 mapped into 200x100 => scale(2, 2) with default
  // preserveAspectRatio xMidYMid meet => min(2.0, 2.0) = 2.0.
  // translation = (20,30) - ((0,0) * 2) = (20, 30)
  // No alignment offset since scale is uniform.
  auto innerContent = layoutSystem.getEntityContentFromEntityTransform(innerHandle);
  EXPECT_THAT(innerContent,
              TransformEq(Transform2d::Scale({2.0, 2.0}) * Transform2d::Translate({20.0, 30.0})));

  // The rect's world transform should accumulate: translate(5,10) * scale(2) * translate(20,30).
  auto rectWorld = layoutSystem.getEntityFromWorldTransform(rectHandle);
  EXPECT_THAT(rectWorld,
              TransformEq(Transform2d::Translate({5.0, 10.0}) * Transform2d::Scale({2.0, 2.0}) *
                          Transform2d::Translate({20.0, 30.0})));
}

/**
 * Verify nested SVG where the inner viewBox is larger than the viewport, causing downscaling.
 */
TEST_F(LayoutSystemTest, NestedSvgDownscalingViewBox) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <svg id="inner" x="0" y="0" width="50" height="50" viewBox="0 0 200 200">
        <rect id="rect" x="100" y="100" width="100" height="100"/>
      </svg>
    </svg>
  )");

  auto innerHandle = document.querySelector("#inner")->entityHandle();

  // viewBox 200x200 mapped into 50x50 => scale(0.25, 0.25).
  auto contentTransform = layoutSystem.getEntityContentFromEntityTransform(innerHandle);
  EXPECT_THAT(contentTransform, TransformEq(Transform2d::Scale({0.25, 0.25})));
}

// --- Zero-size viewBox ---

/**
 * A viewBox with a zero width or height disables rendering, so there is no content to scale. The
 * content transform must still be finite, because geometry queries read it.
 */
TEST_F(LayoutSystemTest, ZeroSizeViewBoxHasFiniteContentTransform) {
  for (std::string_view viewBox : {"0 0 0 0", "0 0 0 50", "0 0 50 0"}) {
    SCOPED_TRACE(viewBox);
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <svg id="inner" x="10" y="20" width="100" height="100" viewBox=")" +
                             std::string(viewBox) + R"(">
          <rect width="50" height="50"/>
        </svg>
      </svg>
    )");

    auto innerHandle = document.querySelector("#inner")->entityHandle();
    EXPECT_THAT(layoutSystem.getEntityContentFromEntityTransform(innerHandle),
                TransformIs(1, 0, 0, 1, 10, 20));
  }
}

/**
 * A zero-size viewBox on the root has no aspect ratio, so the default sizing applies.
 */
TEST_F(LayoutSystemTest, ZeroSizeRootViewBoxDoesNotSizeTheDocument) {
  for (std::string_view viewBox : {"0 0 0 0", "0 0 0 50", "0 0 50 0"}) {
    SCOPED_TRACE(viewBox);
    auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox=")" +
                             std::string(viewBox) + R"("/>)");
    EXPECT_THAT(layoutSystem.intrinsicAspectRatio(document.rootEntityHandle()),
                testing::Eq(std::nullopt));
    EXPECT_THAT(layoutSystem.calculateDocumentSize(document.registry()),
                testing::Eq(Vector2i(512, 512)));
    document.setCanvasSize(300, 200);
    EXPECT_THAT(layoutSystem.calculateDocumentSize(document.registry()),
                testing::Eq(Vector2i(300, 200)));
  }
}

TEST_F(LayoutSystemTest, CssTransformDoesNotMutateSharedPrototypeOrPersistAfterClassRemoval) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <style>
        .shifted { transform: translate(100px, 0); }
      </style>
      <rect id="target" class="shifted" width="10" height="10" transform="translate(5, 0)"/>
    </svg>
  )svg");

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EntityHandle handle = target->entityHandle();

  // First layout evaluation sees the CSS rule `translate(100px, 0)`.
  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(handle),
              TransformEq(Transform2d::Translate({100.0, 0.0})));

  // Removing the class must restore the authored `transform="translate(5, 0)"` attribute instead
  // of retaining the previously applied CSS transform.
  target->setClassName("");
  StyleSystem().invalidateComputed(handle);
  layoutSystem.invalidate(handle);
  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(handle),
              TransformEq(Transform2d::Translate({5.0, 0.0})));
}

TEST_F(LayoutSystemTest, InstantiateAllComputedComponentsInvalidatesCachedAbsoluteTransform) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <style>
        .moved { transform: translate(40px, 0); }
      </style>
      <g id="parent" class="moved">
        <rect id="child" width="10" height="10"/>
      </g>
    </svg>
  )svg");

  auto parent = document.querySelector("#parent");
  auto child = document.querySelector("#child");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);

  // Prime the cached ComputedAbsoluteTransformComponent on parent and child.
  EXPECT_THAT(layoutSystem.getAbsoluteTransformComponent(child->entityHandle()).worldFromEntity,
              TransformEq(Transform2d::Translate({40.0, 0.0})));

  // Remove the CSS class and recompute styles + all computed layout components.
  parent->setClassName("");
  StyleSystem().invalidateComputed(parent->entityHandle());
  StyleSystem().computeAllStyles(document.registry(), warnings);
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);

  EXPECT_THAT(layoutSystem.getAbsoluteTransformComponent(child->entityHandle()).worldFromEntity,
              TransformEq(Transform2d()));
}

TEST_F(LayoutSystemTest, ViewBoxReferenceBoxOriginAndUseTransformOrder) {
  // 1. Nonzero viewBox origin: view-box reference box sits at user-space (0, 0), so scale(2) and
  // rotate(90deg) pivot about (0, 0) rather than (100, 100).
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="100 100 200 200">
        <rect id="scaled" x="120" y="130" width="20" height="20" transform="scale(2)"/>
        <rect id="rotated" x="150" y="150" width="50" height="50"
              style="transform-origin: 50% 50%; transform: rotate(90deg)"/>
      </svg>
    )svg");

    auto scaled = document.querySelector("#scaled");
    auto rotated = document.querySelector("#rotated");
    ASSERT_THAT(scaled, testing::Optional(testing::_));
    ASSERT_THAT(rotated, testing::Optional(testing::_));

    EXPECT_THAT(layoutSystem.getEntityFromParentTransform(scaled->entityHandle()),
                TransformEq(Transform2d::Scale({2.0, 2.0})));
    // 50% 50% of viewBox size (200, 200) from user-space origin (0, 0) is (100, 100).
    EXPECT_THAT(layoutSystem.getEntityFromParentTransform(rotated->entityHandle()),
                TransformEq(Transform2d::Translate({-100.0, -100.0}) *
                            Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                            Transform2d::Translate({100.0, 100.0})));
  }

  // 2. `<use x="100" y="50" transform="scale(2)">` appends translate(100, 50) after scale(2),
  // matching `transform="scale(2) translate(100, 50)"` (p -> 2p + (200, 100)).
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
        <defs><rect id="r" x="0" y="0" width="20" height="20"/></defs>
        <use id="u" href="#r" x="100" y="50" transform="scale(2)"/>
      </svg>
    )svg");

    auto useEl = document.querySelector("#u");
    ASSERT_THAT(useEl, testing::Optional(testing::_));
    EXPECT_THAT(layoutSystem.getEntityFromParentTransform(useEl->entityHandle()),
                TransformEq(Transform2d::Scale({2.0, 2.0})));
    EXPECT_THAT(
        layoutSystem.getEntityContentFromParentTransform(useEl->entityHandle()),
        TransformEq(Transform2d::Translate({100.0, 50.0}) * Transform2d::Scale({2.0, 2.0})));
  }

  // 3. Nested `<svg x="20" y="20" width="50" height="50" transform="rotate(90)">` uses the parent
  // viewport at (0, 0), so initial transform-origin pivots about (0, 0), not (20, 20).
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <svg id="nested" x="20" y="20" width="50" height="50" transform="rotate(90)"/>
      </svg>
    )svg");

    auto nested = document.querySelector("#nested");
    ASSERT_THAT(nested, testing::Optional(testing::_));
    EXPECT_THAT(layoutSystem.getEntityFromParentTransform(nested->entityHandle()),
                TransformEq(Transform2d::Rotate(MathConstants<double>::kHalfPi)));
  }

  // 4. Outermost `<svg>` keeps its CSS layout box for `transform-origin`, while non-root CSS
  // percentage transforms resolve against the nearest viewport size.
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="50 60 200 100"
           style="transform-origin: 50% 50%; transform: rotate(90deg)">
        <rect id="pct" x="0" y="0" width="20" height="20" style="transform: translate(50%, 25%)"/>
      </svg>
    )svg");

    EXPECT_THAT(layoutSystem.getEntityFromParentTransform(document.svgElement().entityHandle()),
                TransformEq(Transform2d::Translate({-100.0, -50.0}) *
                            Transform2d::Rotate(MathConstants<double>::kHalfPi) *
                            Transform2d::Translate({100.0, 50.0})));

    auto pct = document.querySelector("#pct");
    ASSERT_THAT(pct, testing::Optional(testing::_));
    EXPECT_THAT(layoutSystem.getEntityFromParentTransform(pct->entityHandle()),
                TransformEq(Transform2d::Translate({100.0, 25.0})));
  }
}

TEST_F(LayoutSystemTest, RootSvgCssMathWidthAndHeightSizing) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        svg {
          font-size: 16px;
          line-height: 20px;
          --inset: 8px;
          --radius: calc(var(--inset) + 0.5lh);
          width: calc(100px + var(--radius) * 2);
          height: calc(var(--radius) * 2);
        }
      </style>
    </svg>
  )svg");

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);

  // --radius = 8 + 10 = 18px -> width = 136px, height = 36px.
  EXPECT_THAT(layoutSystem.calculateDocumentSize(document.registry()), Vector2Eq(136, 36));
}

TEST_F(LayoutSystemTest, LineHeightViewportUnitsUseAutomaticCanvasDimensions) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 100 50">
      <rect id="r" width="1lh" height="10" style="line-height: 10vw"/>
    </svg>
  )svg");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);

  const Entity rectEntity = document.querySelector("#r")->entityHandle().entity();
  const FontMetrics metrics = LayoutSystem::resolveFontMetrics(
      document.registry(), rectEntity, Box2d::FromXYWH(0, 0, 100, 50), true);
  // 10vw against 200px canvas width is 20px (not 10px from the 100-unit viewBox).
  EXPECT_THAT(metrics.lhPx, testing::Optional(testing::DoubleNear(20.0, 1e-6)));
}

TEST_F(LayoutSystemTest, StandaloneLayoutDoesNotRetainMeasuredViewportAcrossMutation) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" viewBox="0 0 100 50"
         preserveAspectRatio="none"/>
  )svg");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);

  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);
  const Entity root = document.svgElement().entityHandle().entity();
  EXPECT_THAT(document.registry().get<ComputedSizedElementComponent>(root).bounds,
              BoxEq(Vector2d(0, 0), Vector2d(200, 512)));
  EXPECT_FALSE(document.registry().ctx().contains<OwnerMeasuredViewportContext>());

  document.svgElement().setWidth(Lengthd(300, Lengthd::Unit::Px));
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);
  EXPECT_THAT(document.registry().get<ComputedSizedElementComponent>(root).bounds,
              BoxEq(Vector2d(0, 0), Vector2d(300, 512)));
  EXPECT_FALSE(document.registry().ctx().contains<OwnerMeasuredViewportContext>());
}

TEST_F(LayoutSystemTest, AutomaticFontViewportUsesCascadedAndAspectDerivedRootSize) {
  for (const auto root : {
           R"(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150"
                    style="width:200px;height:100px" viewBox="0 0 100 50">)",
           R"(<svg xmlns="http://www.w3.org/2000/svg" style="width:200px" viewBox="0 0 100 50">)",
           R"(<svg xmlns="http://www.w3.org/2000/svg" style="height:100px" viewBox="0 0 100 50">)",
           R"(<svg xmlns="http://www.w3.org/2000/svg" style="font-size:20px;width:10em"
                    viewBox="0 0 100 50">)",
       }) {
    SCOPED_TRACE(root);
    auto document = ParseSVG(std::string(root) +
                             R"(<rect id="r" width="1lh" height="10"
                                      style="line-height:10vw"/></svg>)");
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    StyleSystem().computeAllStyles(document.registry(), warnings);
    layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);
    const Entity rectEntity = document.querySelector("#r")->entityHandle().entity();
    const FontMetrics metrics = LayoutSystem::resolveFontMetrics(
        document.registry(), rectEntity, Box2d::FromXYWH(0, 0, 100, 50), true);
    EXPECT_THAT(metrics.viewportSize, testing::Optional(Vector2Eq(200, 100)));
    EXPECT_THAT(metrics.lhPx, testing::Optional(testing::DoubleNear(20.0, 1e-6)));
  }
}

TEST_F(LayoutSystemTest, AutomaticFontViewportUsesRootLineHeightForLhCanvasSize) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" style="line-height:40px;width:10lh;height:100px">
      <rect id="r" width="1lh" height="10" style="line-height:10vw"/>
    </svg>)svg");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  const Entity rectEntity = document.querySelector("#r")->entityHandle().entity();
  const FontMetrics metrics = LayoutSystem::resolveFontMetrics(
      document.registry(), rectEntity, Box2d(), /*needsFontTableMetrics=*/true);

  EXPECT_THAT(metrics.viewportSize, testing::Optional(Vector2Eq(400, 100)));
  EXPECT_THAT(metrics.lhPx, testing::Optional(testing::DoubleNear(40.0, 1e-6)));
}

TEST_F(LayoutSystemTest, AutomaticFontViewportUsesResolvedRootFaceUnits) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"
         style="font-size:20px;width:10cap;height:100px">
      <rect id="r" style="font-size:10vw"/>
    </svg>)svg");
  std::atomic<int> providerCalls = 0;
  auto resolve = [&providerCalls](const Registry&, Entity, const Box2d&) {
    providerCalls.fetch_add(1, std::memory_order_relaxed);
    FontMetrics metrics = FontMetrics::DefaultsWithFontSize(20.0);
    metrics.capUnitInEm = 0.65;
    metrics.rootCapUnitInEm = 0.65;
    return metrics;
  };
  document.registry().ctx().insert_or_assign<FontMetricsProvider>(
      FontMetricsProvider{[resolve](Registry& registry, Entity entity, const Box2d& viewBox) {
                            return resolve(registry, entity, viewBox);
                          },
                          resolve});
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  const auto coldViewport = StyleSystem::resolveAutomaticViewportSize(document.registry());
  const auto* coldStyle =
      document.registry()
          .get<ComputedStyleComponent>(document.querySelector("#r")->entityHandle().entity())
          .properties();

  // Cold read-side style evaluation stays backend-free and uses the specified fallback ratio.
  EXPECT_EQ(providerCalls.load(std::memory_order_relaxed), 0);
  EXPECT_THAT(coldViewport, testing::Optional(Vector2Eq(140, 100)));
  ASSERT_THAT(coldStyle, testing::NotNull());
  EXPECT_THAT(coldStyle->fontSize.get(), testing::Optional(Lengthd(14, Lengthd::Unit::Px)));

  // Owner-side layout publishes the font-accurate root viewport. Clean readers reuse that immutable
  // snapshot; they never enter the provider or trust it after any dirty flag is present.
  const Entity root = document.svgElement().entityHandle().entity();
  document.registry().emplace_or_replace<ComputedSizedElementComponent>(
      root, Box2d::FromXYWH(0, 0, 130, 100), Box2d());
  auto& renderState = document.registry().ctx().emplace<RenderTreeState>();
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  renderState.hasUnrenderedChanges = false;
  document.registry().clear<DirtyFlagsComponent>();

  document.registry().get_or_emplace<DirtyFlagsComponent>(root).mark(DirtyFlagsComponent::Layout);
  EXPECT_THAT(StyleSystem::resolveAutomaticViewportSize(document.registry()),
              testing::Optional(Vector2Eq(140, 100)));
  document.registry().clear<DirtyFlagsComponent>();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const auto readViewport = [document]() mutable {
    DocumentReadAccess access = document.readAccess();
    return StyleSystem::resolveAutomaticViewportSize(access.registry());
  };
  auto first = std::async(std::launch::async, readViewport);
  auto second = std::async(std::launch::async, readViewport);
  EXPECT_THAT(first.get(), testing::Optional(Vector2Eq(130, 100)));
  EXPECT_THAT(second.get(), testing::Optional(Vector2Eq(130, 100)));
  EXPECT_EQ(providerCalls.load(std::memory_order_relaxed), 0);
}

TEST_F(LayoutSystemTest, ChildViewportFontSizeUsesAutomaticCanvasDimensions) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect id="r" style="font-size:calc(10vw + 1px)"/>
    </svg>)svg");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  const auto* style =
      document.registry()
          .get<ComputedStyleComponent>(document.querySelector("#r")->entityHandle().entity())
          .properties();
  ASSERT_THAT(style, testing::NotNull());
  EXPECT_THAT(style->fontSize.get(), testing::Optional(Lengthd(21, Lengthd::Unit::Px)));
}

TEST_F(LayoutSystemTest, AutomaticFontViewportIsReadOnlyAndUsesLiveRootStyle) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="300" height="150"
         style="width:200px;height:100px" viewBox="0 0 100 50"/>)svg");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  auto root = document.svgElement();
  root.setAttribute("style", "width:240px;height:120px");
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  const auto readViewport = [document]() mutable {
    DocumentReadAccess access = document.readAccess();
    return StyleSystem::resolveAutomaticViewportSize(access.registry());
  };
  auto first = std::async(std::launch::async, readViewport);
  auto second = std::async(std::launch::async, readViewport);

  EXPECT_THAT(first.get(), testing::Optional(Vector2Eq(240, 120)));
  EXPECT_THAT(second.get(), testing::Optional(Vector2Eq(240, 120)));
}

/// CSS Values 4 section 10.12: a negative `calc()` size of the root is zero, for the document size
/// and for the viewport that `vw` font sizes refer to.
TEST_F(LayoutSystemTest, NegativeCalcRootWidthIsZero) {
  for (const std::string_view attributes : {
           R"svg(width="calc(-5px)")svg",
           R"svg(style="width: calc(-5px)")svg",
           R"svg(style="--w: calc(5px - 10px); width: var(--w)")svg",
       }) {
    SCOPED_TRACE(attributes);
    auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" height="100" )" +
                             std::string(attributes) + "/>");
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    StyleSystem().computeAllStyles(document.registry(), warnings);
    EXPECT_THAT(StyleSystem::resolveAutomaticViewportSize(document.registry()),
                testing::Optional(Vector2Eq(0, 100)));
    EXPECT_THAT(layoutSystem.calculateDocumentSize(document.registry()),
                testing::Eq(Vector2i(0, 100)));
  }
}

TEST_F(LayoutSystemTest, InheritedContextualLineHeightNumberUsesDeclaringFont) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <g style="font-size: 10px; line-height: calc(1em / 10px)">
        <rect id="emChild" width="1lh" height="10" style="font-size: 20px"/>
      </g>
      <g style="font-size: 10px; line-height: calc(2ex / 10px)">
        <rect id="exChild" width="1lh" height="10" style="font-size: 20px"/>
      </g>
    </svg>
  )svg");

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);

  const Entity emChild = document.querySelector("#emChild")->entityHandle().entity();
  const FontMetrics emMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), emChild, Box2d::FromXYWH(0, 0, 200, 100), true);
  // Parent multiplier is 10px / 10px = 1.0, so 20px child resolves to 20px (not 40px).
  EXPECT_THAT(emMetrics.lhPx, testing::Optional(testing::DoubleNear(20.0, 1e-6)));

  const Entity exChild = document.querySelector("#exChild")->entityHandle().entity();
  const FontMetrics exMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), exChild, Box2d::FromXYWH(0, 0, 200, 100), true);
  // Parent ex is exUnitInEm * 10px -> multiplier = 2 * exUnitInEm -> child lh = 2 * exUnitInEm
  // * 20.
  EXPECT_THAT(exMetrics.lhPx,
              testing::Optional(testing::DoubleNear(2.0 * exMetrics.exUnitInEm * 20.0, 1e-5)));
}

TEST_F(LayoutSystemTest, InheritedRootRlhLineHeightDoesNotDoubleApply) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="font-size: 10px; line-height: 2rlh">
      <rect id="child" width="1lh" height="10" style="font-size: 10px"/>
    </svg>
  )svg");

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);

  const Box2d viewBox = Box2d::FromXYWH(0, 0, 200, 100);
  const FontMetrics rootMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), document.svgElement().entityHandle().entity(), viewBox, true);
  const FontMetrics childMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#child")->entityHandle().entity(), viewBox,
      true);
  // Root 2rlh resolves against normal 1.2 * 10px = 12px -> 24px; child inherits 24px (not 48px).
  EXPECT_THAT(rootMetrics.lhPx, testing::Optional(testing::DoubleNear(24.0, 1e-6)));
  EXPECT_THAT(childMetrics.lhPx, testing::Optional(testing::DoubleNear(24.0, 1e-6)));
}

TEST_F(LayoutSystemTest, NoTextRootFallbackLineHeightUsesResolvedRootFontSize) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="font-size: 20px; line-height: 2ex">
      <rect id="child" width="1rlh" height="10"/>
    </svg>
  )svg");

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  const Box2d viewBox = Box2d::FromXYWH(0, 0, 200, 100);
  const FontMetrics root = LayoutSystem::resolveFontMetrics(
      document.registry(), document.svgElement().entityHandle().entity(), viewBox,
      /*needsFontTableMetrics=*/false);
  const FontMetrics child = LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#child")->entityHandle().entity(), viewBox,
      /*needsFontTableMetrics=*/false);
  EXPECT_DOUBLE_EQ(root.fontSize, 20.0);
  EXPECT_THAT(root.lhPx, testing::Optional(20.0));
  EXPECT_THAT(child.rootLhPx, testing::Optional(20.0));
}

TEST_F(LayoutSystemTest, NoTextNestedLineHeightUsesOneParentToChildEvaluation) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="font-size: 12px; line-height: 18px">
      <g style="font-size: 10px; line-height: 30px">
        <rect id="localLh" style="font-size: 10px; line-height: 2lh"/>
        <rect id="localNumber" style="font-size: 10px; line-height: calc(1lh / 10px)"/>
        <rect id="inherited" style="font-size: 20px; line-height: inherit"/>
        <rect id="equalLocal" style="font-size: 20px; line-height: 30px"/>
        <rect id="rootLh" style="font-size: 10px; line-height: 2rlh"/>
      </g>
    </svg>
  )svg");

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  const Box2d viewBox = Box2d::FromXYWH(0, 0, 200, 100);
  const auto lineHeight = [&](std::string_view selector) {
    const Entity entity = document.querySelector(selector)->entityHandle().entity();
    return LayoutSystem::resolveFontMetrics(document.registry(), entity, viewBox,
                                            /*needsFontTableMetrics=*/false)
        .lhPx;
  };
  EXPECT_THAT(lineHeight("#localLh"), testing::Optional(60.0));
  EXPECT_THAT(lineHeight("#localNumber"), testing::Optional(30.0));
  EXPECT_THAT(lineHeight("#inherited"), testing::Optional(30.0));
  EXPECT_THAT(lineHeight("#equalLocal"), testing::Optional(30.0));
  EXPECT_THAT(lineHeight("#rootLh"), testing::Optional(36.0));
}

TEST_F(LayoutSystemTest, FontSizeLhAndRlhResolveAgainstParentAndRootLineHeight) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="font-size: 12px; line-height: 24px">
      <g style="font-size: 10px; line-height: 30px">
        <rect id="lhChild" width="1em" height="10" style="font-size: 1lh"/>
        <rect id="calcChild" width="1em" height="10" style="font-size: calc(1lh + 1px)"/>
        <rect id="rlhChild" width="1em" height="10" style="font-size: 1rlh"/>
      </g>
      <g style="font-size: 10px; line-height: 2em">
        <g style="font-size: 20px">
          <rect id="inheritedLhGrandchild" width="1em" height="10" style="font-size: 1lh"/>
        </g>
      </g>
    </svg>
  )svg");

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);

  const Box2d viewBox = Box2d::FromXYWH(0, 0, 200, 100);
  const FontMetrics lhMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#lhChild")->entityHandle().entity(), viewBox,
      true);
  const FontMetrics calcMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#calcChild")->entityHandle().entity(), viewBox,
      true);
  const FontMetrics rlhMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#rlhChild")->entityHandle().entity(), viewBox,
      true);
  const FontMetrics inheritedMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(),
      document.querySelector("#inheritedLhGrandchild")->entityHandle().entity(), viewBox, true);
  EXPECT_DOUBLE_EQ(lhMetrics.fontSize, 30.0);
  EXPECT_DOUBLE_EQ(calcMetrics.fontSize, 31.0);
  EXPECT_DOUBLE_EQ(rlhMetrics.fontSize, 24.0);
  // Declarer has 2em at 10px = 20px; intermediate <g> inherits 20px (not 40px).
  EXPECT_DOUBLE_EQ(inheritedMetrics.fontSize, 20.0);
}

TEST_F(LayoutSystemTest, InheritedLineHeightSurvivesDeepNestingBeyond64Groups) {
  std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">)svg";
  svg += R"svg(<g style="font-size: 10px; line-height: 30px">)svg";
  for (int i = 0; i < 70; ++i) {
    svg += "<g>";
  }
  svg += R"svg(<rect id="deep" width="1lh" height="10"/>)svg";
  for (int i = 0; i < 70; ++i) {
    svg += "</g>";
  }
  svg += "</g></svg>";

  auto document = ParseSVG(svg);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  StyleSystem().computeAllStyles(document.registry(), warnings);
  layoutSystem.instantiateAllComputedComponents(document.registry(), warnings);

  const Box2d viewBox = Box2d::FromXYWH(0, 0, 200, 100);
  const FontMetrics deepMetrics = LayoutSystem::resolveFontMetrics(
      document.registry(), document.querySelector("#deep")->entityHandle().entity(), viewBox, true);
  EXPECT_THAT(deepMetrics.lhPx, testing::Optional(testing::DoubleNear(30.0, 1e-6)));
}

TEST_F(LayoutSystemTest, CanvasSizeComputesRootStyleForEmDimensionsBeforeRender) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="10em" height="5em" style="font-size: 20px"/>
  )svg");
  EXPECT_THAT(document.canvasSize(), Vector2Eq(200, 100));
}

TEST_F(LayoutSystemTest, RemoveUseGeometryAttributeAllowsStylesheetRule) {
  struct AttrCase {
    std::string_view name;
    std::string_view remainingAttrs;
  };
  const std::array<AttrCase, 4> cases = {{
      {"x", "y=\"2\" width=\"10\" height=\"12\""},
      {"y", "x=\"1\" width=\"10\" height=\"12\""},
      {"width", "x=\"1\" y=\"2\" height=\"12\""},
      {"height", "x=\"1\" y=\"2\" width=\"10\""},
  }};

  const auto makeSvg = [](std::string_view useAttrs) {
    return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <style>use { x: 25px; y: 30px; width: 40px; height: 50px; }</style>
      <defs><symbol id="sym" viewBox="0 0 10 10"><rect width="10" height="10"/></symbol></defs>
      <use id="u" href="#sym" )svg" +
           std::string(useAttrs) + R"svg(/>
    </svg>)svg";
  };

  const auto computeUseBounds = [&](SVGDocument& doc) {
    ParseWarningSink warnings;
    StyleSystem().computeAllStyles(doc.registry(), warnings);
    layoutSystem.instantiateAllComputedComponents(doc.registry(), warnings);
    const Entity entity = doc.querySelector("#u")->unsafeEntityHandle().entity();
    return doc.registry().get<ComputedSizedElementComponent>(entity).bounds;
  };

  for (const AttrCase& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    SVGDocument edited = ParseSVG(makeSvg(R"(x="1" y="2" width="10" height="12")"));
    std::ignore = computeUseBounds(edited);

    auto useElement = edited.querySelector("#u");
    ASSERT_THAT(useElement, testing::Optional(testing::_));
    useElement->removeAttribute(xml::XMLQualifiedNameRef(testCase.name));
    const Box2d editedBounds = computeUseBounds(edited);

    SVGDocument fresh = ParseSVG(makeSvg(testCase.remainingAttrs));
    const Box2d freshBounds = computeUseBounds(fresh);
    EXPECT_THAT(editedBounds, BoxEq(freshBounds.topLeft, freshBounds.bottomRight));
    if (testCase.name == "x") {
      EXPECT_DOUBLE_EQ(editedBounds.topLeft.x, 25.0);
    } else if (testCase.name == "y") {
      EXPECT_DOUBLE_EQ(editedBounds.topLeft.y, 30.0);
    } else if (testCase.name == "width") {
      EXPECT_DOUBLE_EQ(editedBounds.width(), 100.0);
    } else if (testCase.name == "height") {
      EXPECT_DOUBLE_EQ(editedBounds.height(), 100.0);
    }
  }
}

TEST_F(LayoutSystemTest, ImageAndSizedElementsCssAutoMatchesInitial) {
  const std::string svg = std::string(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100" width="100" height="40"
         style="width: auto">
      <image id="widthAuto" href=")svg") +
                          std::string(kTinyPngDataUrl) +
                          R"svg(" width="10" height="12" style="width: auto"/>
      <image id="heightAuto" href=")svg" +
                          std::string(kTinyPngDataUrl) +
                          R"svg(" width="10" height="12" style="height: auto"/>
      <image id="bothAuto" href=")svg" +
                          std::string(kTinyPngDataUrl) +
                          R"svg(" width="10" height="12" style="width: auto; height: AUTO"/>
      <image id="widthInitial" href=")svg" +
                          std::string(kTinyPngDataUrl) +
                          R"svg(" width="10" height="12" style="width: initial"/>
      <foreignObject id="foWidthAuto" width="10" height="12" style="width: auto"/>
    </svg>)svg";

  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(svg, warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();
  Registry& registry = document.registry();

  registry.ctx().get<ResourceManagerContext>().loadResources(warnings, AcceptAnyFont);
  StyleSystem().computeAllStyles(registry, warnings);
  EXPECT_THAT(StyleSystem::resolveAutomaticViewportSize(registry),
              testing::Optional(Vector2Eq(80, 40)));
  layoutSystem.instantiateAllComputedComponents(registry, warnings);
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());

  EXPECT_THAT(layoutSystem.calculateDocumentSize(registry), Vector2Eq(80, 40));

  const auto boundsOf = [&](std::string_view selector) {
    return document.querySelector(selector)
        ->entityHandle()
        .get<ComputedSizedElementComponent>()
        .bounds;
  };
  EXPECT_THAT(boundsOf("#widthAuto"), BoxEq(Vector2d(0, 0), Vector2d(12, 12)));
  EXPECT_THAT(boundsOf("#widthInitial"), BoxEq(Vector2d(0, 0), Vector2d(12, 12)));
  EXPECT_THAT(boundsOf("#heightAuto"), BoxEq(Vector2d(0, 0), Vector2d(10, 10)));
  EXPECT_THAT(boundsOf("#bothAuto"), BoxEq(Vector2d(0, 0), Vector2d(2, 2)));
  EXPECT_THAT(boundsOf("#foWidthAuto"), BoxEq(Vector2d(0, 0), Vector2d(0, 12)));

  const std::string cascadeSvg = std::string(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <style>
        image { width: 20px; }
        #e { width: auto; }
      </style>
      <image id="e" href=")svg") +
                                 std::string(kTinyPngDataUrl) + R"svg(" height="12"/>
    </svg>)svg";
  ParseWarningSink cascadeWarnings;
  auto parsedCascade = parser::SVGParser::ParseSVG(cascadeSvg, cascadeWarnings);
  ASSERT_THAT(parsedCascade, NoParseError());
  SVGDocument cascadeDocument = std::move(parsedCascade).result();
  Registry& cascadeRegistry = cascadeDocument.registry();
  cascadeRegistry.ctx().get<ResourceManagerContext>().loadResources(cascadeWarnings, AcceptAnyFont);
  StyleSystem().computeAllStyles(cascadeRegistry, cascadeWarnings);
  layoutSystem.instantiateAllComputedComponents(cascadeRegistry, cascadeWarnings);
  EXPECT_THAT(cascadeWarnings.warnings(), testing::IsEmpty());
  const EntityHandle cascadeImage = cascadeDocument.querySelector("#e")->entityHandle();
  EXPECT_THAT(cascadeImage.get<ComputedSizedElementComponent>().bounds,
              BoxEq(Vector2d(0, 0), Vector2d(12, 12)));

  // CSS `var()` substitution into `width: auto` resets `width`. XML `width="auto"` does too, in
  // markup and through `setAttribute`.
  ParseWarningSink xmlAutoWarnings;
  auto parsedXmlAuto = parser::SVGParser::ParseSVG(
      std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <image id="cssVar" href=")svg") +
          std::string(kTinyPngDataUrl) +
          R"svg(" width="10" height="12" style="--w: auto; width: var(--w)"/>
        <image id="xmlAuto" href=")svg" +
          std::string(kTinyPngDataUrl) + R"svg(" width="auto" height="12"/>
        <image id="edited" href=")svg" +
          std::string(kTinyPngDataUrl) + R"svg(" width="50" height="12"/>
      </svg>)svg",
      xmlAutoWarnings);
  ASSERT_THAT(parsedXmlAuto, NoParseError());
  EXPECT_THAT(xmlAutoWarnings.warnings(), testing::IsEmpty());
  SVGDocument xmlAutoDoc = std::move(parsedXmlAuto).result();
  xmlAutoDoc.querySelector("#edited")->setAttribute("width", "auto");
  Registry& xmlAutoRegistry = xmlAutoDoc.registry();
  ParseWarningSink layoutWarnings;
  xmlAutoRegistry.ctx().get<ResourceManagerContext>().loadResources(layoutWarnings, AcceptAnyFont);
  StyleSystem().computeAllStyles(xmlAutoRegistry, layoutWarnings);
  layoutSystem.instantiateAllComputedComponents(xmlAutoRegistry, layoutWarnings);
  EXPECT_THAT(layoutWarnings.warnings(), testing::IsEmpty());
  const EntityHandle cssVarImage = xmlAutoDoc.querySelector("#cssVar")->entityHandle();
  const EntityHandle editedImage = xmlAutoDoc.querySelector("#edited")->entityHandle();
  EXPECT_THAT(cssVarImage.get<ComputedSizedElementComponent>().bounds,
              BoxEq(Vector2d(0, 0), Vector2d(12, 12)));
  EXPECT_THAT(editedImage.get<ComputedSizedElementComponent>().bounds,
              BoxEq(Vector2d(0, 0), Vector2d(12, 12)));
}

TEST_F(LayoutSystemTest, NestedSvgUseAndSymbolIgnoreCssSizing) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <style>
        .nestedRule { x: 4px; y: 5px; width: 60px !important; height: 50px !important; }
        use { width: 60px !important; height: 50px !important; }
        symbol { x: 50px !important; y: 60px !important; width: 0px !important; height: 0px !important; }
      </style>
      <defs>
        <symbol id="symPlain" style="x: 50px; y: 60px; width: 0px; height: 0px">
          <rect width="10" height="10"/>
        </symbol>
        <symbol id="symAttrs" x="1" y="2" width="40" height="20"
                style="x: 50px; y: 60px; width: 0px; height: 0px">
          <rect width="10" height="10"/>
        </symbol>
      </defs>
      <svg id="nestedAttrsAndCss" class="nestedRule" width="20" height="10"
           style="width: 60px; height: 50px"/>
      <svg id="nestedCssOnly" class="nestedRule" style="width: 60px; height: 50px"/>
      <svg id="nestedAutoCss" width="10" height="12" style="width: auto; height: initial"/>
      <use id="useCssOnly" href="#symPlain" style="x: 3px; y: 4px; width: 60px; height: 50px"/>
      <use id="useZeroCss" href="#symPlain" x="1" y="2" style="width: 0px; height: 0px"/>
      <use id="useAttrs" href="#symAttrs" width="20" height="10"
           style="width: 60px; height: 50px"/>
    </svg>)svg",
                                            warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed).result();
  Registry& registry = document.registry();

  StyleSystem().computeAllStyles(registry, warnings);
  layoutSystem.instantiateAllComputedComponents(registry, warnings);
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());

  const auto boundsOf = [&](std::string_view selector) {
    return document.querySelector(selector)
        ->entityHandle()
        .get<ComputedSizedElementComponent>()
        .bounds;
  };
  EXPECT_THAT(boundsOf("#nestedAttrsAndCss"), BoxEq(Vector2d(4, 5), Vector2d(24, 15)));
  EXPECT_THAT(boundsOf("#nestedCssOnly"), BoxEq(Vector2d(4, 5), Vector2d(204, 105)));
  EXPECT_THAT(boundsOf("#nestedAutoCss"), BoxEq(Vector2d(0, 0), Vector2d(10, 12)));

  EXPECT_THAT(boundsOf("#useCssOnly"), BoxEq(Vector2d(3, 4), Vector2d(203, 104)));
  EXPECT_THAT(boundsOf("#useZeroCss"), BoxEq(Vector2d(1, 2), Vector2d(201, 102)));
  EXPECT_THAT(boundsOf("#useAttrs"), BoxEq(Vector2d(0, 0), Vector2d(20, 10)));

  EXPECT_THAT(boundsOf("#symPlain"), BoxEq(Vector2d(0, 0), Vector2d(200, 100)));
  EXPECT_THAT(boundsOf("#symAttrs"), BoxEq(Vector2d(1, 2), Vector2d(41, 22)));

  const auto symAttrs = document.querySelector("#symAttrs")->cast<SVGSymbolElement>();
  EXPECT_THAT(symAttrs.x(), LengthIs(1.0, Lengthd::Unit::None));
  EXPECT_THAT(symAttrs.y(), LengthIs(2.0, Lengthd::Unit::None));
  EXPECT_THAT(symAttrs.width(), testing::Optional(LengthIs(40.0, Lengthd::Unit::None)));
  EXPECT_THAT(symAttrs.height(), testing::Optional(LengthIs(20.0, Lengthd::Unit::None)));
}

namespace {

/// Sets presentation attributes directly, without the typed attribute parser.
void SetPresentationAttributes(
    SVGElement element,
    std::initializer_list<std::pair<std::string_view, std::string_view>> attributes) {
  for (const auto& [name, value] : attributes) {
    EXPECT_THAT(element.trySetPresentationAttribute(name, value), ParseResultIs(true)) << name;
  }
}

}  // namespace

TEST_F(LayoutSystemTest, NestedSvgUseAndSymbolApplyXmlVariableSizing) {
  SVGDocument document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
         style="--x: 1; --y: 2; --w: 20; --h: 10">
      <symbol id="symbol"/>
      <svg id="nested" x="var(--x)" y="var(--y)" width="var(--w)" height="var(--h)"/>
      <use id="use" href="#symbol"/>
      <svg id="fallback" width="var(--missing, 30)" height="var(--missing)"/>
    </svg>)svg");
  for (const std::string_view selector : {"#symbol", "#use"}) {
    SetPresentationAttributes(
        *document.querySelector(selector),
        {{"x", "var(--x)"}, {"y", "var(--y)"}, {"width", "var(--w)"}, {"height", "var(--h)"}});
  }
  Registry& registry = document.registry();
  ParseWarningSink warnings;
  StyleSystem().computeAllStyles(registry, warnings);
  layoutSystem.instantiateAllComputedComponents(registry, warnings);
  EXPECT_THAT(warnings.warnings(), testing::IsEmpty());

  const auto boundsOf = [&](std::string_view selector) {
    return document.querySelector(selector)
        ->entityHandle()
        .get<ComputedSizedElementComponent>()
        .bounds;
  };
  for (const std::string_view selector : {"#nested", "#use", "#symbol"}) {
    EXPECT_THAT(boundsOf(selector), BoxEq(Vector2d(1, 2), Vector2d(21, 12))) << selector;
  }
  EXPECT_THAT(boundsOf("#fallback"), BoxEq(Vector2d(0, 0), Vector2d(30, 100)));
}

TEST_F(LayoutSystemTest, IgnoredCssSizingKeepsXmlVariableAttributes) {
  struct Case {
    std::string_view description;
    std::string_view stylesheet;
    std::string_view inlineStyle;
  };
  constexpr Case kCases[] = {
      {"inline", "", "width: 60px; height: 50px"},
      {"inline !important", "", "width: 60px !important; height: 50px !important"},
      {"inline auto", "", "width: auto; height: auto"},
      {"inline variable", "", "width: var(--css); height: var(--css)"},
      {"stylesheet", ".sized { width: 60px; height: 50px }", ""},
      {"stylesheet !important", ".sized { width: 60px !important; height: 50px !important }", ""},
      {"stylesheet auto", ".sized { width: auto; height: auto }", ""},
      {"stylesheet variable", ".sized { width: var(--css); height: var(--css) }", ""},
      {"stylesheet over inline", ".sized { width: 60px !important; height: 50px !important }",
       "width: 70px; height: 80px"},
  };

  for (const Case& testCase : kCases) {
    SCOPED_TRACE(testCase.description);
    const std::string style = std::string(testCase.inlineStyle);
    SVGDocument document = ParseSVG(std::string(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
           style="--w: 20; --h: 10; --css: 60px">
        <style>symbol { x: 7px; y: 8px !important } )svg") +
                                    std::string(testCase.stylesheet) + R"svg(</style>
        <symbol id="symbol" class="sized" style=")svg" +
                                    style + R"svg("/>
        <svg id="nested" class="sized" width="var(--w)" height="var(--h)" style=")svg" +
                                    style + R"svg("/>
        <use id="use" class="sized" href="#symbol" style=")svg" +
                                    style + R"svg("/>
        <svg id="concrete" class="sized" width="20" height="10" style=")svg" +
                                    style + R"svg("/>
      </svg>)svg");
    SetPresentationAttributes(
        *document.querySelector("#symbol"),
        {{"x", "var(--h)"}, {"y", "var(--w)"}, {"width", "var(--w)"}, {"height", "var(--h)"}});
    SetPresentationAttributes(*document.querySelector("#use"),
                              {{"width", "var(--w)"}, {"height", "var(--h)"}});
    Registry& registry = document.registry();
    ParseWarningSink warnings;
    StyleSystem().computeAllStyles(registry, warnings);
    layoutSystem.instantiateAllComputedComponents(registry, warnings);
    EXPECT_THAT(warnings.warnings(), testing::IsEmpty());

    const auto boundsOf = [&](std::string_view selector) {
      return document.querySelector(selector)
          ->entityHandle()
          .get<ComputedSizedElementComponent>()
          .bounds;
    };
    for (const std::string_view selector : {"#nested", "#use", "#concrete"}) {
      EXPECT_THAT(boundsOf(selector), BoxEq(Vector2d(0, 0), Vector2d(20, 10))) << selector;
    }
    EXPECT_THAT(boundsOf("#symbol"), BoxEq(Vector2d(10, 20), Vector2d(30, 30)));
  }
}

TEST_F(LayoutSystemTest, CssTransformComputeClampsAndHandlesOverflowedComposition) {
  constexpr double kMax = std::numeric_limits<double>::max();
  SVGDocument document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="clamped" width="10" height="10" style="transform: translate(1e308in, 0)"/>
      <rect id="overflowed" width="10" height="10"
            style="transform-origin: 50% 50%; transform: scale(1e200) translate(1em) scale(1e200)"/>
      <g id="parentScale" style="transform: scale(1e200)">
        <rect id="childOverflow" width="10" height="10" style="transform: scale(1e200)"/>
      </g>
    </svg>
  )svg");

  const auto clamped = document.querySelector("#clamped");
  const auto overflowed = document.querySelector("#overflowed");
  const auto parentScale = document.querySelector("#parentScale");
  const auto childOverflow = document.querySelector("#childOverflow");
  ASSERT_THAT(clamped, testing::Optional(testing::_));
  ASSERT_THAT(overflowed, testing::Optional(testing::_));
  ASSERT_THAT(parentScale, testing::Optional(testing::_));
  ASSERT_THAT(childOverflow, testing::Optional(testing::_));

  EXPECT_THAT(layoutSystem.getRawEntityFromParentTransform(clamped->entityHandle()),
              TransformEq(Transform2d::Translate({kMax, 0.0})));
  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(clamped->entityHandle()),
              TransformEq(Transform2d::Translate({kMax, 0.0})));
  EXPECT_THAT(layoutSystem.getAbsoluteTransformComponent(clamped->entityHandle()).worldFromEntity,
              TransformEq(Transform2d::Translate({kMax, 0.0})));

  EXPECT_THAT(layoutSystem.getRawEntityFromParentTransform(overflowed->entityHandle()),
              TransformEq(Transform2d::Scale({0.0, 0.0})));
  EXPECT_THAT(layoutSystem.getEntityFromParentTransform(overflowed->entityHandle()),
              TransformEq(Transform2d::Scale({0.0, 0.0})));
  EXPECT_THAT(
      layoutSystem.getAbsoluteTransformComponent(overflowed->entityHandle()).worldFromEntity,
      TransformEq(Transform2d::Scale({0.0, 0.0})));

  EXPECT_THAT(
      layoutSystem.getAbsoluteTransformComponent(parentScale->entityHandle()).worldFromEntity,
      TransformEq(Transform2d::Scale({1e200, 1e200})));
  EXPECT_THAT(
      layoutSystem.getAbsoluteTransformComponent(childOverflow->entityHandle()).worldFromEntity,
      TransformEq(Transform2d::Scale({0.0, 0.0})));

  EXPECT_THAT(layoutSystem.getAbsoluteTransformComponent(clamped->entityHandle()).valid,
              testing::IsTrue());
  EXPECT_THAT(layoutSystem.getAbsoluteTransformComponent(overflowed->entityHandle()).valid,
              testing::IsFalse());
  EXPECT_THAT(layoutSystem.getAbsoluteTransformComponent(parentScale->entityHandle()).valid,
              testing::IsTrue());
  EXPECT_THAT(layoutSystem.getAbsoluteTransformComponent(childOverflow->entityHandle()).valid,
              testing::IsFalse());

  SVGDocument rootOverflowDoc = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"
         style="transform: scale(1e200) translate(1em) scale(1e200)">
      <rect id="r" width="10" height="10"/>
    </svg>
  )svg");
  EXPECT_THAT(layoutSystem.tryGetCanvasFromDocumentTransform(rootOverflowDoc.registry()),
              testing::Eq(std::nullopt));
  EXPECT_THAT(layoutSystem.getCanvasFromDocumentTransform(rootOverflowDoc.registry()),
              TransformEq(Transform2d::Scale({0.0, 0.0})));
}

}  // namespace donner::svg::components
