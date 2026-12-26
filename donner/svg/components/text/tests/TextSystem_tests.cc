/**
 * Tests for TextSystem.
 */

#include "donner/svg/components/text/TextSystem.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <optional>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/parser/SVGParser.h"

using testing::Eq;
using testing::IsEmpty;
using testing::SizeIs;

namespace donner::svg::components {
namespace {

MATCHER_P(TextSpanTextIs, expected, "") {
  return testing::ExplainMatchResult(Eq(std::string(expected)), std::string(arg.text.str()),
                                     result_listener);
}

MATCHER_P(OptionalLengthValueIs, expected, "") {
  return testing::ExplainMatchResult(
      testing::Optional(LengthIs(testing::DoubleEq(expected), Eq(Lengthd::Unit::None))), arg,
      result_listener);
}

MATCHER(NoLengthValue, "") {
  if (arg.has_value()) {
    *result_listener << "value is " << testing::PrintToString(*arg);
    return false;
  }

  return true;
}

MATCHER_P(PathCommandVerbIs, expectedVerb, "") {
  return testing::ExplainMatchResult(Eq(expectedVerb), arg.verb, result_listener);
}

}  // namespace

class TextSystemTest : public ::testing::Test {
protected:
  SVGDocument ParseAndCompute(std::string_view input) {
    parser::SVGParser::Options options;
    options.enableExperimental = true;
    ParseWarningSink parseSink;
    auto maybeResult = parser::SVGParser::ParseSVG(input, parseSink, options);
    EXPECT_THAT(maybeResult, NoParseError());
    auto document = std::move(maybeResult).result();

    auto& registry = document.registry();
    ParseWarningSink warningSink;
    StyleSystem().computeAllStyles(registry, warningSink);
    // Mirrors the render pipeline, which computes shape geometry before text so that a
    // <textPath> referencing a basic shape sees that shape's equivalent path.
    ShapeSystem().instantiateAllComputedPaths(registry, warningSink);
    TextSystem().instantiateAllComputedComponents(registry, warningSink);

    return document;
  }

  /// Returns the single \ref xml_textPath span of the text root matched by \p textSelector.
  static const ComputedTextComponent::TextSpan& TextPathSpanOf(SVGDocument& document,
                                                               std::string_view textSelector) {
    static const ComputedTextComponent::TextSpan kEmptySpan{};
    auto textElement = document.querySelector(textSelector);
    EXPECT_TRUE(textElement.has_value()) << "no element matched " << textSelector;
    if (!textElement) {
      return kEmptySpan;
    }

    Registry& registry = document.registry();
    const auto* computed =
        registry.try_get<ComputedTextComponent>(textElement->unsafeEntityHandle().entity());
    EXPECT_NE(computed, nullptr);
    if (!computed) {
      return kEmptySpan;
    }

    // Span 0 is the <text> root itself; span 1 is its <textPath> child.
    EXPECT_THAT(computed->spans, SizeIs(2));
    if (computed->spans.size() < 2) {
      return kEmptySpan;
    }

    return computed->spans[1];
  }
};

// --- Basic text element ---

TEST_F(TextSystemTest, BasicTextElement) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <text id="t" x="10" y="20">Hello</text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  EXPECT_THAT(computed->spans, testing::ElementsAre(TextSpanTextIs("Hello")));
}

// --- Text with tspan children ---

TEST_F(TextSystemTest, TextWithTspan) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="10" y="30"><tspan>First</tspan><tspan dx="5">Second</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // The root <text> element produces a span (with its own text content, possibly empty),
  // followed by one span per <tspan> child.
  EXPECT_THAT(computed->spans, testing::ElementsAre(TextSpanTextIs(""), TextSpanTextIs("First"),
                                                    TextSpanTextIs("Second")));
}

TEST_F(TextSystemTest, TspanWithoutExplicitPositionContinuesParentTextChunk) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="32" y="100">Te<tspan paint-order="stroke fill">xt</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  const auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(2));
  EXPECT_TRUE(computed->spans[0].startsNewChunk);
  EXPECT_FALSE(computed->spans[1].startsNewChunk);
}

// --- Text positioning: x, y inherited from root ---

TEST_F(TextSystemTest, PositioningInheritedFromRoot) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <text id="t" x="15" y="25"><tspan>ABC</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + tspan child span.
  ASSERT_THAT(computed->spans, SizeIs(2));

  // The tspan should inherit x/y from the root <text> element via xList/yList.
  EXPECT_THAT(computed->spans[1].xList,
              testing::ElementsAre(OptionalLengthValueIs(15.0), NoLengthValue(), NoLengthValue()));
  EXPECT_THAT(computed->spans[1].yList,
              testing::ElementsAre(OptionalLengthValueIs(25.0), NoLengthValue(), NoLengthValue()));
}

// --- Per-character positioning ---

TEST_F(TextSystemTest, PerCharacterPositioning) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="10 20 30" y="40">ABC</text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(1));

  auto& span = computed->spans[0];
  // xList[0] now holds the span-start value (was previously cleared).
  EXPECT_THAT(span.xList,
              testing::ElementsAre(OptionalLengthValueIs(10.0), OptionalLengthValueIs(20.0),
                                   OptionalLengthValueIs(30.0)));
}

// --- dx/dy positioning ---

TEST_F(TextSystemTest, DxDyPositioning) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><tspan dx="5 10" dy="2 4">AB</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + tspan child span.
  ASSERT_THAT(computed->spans, SizeIs(2));

  auto& span = computed->spans[1];
  // dxList[0] now holds the span-start value (was previously cleared).
  EXPECT_THAT(span.dxList,
              testing::ElementsAre(OptionalLengthValueIs(5.0), OptionalLengthValueIs(10.0)));
  EXPECT_THAT(span.dyList,
              testing::ElementsAre(OptionalLengthValueIs(2.0), OptionalLengthValueIs(4.0)));
}

TEST_F(TextSystemTest, RootDxDyBecomesScalarStartPosition) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" dx="33" dy="100">Text</text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(1));

  const auto& span = computed->spans[0];
  // dxList[0]/dyList[0] now hold the span-start values (no longer cleared).
  EXPECT_THAT(span.dxList, testing::ElementsAre(OptionalLengthValueIs(33.0), testing::_, testing::_,
                                                testing::_));
  EXPECT_THAT(span.dyList, testing::ElementsAre(OptionalLengthValueIs(100.0), testing::_,
                                                testing::_, testing::_));
}

// --- Rotation ---

TEST_F(TextSystemTest, RotateAttribute) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><tspan rotate="45 90">AB</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + tspan child span.
  ASSERT_THAT(computed->spans, SizeIs(2));

  auto& span = computed->spans[1];
  EXPECT_THAT(span.rotateList,
              testing::ElementsAre(testing::DoubleEq(45.0), testing::DoubleEq(90.0)));
}

// --- Empty text element ---

TEST_F(TextSystemTest, EmptyTextElement) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <text id="t" x="10" y="20"></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // The root <text> element itself produces a single span even when empty.
  EXPECT_THAT(computed->spans, testing::ElementsAre(TextSpanTextIs("")));
}

// --- Multiple tspan with individual positioning ---

TEST_F(TextSystemTest, MultipleTspanWithPositioning) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><tspan x="10" y="20">A</tspan><tspan x="30" y="40">B</tspan><tspan x="50" y="60">C</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + 3 tspan children.
  ASSERT_THAT(computed->spans, SizeIs(4));

  EXPECT_THAT(computed->spans[1].xList, testing::ElementsAre(OptionalLengthValueIs(10.0)));
  EXPECT_THAT(computed->spans[1].yList, testing::ElementsAre(OptionalLengthValueIs(20.0)));
  EXPECT_THAT(computed->spans[2].xList, testing::ElementsAre(OptionalLengthValueIs(30.0)));
  EXPECT_THAT(computed->spans[2].yList, testing::ElementsAre(OptionalLengthValueIs(40.0)));
  EXPECT_THAT(computed->spans[3].xList, testing::ElementsAre(OptionalLengthValueIs(50.0)));
  EXPECT_THAT(computed->spans[3].yList, testing::ElementsAre(OptionalLengthValueIs(60.0)));
}

// --- textPath reference ---

TEST_F(TextSystemTest, TextPathReference) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="p" d="M 10 80 C 40 10, 65 10, 95 80"/>
      </defs>
      <text id="t"><textPath href="#p">Along the path</textPath></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + textPath child span.
  ASSERT_THAT(computed->spans, SizeIs(2));

  // The textPath span should have a path spline attached.
  EXPECT_TRUE(computed->spans[1].pathSpline.has_value());
}

// --- textPath with startOffset ---

TEST_F(TextSystemTest, TextPathWithStartOffset) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="p" d="M 0 0 L 100 0"/>
      </defs>
      <text id="t"><textPath href="#p" startOffset="50%">Offset text</textPath></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + textPath child span.
  ASSERT_THAT(computed->spans, SizeIs(2));

  // 50% of a 100-unit path should be ~50.
  EXPECT_TRUE(computed->spans[1].pathSpline.has_value());
  EXPECT_NEAR(computed->spans[1].pathStartOffset, 50.0, 1.0);
}

TEST_F(TextSystemTest, TextPathWithAbsoluteStartOffsetAndTransform) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  ParseWarningSink parseSink;
  auto maybeResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="p" d="M 0 0 L 100 0" transform="translate(5 7)"/>
      </defs>
      <text id="t"><textPath href="#p" startOffset="10">Offset text</textPath></text>
    </svg>
  )svg",
                                                 parseSink, options);
  ASSERT_THAT(maybeResult, NoParseError());
  auto document = std::move(maybeResult).result();

  Registry& registry = document.registry();
  auto pathEntity = document.querySelector("#p")->unsafeEntityHandle().entity();
  registry.emplace_or_replace<ComputedLocalTransformComponent>(
      pathEntity, Transform2d::Translate({5, 7}), CssTransform(Transform2d::Translate({5, 7})),
      Vector2d::Zero());
  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  TextSystem().instantiateAllComputedComponents(registry, warningSink);

  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(2));
  ASSERT_TRUE(computed->spans[1].pathSpline.has_value());
  EXPECT_THAT(computed->spans[1].pathSpline->points(),
              testing::ElementsAre(Vector2d(5, 7), Vector2d(105, 7)));
  EXPECT_DOUBLE_EQ(computed->spans[1].pathStartOffset, 10.0);
}

TEST_F(TextSystemTest, TextPathTransformsPercentageAndAbsoluteOffsetsInTextCoordinates) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <defs>
        <g transform="translate(50 40)">
          <g transform="scale(2)">
            <path id="p" d="M 0 0 L 20 0" transform="matrix(0 2 -3 0 0 0)"
                  transform-origin="10px 0"/>
          </g>
        </g>
      </defs>
      <g transform="translate(10 5)">
        <text id="percent" transform="translate(5 15)"><textPath href="#p"
          startOffset="50%">AB</textPath></text>
        <text id="absolute" transform="translate(5 15)"><textPath href="#p"
          startOffset="10">AB</textPath></text>
      </g>
    </svg>
  )svg");

  Registry& registry = document.registry();
  const auto percentEntity = document.querySelector("#percent")->unsafeEntityHandle().entity();
  const auto absoluteEntity = document.querySelector("#absolute")->unsafeEntityHandle().entity();
  const auto* percent = registry.try_get<ComputedTextComponent>(percentEntity);
  const auto* absolute = registry.try_get<ComputedTextComponent>(absoluteEntity);
  ASSERT_NE(percent, nullptr);
  ASSERT_NE(absolute, nullptr);
  ASSERT_THAT(percent->spans, SizeIs(2));
  ASSERT_THAT(absolute->spans, SizeIs(2));
  ASSERT_TRUE(percent->spans[1].pathSpline.has_value());
  ASSERT_TRUE(absolute->spans[1].pathSpline.has_value());

  EXPECT_THAT(percent->spans[1].pathSpline->points(),
              testing::ElementsAre(Vector2Near(10.0, -20.0), Vector2Near(10.0, 20.0)));
  EXPECT_THAT(absolute->spans[1].pathSpline->points(),
              testing::ElementsAre(Vector2Near(10.0, -20.0), Vector2Near(10.0, 20.0)));
  EXPECT_THAT(percent->spans[1].pathStartOffset, testing::DoubleEq(20.0));
  EXPECT_THAT(absolute->spans[1].pathStartOffset, testing::DoubleEq(10.0));
}

TEST_F(TextSystemTest, TextPathTransformOriginCenterResolvesAgainstNonzeroViewBox) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="10 20 200 100">
      <defs>
        <path id="p" d="M 100 70 L 120 70" transform="matrix(0 1 -1 0 0 0)"
              transform-origin="center"/>
      </defs>
      <text id="t"><textPath href="#p">AB</textPath></text>
    </svg>
  )svg");

  Registry& registry = document.registry();
  const auto textEntity = document.querySelector("#t")->entity();
  const auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(2));
  ASSERT_TRUE(computed->spans[1].pathSpline.has_value());

  // CSS Transforms 1 `transform-box: view-box` anchors the reference box at user-space (0, 0)
  // with the 200x100 viewBox size, so `transform-origin: center` resolves to (100, 50) rather
  // than offsetting by the viewBox min-x/min-y (10, 20). Rotating (100, 70)-(120, 70) by +90 deg
  // around (100, 50) maps it to (80, 50)-(80, 70).
  EXPECT_THAT(computed->spans[1].pathSpline->points(),
              testing::ElementsAre(Vector2Near(80.0, 50.0), Vector2Near(80.0, 70.0)));
}

TEST_F(TextSystemTest, TextPathUsesSplineOverrideWhenComputedPathMissing) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  ParseWarningSink parseSink;
  auto maybeResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="p"/>
      </defs>
      <text id="t"><textPath href="#p">Spline override</textPath></text>
    </svg>
  )svg",
                                                 parseSink, options);
  ASSERT_THAT(maybeResult, NoParseError());
  auto document = std::move(maybeResult).result();

  auto pathEntity = document.querySelector("#p")->unsafeEntityHandle().entity();
  Registry& registry = document.registry();
  Path spline = PathBuilder().moveTo(Vector2d(1, 2)).lineTo(Vector2d(3, 4)).build();
  registry.get<PathComponent>(pathEntity).splineOverride = spline;

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  TextSystem().instantiateAllComputedComponents(registry, warningSink);

  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(2));
  ASSERT_TRUE(computed->spans[1].pathSpline.has_value());
  EXPECT_THAT(computed->spans[1].pathSpline->points(),
              testing::ElementsAre(Vector2d(1, 2), Vector2d(3, 4)));
}

TEST_F(TextSystemTest, TextPathWithInvalidReferenceMarksFailure) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath href="#missing">Missing path</textPath></text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(2));
  EXPECT_FALSE(computed->spans[1].pathSpline.has_value());
  EXPECT_TRUE(computed->spans[1].textPathFailed);
}

TEST_F(TextSystemTest, TextPathWithEmptyReferencedPathMarksFailure) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p"/></defs>
      <text id="t"><textPath href="#p">Empty path</textPath></text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(2));
  EXPECT_FALSE(computed->spans[1].pathSpline.has_value());
  EXPECT_TRUE(computed->spans[1].textPathFailed);
}

// --- textPath geometry sources: inline `path`, precedence, and shape references ---

TEST_F(TextSystemTest, TextPathInlinePathAttributeSuppliesGeometry) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath path="M 10 20 L 110 20">Inline</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_FALSE(span.textPathFailed);
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(10.0, 20.0), Vector2Near(110.0, 20.0)));
}

TEST_F(TextSystemTest, TextPathInlinePathTakesPrecedenceOverHref) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p" d="M 0 0 L 5 0"/></defs>
      <text id="t"><textPath path="M 10 20 L 110 20" href="#p">Inline wins</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(10.0, 20.0), Vector2Near(110.0, 20.0)));
}

TEST_F(TextSystemTest, TextPathInvalidInlinePathFallsBackToHref) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p" d="M 0 0 L 40 0"/></defs>
      <text id="t"><textPath path="q" href="#p">Fallback</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_FALSE(span.textPathFailed);
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(0.0, 0.0), Vector2Near(40.0, 0.0)));
}

TEST_F(TextSystemTest, TextPathPartiallyValidInlinePathKeepsItsPrefixAndIgnoresHref) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p" d="M 0 0 L 40 0"/></defs>
      <text id="t"><textPath path="M 0 0 L 10 0 q" href="#p">Prefix</textPath></text>
    </svg>
  )svg");

  // Path data is parsed up to but not including the command holding the first error, per SVG 2
  // error handling, so `path` still yields geometry here and `href` is not consulted. Only a
  // value that yields no subpath at all falls back.
  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(0.0, 0.0), Vector2Near(10.0, 0.0)));
}

TEST_F(TextSystemTest, TextPathInvalidInlinePathWithoutHrefFails) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath path="q">No geometry</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  EXPECT_FALSE(span.pathSpline.has_value());
  // An element with no usable geometry source is treated as absent, matching an empty `href`.
  EXPECT_TRUE(span.hidden);
}

TEST_F(TextSystemTest, TextPathHrefToRectUsesShapeEquivalentPath) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect id="r" x="40" y="50" width="120" height="60"/>
      <text id="t"><textPath href="#r">On a rect</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_FALSE(span.textPathFailed);
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(40.0, 50.0), Vector2Near(160.0, 50.0),
                                   Vector2Near(160.0, 110.0), Vector2Near(40.0, 110.0)));
  EXPECT_THAT(span.pathSpline->commands(),
              testing::ElementsAre(
                  PathCommandVerbIs(Path::Verb::MoveTo), PathCommandVerbIs(Path::Verb::LineTo),
                  PathCommandVerbIs(Path::Verb::LineTo), PathCommandVerbIs(Path::Verb::LineTo),
                  PathCommandVerbIs(Path::Verb::ClosePath)));
}

TEST_F(TextSystemTest, TextPathHrefToCircleUsesShapeEquivalentPath) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <circle id="c" cx="100" cy="100" r="50"/>
      <text id="t"><textPath href="#c">On a circle</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathSpline->bounds(), BoxEq(Vector2Near(50.0, 50.0), Vector2Near(150.0, 150.0)));
}

TEST_F(TextSystemTest, TextPathSelfReferencingHrefFails) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath id="tp" href="#tp">Self reference</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  EXPECT_FALSE(span.pathSpline.has_value());
  EXPECT_TRUE(span.textPathFailed);
}

// --- textPath layout options: side ---

TEST_F(TextSystemTest, TextPathSideLeftKeepsTravelDirection) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p" d="M 0 0 L 100 0"/></defs>
      <text id="t"><textPath href="#p" side="left">Left</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(0.0, 0.0), Vector2Near(100.0, 0.0)));
}

TEST_F(TextSystemTest, TextPathSideRightReversesTravelDirection) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p" d="M 0 0 L 100 0"/></defs>
      <text id="t"><textPath href="#p" side="right">Right</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(100.0, 0.0), Vector2Near(0.0, 0.0)));
}

TEST_F(TextSystemTest, TextPathSideRightMeasuresStartOffsetFromTheOriginalEnd) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p" d="M 0 0 L 100 0"/></defs>
      <text id="t"><textPath href="#p" side="right" startOffset="30">Right</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathStartOffset, testing::DoubleEq(30.0));

  const Path::PointOnPath start = span.pathSpline->pointAtArcLength(span.pathStartOffset);
  ASSERT_TRUE(start.valid);
  EXPECT_THAT(start.point, Vector2Near(70.0, 0.0));
}

TEST_F(TextSystemTest, TextPathSideRightAppliesToInlinePathGeometry) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath path="M 0 0 L 100 0" side="right">Right</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathSpline->points(),
              testing::ElementsAre(Vector2Near(100.0, 0.0), Vector2Near(0.0, 0.0)));
}

TEST_F(TextSystemTest, TextPathMethodPropagatesToComputedSpan) {
  SVGDocument document = ParseAndCompute(R"(<svg xmlns="http://www.w3.org/2000/svg">
      <text id="t"><textPath path="M0 0H100" method="stretch">A</textPath></text></svg>)");

  const auto& span = TextPathSpanOf(document, "#t");
  EXPECT_EQ(span.textPathMethod, TextPathMethod::Stretch);
}

TEST_F(TextSystemTest, TextPathInlinePathWithModerateCoordinatesResolvesPercentOffset) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath path="M 0 0 L 1000000 0" startOffset="25%">Long</textPath></text>
    </svg>
  )svg");

  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathStartOffset, testing::DoubleEq(250000.0));
}

TEST_F(TextSystemTest, TextPathInlinePathWithHugeCoordinatesResolvesWithoutNaN) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath path="M 0 0 C 1e12 1e12 -1e12 1e12 1e12 0"
                             startOffset="50%">Huge</textPath></text>
    </svg>
  )svg");

  // Arc-length measurement refuses a curve it cannot sample within its work budget and reports an
  // infinite length, so the offset stays ordered against every finite distance instead of
  // becoming NaN, and path sampling later rejects it.
  const auto& span = TextPathSpanOf(document, "#t");
  ASSERT_TRUE(span.pathSpline.has_value());
  EXPECT_THAT(span.pathStartOffset, testing::Not(testing::IsNan()));
  EXPECT_THAT(span.pathStartOffset, testing::Gt(0.0));
}

TEST_F(TextSystemTest, MixedTextPathChildrenProduceSeparateSpans) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         viewBox="0 0 200 200">
      <defs>
        <path id="path1" d="M 20 100 C 35 135 85 135 80 100"/>
        <path id="path2" d="M 120 100 C 115 65 165 65 180 100"/>
      </defs>
      <text id="t" x="20" y="60">
        Some
        <textPath xlink:href="#path1">very</textPath>
        <tspan fill="green">long</tspan>
        <textPath xlink:href="#path2">text</textPath>
        .
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  std::vector<std::string> nonEmptyTexts;
  std::vector<bool> nonEmptyOnPath;
  std::vector<bool> nonEmptyHasSource;
  for (const auto& span : computed->spans) {
    if (span.text.empty()) {
      continue;
    }

    nonEmptyTexts.push_back(span.text.str());
    nonEmptyOnPath.push_back(span.pathSpline.has_value());
    nonEmptyHasSource.push_back(span.sourceEntity != entt::null);
  }

  // Whitespace between elements is preserved and collapses to single spaces per SVG §10.15.
  // The leading space of "Some " comes from its trailing whitespace in the first root chunk.
  // Each inter-element boundary produces a " " span from the root element's whitespace chunks.
  EXPECT_THAT(nonEmptyTexts, testing::ElementsAre("Some ", "very", " ", "long", " ", "text", " ."));
  EXPECT_THAT(nonEmptyOnPath, testing::ElementsAre(false, true, false, false, false, true, false));
  // All spans should have a source entity for style resolution.
  EXPECT_THAT(nonEmptyHasSource, testing::ElementsAre(true, true, true, true, true, true, true));
}

TEST_F(TextSystemTest, NestedTextRootIsIgnored) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="outer">Outer<text id="inner">Inner</text>Tail</text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto outerEntity = document.querySelector("#outer")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(outerEntity);
  ASSERT_NE(computed, nullptr);

  std::vector<std::string> nonEmptyTexts;
  for (const auto& span : computed->spans) {
    if (!span.text.empty()) {
      nonEmptyTexts.push_back(span.text.str());
    }
  }

  EXPECT_THAT(nonEmptyTexts, testing::ElementsAre("Outer", "Tail"));
}

TEST_F(TextSystemTest, NonTextChildrenAreIgnoredDuringSpanCollection) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t">Hello<g><rect width="10" height="10"/></g>World</text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  std::vector<std::string> nonEmptyTexts;
  for (const auto& span : computed->spans) {
    if (!span.text.empty()) {
      nonEmptyTexts.push_back(span.text.str());
    }
  }

  EXPECT_THAT(nonEmptyTexts, testing::ElementsAre("Hello", "World"));
}

TEST_F(TextSystemTest, NestedTextPathContentIsHidden) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         viewBox="0 0 200 200">
      <defs>
        <path id="path1" d="M 20 73 C 35 108 85 108 100 73 C 115 38 165 38 180 73"/>
        <path id="path2" d="M 20 127 C 35 162 85 162 100 127 C 115 92 165 92 180 127"/>
      </defs>
      <text id="t" font-size="24">
        <textPath xlink:href="#path1">
          Some long text
          <textPath xlink:href="#path2">Ignored nested path</textPath>
        </textPath>
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  // Per SVG spec, nested <textPath> is invalid. The outer textPath content should be
  // on the path, but the nested textPath content should be hidden entirely.
  std::vector<const ComputedTextComponent::TextSpan*> nonEmptySpans;
  for (const auto& span : computed->spans) {
    if (!span.text.empty()) {
      nonEmptySpans.push_back(&span);
    }
  }

  ASSERT_THAT(nonEmptySpans, testing::SizeIs(testing::Ge(2)));
  // First span "Some long text" should be on path1.
  ASSERT_TRUE(nonEmptySpans[0]->pathSpline.has_value());
  // Nested textPath content "Ignored nested path" should be hidden.
  bool foundNested = false;
  for (const auto& span : computed->spans) {
    if (span.text.str().find("Ignored") != std::string::npos) {
      EXPECT_TRUE(span.hidden) << "Nested textPath content should be hidden";
      foundNested = true;
    }
  }
  EXPECT_TRUE(foundNested) << "Should have found the nested textPath content span";
}

TEST_F(TextSystemTest, TextPathTspanChildrenProduceSeparatePathSpans) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         viewBox="0 0 200 200">
      <defs>
        <path id="path1" d="M 20 100 C 35 135 85 135 100 100 C 115 65 165 65 180 100"/>
      </defs>
      <text id="t" font-size="24">
        <textPath xlink:href="#path1">
          Some <tspan fill="green" x="10" y="20">long</tspan> text
        </textPath>
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  std::vector<std::string> nonEmptyTexts;
  std::vector<bool> onPath;
  for (const auto& span : computed->spans) {
    if (span.text.empty()) {
      continue;
    }
    nonEmptyTexts.push_back(span.text.str());
    onPath.push_back(span.pathSpline.has_value());
  }

  EXPECT_THAT(nonEmptyTexts, testing::ElementsAre("Some ", "long", " text"));
  EXPECT_THAT(onPath, testing::ElementsAre(true, true, true));
  const auto it = std::find_if(computed->spans.begin(), computed->spans.end(),
                               [](const auto& span) { return span.text.str() == "long"; });
  ASSERT_NE(it, computed->spans.end());
  EXPECT_TRUE(it->hasExplicitX());
  EXPECT_TRUE(it->hasExplicitY());
  EXPECT_DOUBLE_EQ(it->xList[0]->value, 10.0);
  EXPECT_DOUBLE_EQ(it->yList[0]->value, 20.0);
}

TEST_F(TextSystemTest, TextPathWhitespaceAroundTspansIsPreservedInSpans) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink"
         viewBox="0 0 200 200">
      <defs>
        <path id="path1" d="M 20 100 C 35 135 85 135 100 100 C 115 65 165 65 180 100"/>
      </defs>
      <text id="t" font-size="24">
        <textPath xlink:href="#path1">
          Some
          <tspan fill="green" dx="10" dy="20">long</tspan>
          <tspan fill="blue" dx="-5" dy="-20">text</tspan>
        </textPath>
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  std::vector<std::string> nonEmptyTexts;
  std::vector<bool> onPath;
  for (const auto& span : computed->spans) {
    if (span.text.empty()) {
      continue;
    }
    nonEmptyTexts.push_back(span.text.str());
    onPath.push_back(span.pathSpline.has_value());
  }

  EXPECT_THAT(nonEmptyTexts, testing::ElementsAre("Some ", "long", " ", "text"));
  EXPECT_THAT(onPath, testing::ElementsAre(true, true, true, true));
}

// --- UTF-8 multibyte characters ---

TEST_F(TextSystemTest, Utf8MultibyteCounting) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="10 20 30">&#x4F60;&#x597D;!</text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(1));

  // Should have 3 characters (2 CJK + 1 ASCII), so 3 xList entries.
  EXPECT_THAT(computed->spans[0].xList, SizeIs(3));
}

TEST_F(TextSystemTest, CodepointCountingTreatsEmojiAsOneAttributeCharacter) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="10 20 30">&#x1F600;A</text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(1));
  EXPECT_THAT(computed->spans[0].xList, SizeIs(2));
}

TEST_F(TextSystemTest, RotateListStopsWhenGlobalIndicesRunOut) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" rotate="15">AB</text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(1));
  EXPECT_THAT(computed->spans[0].rotateList, testing::ElementsAre(testing::DoubleNear(15.0, 1e-9)));
}

TEST_F(TextSystemTest, InheritedRotateRepeatsAcrossChildSpans) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" rotate="15"><tspan>A</tspan><tspan>BCDE</tspan></text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(3));
  EXPECT_THAT(computed->spans[1].rotateList, testing::ElementsAre(testing::DoubleNear(15.0, 1e-9)));
  EXPECT_THAT(computed->spans[2].rotateList, testing::ElementsAre(testing::DoubleEq(15.0)));
}

TEST_F(TextSystemTest, NestedRotateUsesAncestorSubtreeIndicesAndOverrides) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" rotate="1 2 3 4 5 6 7">A<tspan rotate="10 20 30">B<tspan>C</tspan><tspan rotate="90">D</tspan>E</tspan>F<tspan>G</tspan></text>
    </svg>
  )svg");

  auto* computed =
      document.querySelector("#t")->unsafeEntityHandle().try_get<ComputedTextComponent>();
  ASSERT_THAT(computed, testing::NotNull());
  ASSERT_THAT(computed->spans, SizeIs(7));
  const std::vector<double> expected = {1, 10, 20, 90, 30, 6, 7};
  for (size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    ASSERT_THAT(computed->spans[i].rotateList, testing::Not(IsEmpty()));
    EXPECT_THAT(computed->spans[i].rotateList.front(), testing::DoubleEq(expected[i]));
  }
}

TEST_F(TextSystemTest, TextPathIgnoresOwnRotationAndInheritsEnclosingTextRotation) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <path id="p" d="M0 100H200"/>
      <text id="t" rotate="10 20"><textPath href="#p" rotate="90">AB<tspan>C</tspan></textPath></text>
    </svg>
  )svg");

  auto* computed =
      document.querySelector("#t")->unsafeEntityHandle().try_get<ComputedTextComponent>();
  ASSERT_THAT(computed, testing::NotNull());
  ASSERT_THAT(computed->spans, SizeIs(3));
  EXPECT_THAT(computed->spans[1].rotateList,
              testing::ElementsAre(testing::DoubleEq(10), testing::DoubleEq(20)));
  EXPECT_THAT(computed->spans[2].rotateList, testing::ElementsAre(testing::DoubleEq(20)));
}

TEST_F(TextSystemTest, RotationDoesNotEscapeTextRootIntoGroupingAnchor) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <a rotate="45"><text id="t">A<tspan rotate="10">B<tspan>C</tspan></tspan>D</text></a>
    </svg>
  )svg");

  auto* computed =
      document.querySelector("#t")->unsafeEntityHandle().try_get<ComputedTextComponent>();
  ASSERT_THAT(computed, testing::NotNull());
  ASSERT_THAT(computed->spans, SizeIs(4));
  EXPECT_THAT(computed->spans[0].rotateList, IsEmpty());
  EXPECT_THAT(computed->spans[1].rotateList, testing::ElementsAre(testing::DoubleEq(10)));
  EXPECT_THAT(computed->spans[2].rotateList, testing::ElementsAre(testing::DoubleEq(10)));
  EXPECT_THAT(computed->spans[3].rotateList, IsEmpty());
}

TEST_F(TextSystemTest, RotationInsideTextAnchorUsesTextRootAndNestedOverrides) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <a rotate="45"><text id="t" rotate="15"><a>A<tspan rotate="30">B</tspan>C</a><tspan>D</tspan></text></a>
    </svg>
  )svg");

  auto* computed =
      document.querySelector("#t")->unsafeEntityHandle().try_get<ComputedTextComponent>();
  ASSERT_THAT(computed, testing::NotNull());
  ASSERT_THAT(computed->spans, SizeIs(5));
  const std::vector<double> expected = {15, 15, 30, 15, 15};
  for (size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_THAT(computed->spans[i].rotateList,
                testing::ElementsAre(testing::DoubleEq(expected[i])));
  }
}

TEST_F(TextSystemTest, PositioningAttributesUseCodepointsAcrossTransparentSpans) {
  struct Case {
    const char* name;
    const char* prefix;
    double nestedPosition;
    double continuationPosition;
  };
  const Case cases[] = {
      {"supplementary", "&#x1F600;", 20, 30},
      {"BMP", "&#xE9;", 20, 30},
      {"combining", "A&#x301;", 30, 40},
      {"joiner", "A&#x200D;B", 40, 50},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.name);
    const std::string markup =
        std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><text id="t"
          x="10 20 30 40 50 60" y="11 21 31 41 51 61" dx="1 2 3 4 5 6"
          dy="7 8 9 10 11 12" rotate="10 20 30 40 50 60">)svg") +
        test.prefix + "<tspan>A</tspan>B</text></svg>";
    auto document = ParseAndCompute(markup);
    const auto* computed =
        document.querySelector("#t")->unsafeEntityHandle().try_get<ComputedTextComponent>();
    ASSERT_THAT(computed, testing::NotNull());
    ASSERT_THAT(computed->spans, SizeIs(3));
    for (const auto [index, position] :
         {std::pair{1u, test.nestedPosition}, std::pair{2u, test.continuationPosition}}) {
      SCOPED_TRACE(index);
      const auto& span = computed->spans[index];
      EXPECT_THAT(span.xList, testing::ElementsAre(OptionalLengthValueIs(position)));
      EXPECT_THAT(span.yList, testing::ElementsAre(OptionalLengthValueIs(position + 1)));
      EXPECT_THAT(span.dxList, testing::ElementsAre(OptionalLengthValueIs(position / 10)));
      EXPECT_THAT(span.dyList, testing::ElementsAre(OptionalLengthValueIs(position / 10 + 6)));
      EXPECT_THAT(span.rotateList, testing::ElementsAre(testing::DoubleEq(position)));
    }
  }
}

TEST_F(TextSystemTest, PositioningAttributesIgnoreGroupingAncestorsOutsideText) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <a x="10 20 30" y="11 21 31" dx="1 2 3" dy="7 8 9" rotate="45">
        <text id="t">A<tspan>B</tspan>C</text>
      </a>
    </svg>
  )svg");
  const auto* computed =
      document.querySelector("#t")->unsafeEntityHandle().try_get<ComputedTextComponent>();
  ASSERT_THAT(computed, testing::NotNull());
  ASSERT_THAT(computed->spans, SizeIs(3));
  for (const auto& span : computed->spans) {
    EXPECT_THAT(span.xList, testing::ElementsAre(NoLengthValue()));
    EXPECT_THAT(span.yList, testing::ElementsAre(NoLengthValue()));
    EXPECT_THAT(span.dxList, testing::ElementsAre(NoLengthValue()));
    EXPECT_THAT(span.dyList, testing::ElementsAre(NoLengthValue()));
    EXPECT_THAT(span.rotateList, IsEmpty());
  }
}

TEST_F(TextSystemTest, PositioningAttributesIgnoreUnsupportedTextPathFields) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <path id="p" d="M0 100H200"/>
      <text id="t" x="10 20 30" y="11 21 31" dx="1 2 3" dy="7 8 9" rotate="10 20 30"><textPath href="#p" x="900 901 902" y="800 801 802" dx="700 701 702"
                  dy="600 601 602" rotate="500 501 502">A<tspan>B</tspan>C</textPath></text>
    </svg>
  )svg");
  const auto* computed =
      document.querySelector("#t")->unsafeEntityHandle().try_get<ComputedTextComponent>();
  ASSERT_THAT(computed, testing::NotNull());
  ASSERT_THAT(computed->spans, SizeIs(4));
  for (size_t index = 1; index < 4; ++index) {
    SCOPED_TRACE(index);
    const auto& span = computed->spans[index];
    EXPECT_THAT(span.xList, testing::ElementsAre(OptionalLengthValueIs(index * 10)));
    EXPECT_THAT(span.yList, testing::ElementsAre(OptionalLengthValueIs(index * 10 + 1)));
    EXPECT_THAT(span.dxList, testing::ElementsAre(OptionalLengthValueIs(index)));
    EXPECT_THAT(span.dyList, testing::ElementsAre(OptionalLengthValueIs(index + 6)));
    EXPECT_THAT(span.rotateList, testing::ElementsAre(testing::DoubleEq(index * 10)));
  }
}

TEST_F(TextSystemTest, MalformedUtf8ReplacementConsumesOnePositioningIndex) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><text id="t" x="10 20 30"
      y="11 21 31" dx="1 2 3" dy="7 8 9" rotate="10 20 30">X<tspan>A</tspan>B</text></svg>
  )svg");
  auto handle = document.querySelector("#t")->unsafeEntityHandle();
  handle.get<TextComponent>().textChunks[0] = RcString("\x80");
  ParseWarningSink warnings;
  TextSystem().instantiateComputedComponent(handle, warnings);
  const auto& computed = handle.get<ComputedTextComponent>();
  ASSERT_THAT(computed.spans, SizeIs(3));
  for (size_t index = 1; index < 3; ++index) {
    SCOPED_TRACE(index);
    const auto& span = computed.spans[index];
    EXPECT_THAT(span.xList, testing::ElementsAre(OptionalLengthValueIs((index + 1) * 10)));
    EXPECT_THAT(span.yList, testing::ElementsAre(OptionalLengthValueIs((index + 1) * 10 + 1)));
    EXPECT_THAT(span.dxList, testing::ElementsAre(OptionalLengthValueIs(index + 1)));
    EXPECT_THAT(span.dyList, testing::ElementsAre(OptionalLengthValueIs(index + 7)));
    EXPECT_THAT(span.rotateList, testing::ElementsAre(testing::DoubleEq((index + 1) * 10)));
  }
}

TEST_F(TextSystemTest, XmlSpacePreserveKeepsWhitespaceAndInheritance) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" xml:space="preserve"> A
        <tspan>	B </tspan>
      </text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  EXPECT_THAT(computed->spans,
              testing::ElementsAre(TextSpanTextIs(" A         "), TextSpanTextIs(" B "),
                                   TextSpanTextIs("       ")));
}

TEST_F(TextSystemTest, TextPathWithoutHrefIsHidden) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t"><textPath>Hidden text</textPath></text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(2));
  EXPECT_TRUE(computed->spans[1].hidden);
  EXPECT_FALSE(computed->spans[1].textPathFailed);
}

TEST_F(TextSystemTest, TextPathNestedUnderTspanMarksFailure) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs><path id="p" d="M 0 0 L 10 0"/></defs>
      <text id="t"><tspan><textPath href="#p">bad</textPath></tspan></text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  bool foundFailedNestedTextPath = false;
  for (const auto& span : computed->spans) {
    if (span.text == "bad") {
      EXPECT_FALSE(span.pathSpline.has_value());
      foundFailedNestedTextPath = true;
    }
  }
  EXPECT_TRUE(foundFailedNestedTextPath);
}

TEST_F(TextSystemTest, TextPathTransformAppliesQuadAndCurveCommands) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  ParseWarningSink parseSink;
  auto maybeResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="quad" d="M 0 0 Q 10 5 20 0" transform="translate(1 2)"/>
        <path id="curve" d="M 0 0 C 10 5 15 10 20 0" transform="translate(3 4)"/>
      </defs>
      <text id="t">
        <textPath href="#quad">Q</textPath>
        <textPath href="#curve">C</textPath>
      </text>
    </svg>
  )svg",
                                                 parseSink, options);
  ASSERT_THAT(maybeResult, NoParseError());
  auto document = std::move(maybeResult).result();

  Registry& registry = document.registry();
  auto quadEntity = document.querySelector("#quad")->unsafeEntityHandle().entity();
  auto curveEntity = document.querySelector("#curve")->unsafeEntityHandle().entity();
  registry.emplace_or_replace<ComputedLocalTransformComponent>(
      quadEntity, Transform2d::Translate({1, 2}), CssTransform(Transform2d::Translate({1, 2})),
      Vector2d::Zero());
  registry.emplace_or_replace<ComputedLocalTransformComponent>(
      curveEntity, Transform2d::Translate({3, 4}), CssTransform(Transform2d::Translate({3, 4})),
      Vector2d::Zero());

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  TextSystem().instantiateAllComputedComponents(registry, warningSink);

  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  std::vector<const ComputedTextComponent::TextSpan*> pathSpans;
  for (const auto& span : computed->spans) {
    if (span.pathSpline.has_value()) {
      pathSpans.push_back(&span);
    }
  }
  ASSERT_THAT(pathSpans, testing::ElementsAre(testing::Pointee(TextSpanTextIs("Q")),
                                              testing::Pointee(TextSpanTextIs("C"))));

  EXPECT_THAT(pathSpans[0]->pathSpline->commands(),
              testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                   PathCommandVerbIs(Path::Verb::QuadTo)));
  EXPECT_THAT(pathSpans[0]->pathSpline->points(),
              testing::ElementsAre(Vector2d(1, 2), Vector2d(11, 7), Vector2d(21, 2)));

  EXPECT_THAT(pathSpans[1]->pathSpline->commands(),
              testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                   PathCommandVerbIs(Path::Verb::CurveTo)));
  EXPECT_THAT(
      pathSpans[1]->pathSpline->points(),
      testing::ElementsAre(Vector2d(3, 4), Vector2d(13, 9), Vector2d(18, 14), Vector2d(23, 4)));
}

TEST_F(TextSystemTest, TextPathTransformAppliesClosePath) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  ParseWarningSink parseSink;
  auto maybeResult = parser::SVGParser::ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <defs>
        <path id="closed" d="M 0 0 L 10 0 Z" transform="translate(2 3)"/>
      </defs>
      <text id="t"><textPath href="#closed">Z</textPath></text>
    </svg>
  )svg",
                                                 parseSink, options);
  ASSERT_THAT(maybeResult, NoParseError());
  auto document = std::move(maybeResult).result();

  Registry& registry = document.registry();
  auto closedEntity = document.querySelector("#closed")->unsafeEntityHandle().entity();
  registry.emplace_or_replace<ComputedLocalTransformComponent>(
      closedEntity, Transform2d::Translate({2, 3}), CssTransform(Transform2d::Translate({2, 3})),
      Vector2d::Zero());

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  TextSystem().instantiateAllComputedComponents(registry, warningSink);

  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  const auto pathSpan = std::find_if(computed->spans.begin(), computed->spans.end(),
                                     [](const auto& span) { return span.pathSpline.has_value(); });
  ASSERT_NE(pathSpan, computed->spans.end());
  ASSERT_TRUE(pathSpan->pathSpline.has_value());
  EXPECT_THAT(pathSpan->pathSpline->points(),
              testing::ElementsAre(Vector2d(2, 3), Vector2d(12, 3)));
  EXPECT_THAT(pathSpan->pathSpline->commands(),
              testing::ElementsAre(PathCommandVerbIs(Path::Verb::MoveTo),
                                   PathCommandVerbIs(Path::Verb::LineTo),
                                   PathCommandVerbIs(Path::Verb::ClosePath)));
}

// --- No warnings for valid text ---

TEST_F(TextSystemTest, NoWarningsForValidText) {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  ParseWarningSink parseSink;
  auto maybeResult = parser::SVGParser::ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <text x="10" y="20">Hello World</text>
    </svg>
  )",
                                                 parseSink, options);
  ASSERT_TRUE(maybeResult.hasResult());
  auto document = std::move(maybeResult).result();

  auto& registry = document.registry();
  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(registry, warningSink);
  TextSystem().instantiateAllComputedComponents(registry, warningSink);

  EXPECT_FALSE(warningSink.hasWarnings());
}

// --- List-only positioning (no scalar fields) ---

TEST_F(TextSystemTest, ListOnlyPositioning) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <text id="t" x="10" y="20">Hello</text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(1));

  const auto& span = computed->spans[0];
  // xList[0] and yList[0] hold the span-start position.
  EXPECT_THAT(span.xList, testing::ElementsAre(OptionalLengthValueIs(10.0), NoLengthValue(),
                                               NoLengthValue(), NoLengthValue(), NoLengthValue()));
  EXPECT_THAT(span.yList, testing::ElementsAre(OptionalLengthValueIs(20.0), NoLengthValue(),
                                               NoLengthValue(), NoLengthValue(), NoLengthValue()));
  EXPECT_TRUE(span.startsNewChunk);
}

// --- No double-application of dx ---

TEST_F(TextSystemTest, NoDoubleApplication) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" dx="5">A</text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  ASSERT_THAT(computed->spans, SizeIs(1));

  const auto& span = computed->spans[0];
  // dx should appear exactly once in dxList[0], not in a separate scalar field.
  EXPECT_THAT(span.dxList, testing::ElementsAre(OptionalLengthValueIs(5.0)));
}

// --- Child tspan preserves dyList[0] ---

TEST_F(TextSystemTest, ChildTspanPreservesListZero) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="10" y="20"><tspan dy="7">A</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + tspan child span.
  ASSERT_THAT(computed->spans, SizeIs(2));

  // The tspan's dyList[0] should retain dy=7 (not be cleared).
  const auto& span = computed->spans[1];
  EXPECT_THAT(span.dyList, testing::ElementsAre(OptionalLengthValueIs(7.0)));
}

// --- startsNewChunk flag ---

TEST_F(TextSystemTest, ChunkStartsAtAddressableCharacterWithResolvedPosition) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <text id="t" x="10" y="20"><tspan>Continuation</tspan><tspan x="50">NewChunk</tspan></text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  // Root span + 2 tspan children.
  ASSERT_THAT(computed->spans, SizeIs(3));

  std::vector<bool> startsNewChunk;
  for (const auto& span : computed->spans) {
    startsNewChunk.push_back(span.startsNewChunk);
  }
  EXPECT_THAT(startsNewChunk, testing::ElementsAre(false, true, true));
}

// --- display:none + rotate ---

TEST_F(TextSystemTest, DisplayNoneConsumesRotateIndices) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" font-size="64">
      <text id="t" x="28" y="100" rotate="10 30 50 70">
        T<tspan display="none">ex</tspan>t
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);

  // Collect non-empty spans and their properties.
  std::vector<std::string> texts;
  std::vector<bool> hiddenFlags;
  std::vector<SmallVector<double, 1>> rotateLists;
  for (const auto& span : computed->spans) {
    if (span.text.empty()) {
      continue;
    }
    texts.push_back(span.text.str());
    hiddenFlags.push_back(span.hidden);
    rotateLists.push_back(span.rotateList);
  }

  EXPECT_THAT(texts, testing::ElementsAre("T", "ex", "t"));
  EXPECT_THAT(hiddenFlags, testing::ElementsAre(false, true, false));

  // "T" is the root's first chunk -> gets the full rotate list [10,30,50,70].
  // "ex" is hidden (display:none) - does NOT consume attribute indices.
  // The hidden span has no rotate values (skips character counting entirely).
  // "t" is root continuation at globalCharIndex=1 (hidden chars skipped) -> rotate[1]=30.
  EXPECT_THAT(
      rotateLists,
      testing::ElementsAre(testing::ElementsAre(testing::DoubleEq(10.0), testing::DoubleEq(30.0),
                                                testing::DoubleEq(50.0), testing::DoubleEq(70.0)),
                           IsEmpty(), testing::ElementsAre(testing::DoubleEq(30.0))));
}

// --- Whitespace normalization tests ---

// Space after </tspan> must be preserved in the raw textChunks and in the composed text.
TEST_F(TextSystemTest, WhitespaceTspanBoundarySpace) {
  auto document = ParseAndCompute(
      "<svg xmlns='http://www.w3.org/2000/svg'>"
      "<text id='t'>Some <tspan>long</tspan> text</text>"
      "</svg>");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();

  auto& textComp = registry.get<TextComponent>(textEntity);
  std::vector<std::string> textChunks;
  textChunks.reserve(textComp.textChunks.size());
  for (const auto& textChunk : textComp.textChunks) {
    textChunks.push_back(textChunk.str());
  }
  EXPECT_THAT(textChunks, testing::ElementsAre("Some ", " text"));

  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  std::string concatenated;
  for (const auto& span : computed->spans) {
    concatenated += span.text.str();
  }
  EXPECT_EQ(concatenated, "Some long text");
}

// Inter-tspan spacing with indented markup (newlines collapse to spaces).
TEST_F(TextSystemTest, WhitespaceInterTspanSpacing) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="t" x="34" y="100">
        Some
        <tspan>long</tspan>
        text
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  std::string concatenated;
  for (const auto& span : computed->spans) {
    concatenated += span.text.str();
  }
  EXPECT_EQ(concatenated, "Some long text");
}

// xml:space="preserve" tspan inside default text preserves all spaces.
TEST_F(TextSystemTest, WhitespacePreserveLeadingSpaces) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="t" x="20" y="95">
        <tspan xml:space="preserve">         Text</tspan>
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  std::string concatenated;
  for (const auto& span : computed->spans) {
    concatenated += span.text.str();
  }
  EXPECT_EQ(concatenated, "         Text");
}

// Mixed xml:space: default root with preserve tspan.
// Per SVG spec: default space following any space (including preserve) is removed.
TEST_F(TextSystemTest, WhitespaceDefaultRootPreserveTspan) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="t" x="20" y="100">
        Text  <tspan xml:space="preserve">  Text  </tspan>  Text
      </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  std::string concatenated;
  for (const auto& span : computed->spans) {
    concatenated += span.text.str();
  }
  EXPECT_EQ(concatenated, "Text   Text  Text");
}

// Mixed xml:space: preserve root with default tspan.
TEST_F(TextSystemTest, WhitespacePreserveRootDefaultTspan) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <text id="t" x="10" y="100" xml:space="preserve">  Text  <tspan xml:space="default">  Text  </tspan>  Text  </text>
    </svg>
  )");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  std::string concatenated;
  for (const auto& span : computed->spans) {
    concatenated += span.text.str();
  }
  EXPECT_EQ(concatenated, "  Text  Text   Text  ");
}

// Gradient-filled tspan preserves spaces at boundaries.
TEST_F(TextSystemTest, WhitespaceGradientTspan) {
  auto document = ParseAndCompute(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="lg1">
        <stop offset="0" stop-color="white"/>
        <stop offset="1" stop-color="green"/>
      </linearGradient>
      <text id="t" x="20" y="100">
        Some <tspan fill="url(#lg1)">long</tspan> text
      </text>
    </svg>
  )svg");

  auto& registry = document.registry();
  auto textEntity = document.querySelector("#t")->unsafeEntityHandle().entity();
  auto* computed = registry.try_get<ComputedTextComponent>(textEntity);
  ASSERT_NE(computed, nullptr);
  std::string concatenated;
  for (const auto& span : computed->spans) {
    concatenated += span.text.str();
  }
  EXPECT_EQ(concatenated, "Some long text");
}

TEST_F(TextSystemTest, CssWhiteSpaceNormalizesAllScalarModes) {
  const std::pair<const char*, const char*> cases[] = {
      {"normal", "A B C"},
      {"nowrap", "A B C"},
      {"pre", "  A  B\t\n C  "},
      {"pre-wrap", "  A  B\t\n C  "},
      {"break-spaces", "  A  B\t\n C  "},
      {"pre-line", "A B\nC"},
  };
  for (const auto& [mode, expected] : cases) {
    SCOPED_TRACE(mode);
    auto document = ParseAndCompute(
        std::string("<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t' style='white-space:") +
        mode + "'>  A  B\t\n C  </text></svg>");
    const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
    EXPECT_THAT(document.registry().get<ComputedTextComponent>(entity).spans,
                testing::ElementsAre(TextSpanTextIs(expected)));
  }
}

TEST_F(TextSystemTest, CssWhiteSpaceCascadeOverridesLegacySpace) {
  auto document = ParseAndCompute(R"(<svg xmlns='http://www.w3.org/2000/svg' xml:space="preserve">
    <style>g { white-space: pre } .collapsed { white-space: normal !important }</style>
    <g><text id="t" xml:space="default">  A <tspan class="collapsed" style="white-space:pre">  B  </tspan> C  </text></g>
  </svg>)");
  const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
  EXPECT_THAT(
      document.registry().get<ComputedTextComponent>(entity).spans,
      testing::ElementsAre(TextSpanTextIs("  A "), TextSpanTextIs("B "), TextSpanTextIs(" C  ")));
}

TEST_F(TextSystemTest, CssWhiteSpaceWideKeywordsOverrideLegacySpace) {
  for (const char* value : {"normal", "initial", "unset", "inherit"}) {
    SCOPED_TRACE(value);
    auto document = ParseAndCompute(
        std::string(
            "<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t' xml:space='preserve' ") +
        "style='white-space:" + value + "'>  A   B  </text></svg>");
    const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
    EXPECT_THAT(document.registry().get<ComputedTextComponent>(entity).spans,
                testing::ElementsAre(TextSpanTextIs("A B")));
  }
}

TEST_F(TextSystemTest, CssWhiteSpacePreLineTrimsAcrossSpans) {
  auto document = ParseAndCompute(
      "<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t' white-space='pre-line'> A <tspan> \n "
      "</tspan> B </text></svg>");
  const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
  std::string contents;
  for (const auto& span : document.registry().get<ComputedTextComponent>(entity).spans) {
    contents += span.text.str();
  }
  EXPECT_THAT(contents, Eq("A\nB"));
}

TEST_F(TextSystemTest, CssWhiteSpaceNormalizesCarriageReturns) {
  auto document = ParseAndCompute(
      "<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t' "
      "white-space='pre'>A\r\nB\rC</text></svg>");
  const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
  EXPECT_THAT(document.registry().get<ComputedTextComponent>(entity).spans,
              testing::ElementsAre(TextSpanTextIs("A\nB\nC")));
}

TEST_F(TextSystemTest, CssWhiteSpacePreservesSupplementaryPositioningIndices) {
  auto document = ParseAndCompute(
      "<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t' white-space='pre' x='1 2 3 4'>"
      "\xf0\x9f\x98\x80\t\nB</text></svg>");
  const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& spans = document.registry().get<ComputedTextComponent>(entity).spans;
  ASSERT_THAT(spans, SizeIs(1));
  EXPECT_THAT(spans[0].xList,
              testing::ElementsAre(OptionalLengthValueIs(1), OptionalLengthValueIs(2),
                                   OptionalLengthValueIs(3), OptionalLengthValueIs(4)));
}

TEST_F(TextSystemTest, CssWhiteSpaceRecomputesAfterStyleMutation) {
  auto document = ParseAndCompute(
      "<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t'>  A   B  </text></svg>");
  auto text = document.querySelector("#t").value();
  text.setAttribute("style", "white-space:pre");
  ParseWarningSink warnings;
  StyleSystem().computeAllStyles(document.registry(), warnings);
  TextSystem().instantiateAllComputedComponents(document.registry(), warnings);
  EXPECT_THAT(
      document.registry().get<ComputedTextComponent>(text.unsafeEntityHandle().entity()).spans,
      testing::ElementsAre(TextSpanTextIs("  A   B  ")));
}

TEST_F(TextSystemTest, CssWhiteSpaceRecordsCommonAncestorBoundaryPolicy) {
  auto document = ParseAndCompute(
      "<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t' white-space='nowrap'><tspan "
      "white-space='normal'>A </tspan>B</text></svg>");
  const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& spans = document.registry().get<ComputedTextComponent>(entity).spans;
  ASSERT_THAT(spans, SizeIs(3));
  EXPECT_THAT(spans[1].boundaryWhiteSpace, testing::Optional(WhiteSpace::Nowrap));
}

TEST_F(TextSystemTest, CssWhiteSpaceCollapsesAfterPreservedBreak) {
  auto document = ParseAndCompute(
      "<svg xmlns=\'http://www.w3.org/2000/svg\'><text id='t'><tspan white-space='pre'>A\n</tspan>"
      "  B</text></svg>");
  const auto entity = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& spans = document.registry().get<ComputedTextComponent>(entity).spans;
  EXPECT_THAT(spans,
              testing::ElementsAre(TextSpanTextIs(""), TextSpanTextIs("A\n"), TextSpanTextIs("B")));
}

TEST_F(TextSystemTest, PositionListsResolvePerCharacterAcrossNestedSpans) {
  auto document = ParseAndCompute(
      "<svg xmlns='http://www.w3.org/2000/svg'><text id='t' x='1 2 3 4 5 6'>"
      "<tspan id='a' x='10'>AB</tspan><tspan id='b'>CD<tspan id='c' x='20'>EF</tspan></tspan>G"
      "</text></svg>");
  const auto entityOf = [&](std::string_view selector) {
    return document.querySelector(selector)->unsafeEntityHandle().entity();
  };
  const Entity text = entityOf("#t");
  const auto& spans = document.registry().get<ComputedTextComponent>(text).spans;
  ASSERT_THAT(spans,
              testing::ElementsAre(TextSpanTextIs(""), TextSpanTextIs("AB"), TextSpanTextIs("CD"),
                                   TextSpanTextIs("EF"), TextSpanTextIs("G")));

  // Each character takes the nearest ancestor list that still has an entry at that ancestor's
  // running character offset, so one span can mix owners.
  EXPECT_THAT(spans[1].xList,
              testing::ElementsAre(OptionalLengthValueIs(10.0), OptionalLengthValueIs(2.0)));
  EXPECT_THAT(spans[1].xListOwners, testing::ElementsAre(entityOf("#a"), text));
  EXPECT_THAT(spans[2].xList,
              testing::ElementsAre(OptionalLengthValueIs(3.0), OptionalLengthValueIs(4.0)));
  EXPECT_THAT(spans[2].xListOwners, testing::ElementsAre(text, text));
  EXPECT_THAT(spans[3].xList,
              testing::ElementsAre(OptionalLengthValueIs(20.0), OptionalLengthValueIs(6.0)));
  EXPECT_THAT(spans[3].xListOwners, testing::ElementsAre(entityOf("#c"), text));
  EXPECT_THAT(spans[4].xList, testing::ElementsAre(NoLengthValue()));
  EXPECT_THAT(spans[4].xListOwners, testing::ElementsAre(Entity(entt::null)));
}

TEST_F(TextSystemTest, SpanPositioningProbesAreLinearInCharactersAndAncestors) {
  constexpr size_t kDepth = 100;
  constexpr size_t kLeafChars = 2000;

  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><text id='t' x='5'>";
  for (size_t i = 0; i < kDepth; ++i) {
    source += "<tspan>";
  }
  source.append(kLeafChars, 'a');
  for (size_t i = 0; i < kDepth; ++i) {
    source += "</tspan>";
  }
  source += "</text></svg>";

  auto document = ParseAndCompute(source);
  const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& computed = document.registry().get<ComputedTextComponent>(text);
  // The root's empty first chunk, then one span per chain element with the text in the last.
  ASSERT_THAT(computed.spans, SizeIs(1 + kDepth));
  EXPECT_THAT(computed.spans[1].xList, IsEmpty());
  ASSERT_THAT(computed.spans.back().xList, SizeIs(kLeafChars));
  EXPECT_THAT(computed.spans.back().xList.front(), OptionalLengthValueIs(5.0));
  EXPECT_THAT(computed.spans.back().xList.back(), NoLengthValue());

  // Each span may visit its ancestors a fixed number of times, and each character may be visited
  // a fixed number of times. Probing every ancestor for every character is 4 x 2000 x 101 probes
  // for the last span alone, far above this allowance.
  size_t ancestorsOfAllSpans = 0;
  for (size_t pathLength = 1; pathLength <= kDepth + 1; ++pathLength) {
    ancestorsOfAllSpans += pathLength;
  }
  RecordProperty("positioningListProbes", std::to_string(computed.positioningListProbes));
  EXPECT_GT(computed.positioningListProbes, 0u);
  EXPECT_LE(computed.positioningListProbes, 2 * (kLeafChars + ancestorsOfAllSpans));
}

TEST_F(TextSystemTest, SpanPositioningProbesAreLinearInSiblingSpans) {
  constexpr size_t kSiblings = 2000;

  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><text id='t' x='";
  for (size_t i = 0; i < kSiblings; ++i) {
    source += std::to_string(i) + " ";
  }
  source += "'>";
  for (size_t i = 0; i < kSiblings; ++i) {
    source += "<tspan>a</tspan>";
  }
  source += "</text></svg>";

  auto document = ParseAndCompute(source);
  const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& computed = document.registry().get<ComputedTextComponent>(text);
  ASSERT_THAT(computed.spans, SizeIs(1 + kSiblings));
  EXPECT_THAT(computed.spans[1].xList, testing::ElementsAre(OptionalLengthValueIs(0.0)));
  EXPECT_THAT(computed.spans.back().xList,
              testing::ElementsAre(OptionalLengthValueIs(static_cast<double>(kSiblings - 1))));

  // Each one-character span has a two-element path, so a fixed number of probes per span is
  // enough. Searching a table of every element seen so far grows with the square of the spans.
  RecordProperty("positioningListProbes", std::to_string(computed.positioningListProbes));
  EXPECT_GT(computed.positioningListProbes, 0u);
  EXPECT_LE(computed.positioningListProbes, 16 * (1 + kSiblings));
}

TEST_F(TextSystemTest, BoundaryWhiteSpaceStepsAreLinearInAncestorsOfAdjacentSpans) {
  constexpr size_t kDepth = 200;
  constexpr size_t kSiblings = 1000;

  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><text id='t'>";
  for (size_t i = 0; i + 1 < kDepth; ++i) {
    source += "<tspan>";
  }
  source += "<tspan style='white-space: pre'>";
  for (size_t i = 0; i < kSiblings; ++i) {
    source += "<tspan>a</tspan>";
  }
  for (size_t i = 0; i < kDepth; ++i) {
    source += "</tspan>";
  }
  source += "</text></svg>";

  auto document = ParseAndCompute(source);
  const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& computed = document.registry().get<ComputedTextComponent>(text);
  ASSERT_THAT(computed.spans, SizeIs(1 + kDepth + kSiblings));

  // Adjacent siblings meet at the innermost chain element, whose policy applies between them.
  const auto& firstSibling = computed.spans[1 + kDepth];
  const auto& lastSibling = computed.spans.back();
  EXPECT_THAT(firstSibling, TextSpanTextIs("a"));
  EXPECT_THAT(firstSibling.boundaryWhiteSpace, testing::Optional(WhiteSpace::Pre));
  EXPECT_THAT(lastSibling, TextSpanTextIs("a"));
  EXPECT_THAT(lastSibling.boundaryWhiteSpace, Eq(std::nullopt));

  // Each adjacent pair may walk the ancestors of both spans a fixed number of times. Collecting one
  // span's ancestors into a linearly searched set costs about kDepth x kDepth / 2 per pair.
  constexpr size_t kAncestorsPerSpan = kDepth + 4;
  RecordProperty("boundaryAncestorSteps", std::to_string(computed.boundaryAncestorSteps));
  EXPECT_GT(computed.boundaryAncestorSteps, 0u);
  EXPECT_LE(computed.boundaryAncestorSteps, 4 * kSiblings * kAncestorsPerSpan);
}

TEST_F(TextSystemTest, FirstLetterSplitsSpanAndAppliesAllowedPropertiesOnly) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        text::first-letter {
          fill: green;
          font-weight: bold;
          display: none;
          visibility: hidden;
          text-anchor: end;
        }
      </style>
      <text id="t" x="10 20 30 40" y="50"><tspan>XXXX</tspan></text>
    </svg>
  )");

  const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& computed = document.registry().get<ComputedTextComponent>(text);
  ASSERT_THAT(computed.spans, SizeIs(3));
  EXPECT_THAT(computed.spans[1], TextSpanTextIs("X"));
  EXPECT_THAT(computed.spans[2], TextSpanTextIs("XXX"));

  ASSERT_THAT(computed.spans[1].pseudoStyle, testing::NotNull());
  EXPECT_THAT(
      computed.spans[1].pseudoStyle->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
  EXPECT_THAT(computed.spans[1].pseudoStyle->fontWeight.get(), testing::Optional(700));
  // Disallowed properties on ::first-letter must not override the base element's values.
  EXPECT_THAT(computed.spans[1].pseudoStyle->display.get(), testing::Optional(Display::Inline));
  EXPECT_THAT(computed.spans[1].pseudoStyle->visibility.get(),
              testing::Optional(Visibility::Visible));
  EXPECT_THAT(computed.spans[1].pseudoStyle->textAnchor.get(),
              testing::Optional(TextAnchor::Start));
  EXPECT_THAT(computed.spans[2].pseudoStyle, testing::IsNull());

  // Position lists are sliced across the split.
  ASSERT_THAT(computed.spans[1].xList, SizeIs(1));
  ASSERT_THAT(computed.spans[2].xList, SizeIs(3));
  EXPECT_THAT(computed.spans[1].xList[0], testing::Optional(Lengthd(10, Lengthd::Unit::None)));
  EXPECT_THAT(computed.spans[2].xList[0], testing::Optional(Lengthd(20, Lengthd::Unit::None)));
}

TEST_F(TextSystemTest, FirstLetterIncludesPunctuationAndCombiningMarks) {
  {
    auto document = ParseAndCompute(R"(
      <svg xmlns="http://www.w3.org/2000/svg">
        <style>text::first-letter { fill: lime; }</style>
        <text id="t">(A) bc</text>
      </svg>
    )");
    const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
    const auto& computed = document.registry().get<ComputedTextComponent>(text);
    ASSERT_THAT(computed.spans, SizeIs(2));
    EXPECT_THAT(computed.spans[0], TextSpanTextIs("(A)"));
    EXPECT_THAT(computed.spans[0].pseudoStyle, testing::NotNull());
    EXPECT_THAT(computed.spans[1], TextSpanTextIs(" bc"));
    EXPECT_THAT(computed.spans[1].pseudoStyle, testing::IsNull());
  }

  {
    auto document = ParseAndCompute(
        "<svg xmlns='http://www.w3.org/2000/svg'>"
        "<style>text::first-letter { fill: lime; }</style>"
        "<text id='t'>e\xCC\x81"
        "clair</text></svg>");
    const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
    const auto& computed = document.registry().get<ComputedTextComponent>(text);
    ASSERT_THAT(computed.spans, SizeIs(2));
    EXPECT_THAT(computed.spans[0], TextSpanTextIs("e\xCC\x81"));
    EXPECT_THAT(computed.spans[0].pseudoStyle, testing::NotNull());
    EXPECT_THAT(computed.spans[1], TextSpanTextIs("clair"));
    EXPECT_THAT(computed.spans[1].pseudoStyle, testing::IsNull());
  }

  {
    auto document = ParseAndCompute(R"(
      <svg xmlns="http://www.w3.org/2000/svg">
        <style>text::first-letter { fill: lime; }</style>
        <text id="t">...</text>
      </svg>
    )");
    const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
    const auto& computed = document.registry().get<ComputedTextComponent>(text);
    ASSERT_THAT(computed.spans, SizeIs(1));
    EXPECT_THAT(computed.spans[0].pseudoStyle, testing::IsNull());
  }
}

TEST_F(TextSystemTest, FirstLineSplitsAtPreservedNewlineAndRespectsTspanPrecedence) {
  auto document = ParseAndCompute(
      "<svg xmlns='http://www.w3.org/2000/svg'>"
      "<style>"
      "text { fill: black; }"
      "text::first-line { fill: green; }"
      "text::first-letter { fill: red; }"
      "</style>"
      "<text id='t' style='white-space: pre'>AB<tspan fill='blue'>CD</tspan>\nEF</text>"
      "</svg>");

  const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& computed = document.registry().get<ComputedTextComponent>(text);
  // Expected visible spans: "A" (first-letter=red), "B" (first-line=green),
  // "CD" (tspan fill=blue overrides first-line), "\nEF" (line 2, no pseudoStyle).
  ASSERT_THAT(computed.spans, SizeIs(4));
  EXPECT_THAT(computed.spans[0], TextSpanTextIs("A"));
  ASSERT_THAT(computed.spans[0].pseudoStyle, testing::NotNull());
  EXPECT_THAT(
      computed.spans[0].pseudoStyle->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));

  EXPECT_THAT(computed.spans[1], TextSpanTextIs("B"));
  ASSERT_THAT(computed.spans[1].pseudoStyle, testing::NotNull());
  EXPECT_THAT(
      computed.spans[1].pseudoStyle->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));

  EXPECT_THAT(computed.spans[2], TextSpanTextIs("CD"));
  ASSERT_THAT(computed.spans[2].pseudoStyle, testing::NotNull());
  EXPECT_THAT(
      computed.spans[2].pseudoStyle->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));

  EXPECT_THAT(computed.spans[3], TextSpanTextIs("\nEF"));
  EXPECT_THAT(computed.spans[3].pseudoStyle, testing::IsNull());
}

TEST_F(TextSystemTest, FirstLetterOnTextPathDoesNotStartNewChunkOnSplitSpan) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <path id="p" d="M 0 20 L 200 20"/>
      </defs>
      <style>text::first-letter { fill: green; }</style>
      <text id="t" x="10 20 30"><textPath href="#p">ABC</textPath></text>
    </svg>
  )");

  const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
  const auto& computed = document.registry().get<ComputedTextComponent>(text);
  ASSERT_THAT(computed.spans, SizeIs(3));
  EXPECT_THAT(computed.spans[1], TextSpanTextIs("A"));
  EXPECT_THAT(computed.spans[2], TextSpanTextIs("BC"));
  EXPECT_FALSE(computed.spans[1].startsNewChunk);
  EXPECT_FALSE(computed.spans[2].startsNewChunk);
}

TEST_F(TextSystemTest, FirstLetterCoversUnicodePsPePiPfPoPunctuationCategories) {
  auto firstLetterSpanText = [this](std::string_view content) -> std::string {
    std::string svg =
        "<svg xmlns='http://www.w3.org/2000/svg'><style>"
        "text::first-letter { fill: red; }</style><text id='t'>";
    svg.append(content);
    svg.append("</text></svg>");
    auto document = ParseAndCompute(svg);
    const Entity text = document.querySelector("#t")->unsafeEntityHandle().entity();
    const auto& computed = document.registry().get<ComputedTextComponent>(text);
    EXPECT_FALSE(computed.spans.empty());
    if (computed.spans.empty()) {
      return {};
    }
    EXPECT_THAT(computed.spans[0].pseudoStyle, testing::NotNull());
    return std::string(computed.spans[0].text);
  };

  // Fullwidth exclamation mark (U+FF01, Po) precedes 'H' -> attaches to 'H'.
  EXPECT_EQ(firstLetterSpanText("\xEF\xBC\x81Hello"), "\xEF\xBC\x81H");
  // Fullwidth question mark (U+FF1F, Po) follows 'A' -> attaches to 'A'.
  EXPECT_EQ(firstLetterSpanText("A\xEF\xBC\x9F"), "A\xEF\xBC\x9F");
  // Arabic question mark (U+061F, Po) precedes 'H' -> attaches to 'H'.
  EXPECT_EQ(firstLetterSpanText("\xD8\x9FHello"), "\xD8\x9FH");
  // Non-Ps/Pe/Pi/Pf/Po categories (Pd '-', Pc '_', Sc '$') are NOT attached punctuation.
  EXPECT_EQ(firstLetterSpanText("-Hello"), "-");
  EXPECT_EQ(firstLetterSpanText("_Hello"), "_");
  EXPECT_EQ(firstLetterSpanText("$Hello"), "$");
}

TEST_F(TextSystemTest, FirstLineOpacityAppliesToDescendantTspans) {
  auto document = ParseAndCompute(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        #zero::first-line { opacity: 0; }
        #composed::first-line { opacity: 0.4; }
        #composed::first-letter { opacity: 0.5; }
      </style>
      <text id="zero"><tspan>Hello</tspan></text>
      <text id="composed"><tspan>Hello</tspan></text>
    </svg>
  )");

  const Entity zeroText = document.querySelector("#zero")->unsafeEntityHandle().entity();
  const auto& zeroComputed = document.registry().get<ComputedTextComponent>(zeroText);
  ASSERT_THAT(zeroComputed.spans, SizeIs(2));
  EXPECT_THAT(zeroComputed.spans[1], TextSpanTextIs("Hello"));
  EXPECT_THAT(zeroComputed.spans[1].pseudoOpacity,
              testing::Optional(testing::DoubleNear(0.0, 1e-6)));

  const Entity composedText = document.querySelector("#composed")->unsafeEntityHandle().entity();
  const auto& composedComputed = document.registry().get<ComputedTextComponent>(composedText);
  ASSERT_THAT(composedComputed.spans, SizeIs(3));
  EXPECT_THAT(composedComputed.spans[1], TextSpanTextIs("H"));
  EXPECT_THAT(composedComputed.spans[1].pseudoOpacity,
              testing::Optional(testing::DoubleNear(0.2, 1e-6)));
  EXPECT_THAT(composedComputed.spans[2], TextSpanTextIs("ello"));
  EXPECT_THAT(composedComputed.spans[2].pseudoOpacity,
              testing::Optional(testing::DoubleNear(0.4, 1e-6)));
}

}  // namespace donner::svg::components
