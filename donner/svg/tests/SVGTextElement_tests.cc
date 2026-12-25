#include "donner/svg/SVGTextElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/css/FontFace.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

using testing::Eq;
using testing::Ne;
using testing::Optional;

namespace donner::svg {

namespace {

constexpr parser::SVGParser::Options kExperimentalOptions = []() {
  parser::SVGParser::Options options;
  options.enableExperimental = true;
  return options;
}();

}  // namespace

// Tests for <text> element parsing and attributes.
TEST(SVGTextElementTests, CreateAndCast) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>("<text />", kExperimentalOptions);
  // Cast to base classes
  EXPECT_THAT(text->tryCast<SVGTextContentElement>(), Ne(std::nullopt));
  EXPECT_THAT(text->tryCast<SVGTextPositioningElement>(), Ne(std::nullopt));
  EXPECT_THAT(text->tryCast<SVGGraphicsElement>(), Ne(std::nullopt));
  EXPECT_THAT(text->tryCast<SVGTextElement>(), Ne(std::nullopt));
}

TEST(SVGTextElementTests, EnabledWithoutExperimental) {
  auto text = instantiateSubtreeElement("<text />");
  EXPECT_THAT(text->tryCast<SVGTextElement>(), Ne(std::nullopt));
}

TEST(SVGTextElementTests, Defaults) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>("<text />", kExperimentalOptions);
  // Default lengthAdjust is Spacing
  EXPECT_THAT(text->lengthAdjust(), testing::Eq(LengthAdjust::Spacing));
  // Default textLength is unset
  EXPECT_THAT(text->textLength(), testing::Eq(std::nullopt));
  // Default positioning lists empty
  EXPECT_THAT(text->x(), testing::Eq(std::nullopt));
  EXPECT_THAT(text->y(), testing::Eq(std::nullopt));
  EXPECT_THAT(text->dx(), testing::Eq(std::nullopt));
  EXPECT_THAT(text->dy(), testing::Eq(std::nullopt));
  EXPECT_THAT(text->rotate(), testing::Eq(std::nullopt));
}

TEST(SVGTextElementTests, PositionAttributes) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>(
      R"(<text x="10 20" y="5 15" dx="1 2" dy="3 4" rotate="0 45 90" />)", kExperimentalOptions);
  // Check first values
  EXPECT_THAT(text->x(), Optional(LengthIs(10.0, Lengthd::Unit::None)));
  EXPECT_THAT(text->y(), Optional(LengthIs(5.0, Lengthd::Unit::None)));
  EXPECT_THAT(text->dx(), Optional(LengthIs(1.0, Lengthd::Unit::None)));
  EXPECT_THAT(text->dy(), Optional(LengthIs(3.0, Lengthd::Unit::None)));
  EXPECT_THAT(text->rotate(), Optional(testing::DoubleNear(0.0, 1e-6)));

  // Check lists
  EXPECT_THAT(text->xList(), testing::ElementsAre(LengthIs(10.0, Lengthd::Unit::None),
                                                  LengthIs(20.0, Lengthd::Unit::None)));
  EXPECT_THAT(text->rotateList(), testing::ElementsAre(0.0, 45.0, 90.0));
}

TEST(SVGTextElementTests, SetAttributeUpdatesPositioningAndInvalidatesTextRoot) {
  SVGDocument document = instantiateSubtree(R"(
    <svg viewBox="0 0 120 40">
      <text id="root" x="1" y="2">A<tspan id="span">BC</tspan></text>
    </svg>
  )",
                                            kExperimentalOptions);

  auto root = document.querySelector("#root")->cast<SVGTextElement>();
  auto span = document.querySelector("#span")->cast<SVGTSpanElement>();
  auto& registry = document.registry();
  const Entity rootEntity = root.unsafeEntityHandle().entity();
  const Entity spanEntity = span.unsafeEntityHandle().entity();

  registry.emplace_or_replace<components::ComputedTextComponent>(rootEntity);
  registry.emplace_or_replace<components::ComputedTextGeometryComponent>(rootEntity);
  registry.remove<components::DirtyFlagsComponent>(rootEntity);

  span.setAttribute("dx", "4px, 5%, 6");
  const auto& positioning = registry.get<components::TextPositioningComponent>(spanEntity);

  EXPECT_THAT(positioning.dx, testing::ElementsAre(LengthIs(4.0, Lengthd::Unit::Px),
                                                   LengthIs(5.0, Lengthd::Unit::Percent),
                                                   LengthIs(6.0, Lengthd::Unit::None)));
  EXPECT_FALSE(registry.any_of<components::ComputedTextComponent>(rootEntity));
  EXPECT_FALSE(registry.any_of<components::ComputedTextGeometryComponent>(rootEntity));
  ASSERT_TRUE(registry.any_of<components::DirtyFlagsComponent>(rootEntity));
  EXPECT_TRUE(registry.get<components::DirtyFlagsComponent>(rootEntity)
                  .test(components::DirtyFlagsComponent::TextGeometry |
                        components::DirtyFlagsComponent::RenderInstance));

  span.setAttribute("dy", "7 8");
  span.setAttribute("rotate", "15, 30");
  const auto& updatedPositioning = registry.get<components::TextPositioningComponent>(spanEntity);
  EXPECT_THAT(updatedPositioning.dy, testing::ElementsAre(LengthIs(7.0, Lengthd::Unit::None),
                                                          LengthIs(8.0, Lengthd::Unit::None)));
  EXPECT_THAT(updatedPositioning.rotateDegrees, testing::ElementsAre(15.0, 30.0));
}

TEST(SVGTextElementTests, SetAttributeRejectsInvalidPositioningLists) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>(R"(<text x="10">ABC</text>)",
                                                          kExperimentalOptions);

  text->setAttribute("x", "20bogus");
  text->setAttribute("rotate", "10deg");

  EXPECT_THAT(text->xList(), testing::IsEmpty());
  EXPECT_THAT(text->rotateList(), testing::IsEmpty());
}

/// @test Math functions are valid list entries, in parsed markup and after an edit. The spaces and
/// commas inside them do not separate entries.
TEST(SVGTextElementTests, MathFunctionsInPositioningLists) {
  constexpr std::pair<std::string_view, std::string_view> kAttributes[] = {
      {"x", "calc(10px + 5px) 3"},
      {"y", "calc(20px)"},
      {"dx", "max(1px, 4px), calc(2 * (1 + 2))"},
      {"dy", "1calc(2)"},
      {"rotate", "calc(45),min(20, 10) calc(1)2"},
  };
  for (const std::string_view element : {"text", "tspan", "a", "textPath"}) {
    SCOPED_TRACE(element);
    const std::string open = "<text><" + std::string(element) + " id=\"target\"";
    const std::string close = ">ABC</" + std::string(element) + "></text>";
    std::string attributes;
    for (const auto& [name, value] : kAttributes) {
      attributes += " " + std::string(name) + "=\"" + std::string(value) + "\"";
    }
    SVGDocument document = instantiateSubtree(open + attributes + close, kExperimentalOptions);
    SVGDocument edited = instantiateSubtree(open + close, kExperimentalOptions);
    SVGElement target = edited.querySelector("#target").value();
    for (const auto& [name, value] : kAttributes) {
      EXPECT_THAT(edited.setElementAttribute(target, name, value).diagnostic.has_value(),
                  testing::Eq(name == "dy"))
          << name;
    }

    for (const SVGElement& result : {document.querySelector("#target").value(), target}) {
      const auto& positioning = result.entityHandle().get<components::TextPositioningComponent>();
      EXPECT_THAT(positioning.x, testing::ElementsAre(LengthIs(15.0, Lengthd::Unit::Px),
                                                      LengthIs(3.0, Lengthd::Unit::None)));
      EXPECT_THAT(positioning.y, testing::ElementsAre(LengthIs(20.0, Lengthd::Unit::Px)));
      EXPECT_THAT(positioning.dx, testing::ElementsAre(LengthIs(4.0, Lengthd::Unit::Px),
                                                       LengthIs(6.0, Lengthd::Unit::None)));
      EXPECT_THAT(positioning.dy, testing::IsEmpty());
      EXPECT_THAT(positioning.rotateDegrees, testing::ElementsAre(45.0, 10.0, 1.0, 2.0));
    }
  }
}

/// The entries that a text positioning attribute gives, in parsed markup and after an edit.
struct PositioningListCase {
  std::string_view value;       //!< Attribute text.
  std::vector<double> entries;  //!< Expected values, empty when the attribute is invalid.
};

void PrintTo(const PositioningListCase& item, std::ostream* os) {
  *os << '"' << item.value << '"';
}

class PositioningListTokensTest : public testing::TestWithParam<PositioningListCase> {};

/// @test The lists are CSS component values, so two numbers need no separator when they cannot be
/// one token, and a comment can stand anywhere between tokens.
TEST_P(PositioningListTokensTest, SplitsLikeCss) {
  const auto& [value, entries] = GetParam();
  for (const std::string_view name : {"x", "y", "dx", "dy", "rotate"}) {
    SCOPED_TRACE(name);
    const std::string attribute = std::string(name) + "=\"";
    SVGDocument parsed = instantiateSubtree(
        "<text id=\"target\" " + attribute + std::string(value) + "\">ABC</text>",
        kExperimentalOptions);
    SVGDocument edited = instantiateSubtree("<text id=\"target\" " + attribute + "7 8\">ABC</text>",
                                            kExperimentalOptions);
    edited.querySelector("#target")->setAttribute(name, value);

    for (SVGDocument* document : {&parsed, &edited}) {
      const auto& positioning = document->querySelector("#target")
                                    ->entityHandle()
                                    .get<components::TextPositioningComponent>();
      if (name == "rotate") {
        EXPECT_THAT(positioning.rotateDegrees, testing::ElementsAreArray(entries));
      } else {
        const auto& list = name == "x"    ? positioning.x
                           : name == "y"  ? positioning.y
                           : name == "dx" ? positioning.dx
                                          : positioning.dy;
        std::vector<testing::Matcher<Lengthd>> lengths;
        for (const double entry : entries) {
          lengths.push_back(LengthIs(entry, Lengthd::Unit::None));
        }
        EXPECT_THAT(list, testing::ElementsAreArray(lengths));
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    Values, PositioningListTokensTest,
    testing::Values(
        PositioningListCase{"10-5", {10, -5}}, PositioningListCase{"30 10-5", {30, 10, -5}},
        PositioningListCase{"10+5", {10, 5}}, PositioningListCase{"1.5.5", {1.5, 0.5}},
        PositioningListCase{"1e1-5", {10, -5}}, PositioningListCase{"calc(1)-5", {1, -5}},
        PositioningListCase{"1/**/2 /* ) , */ 3", {1, 2, 3}},
        PositioningListCase{"calc(1 /* ) */ + 2) 4", {3, 4}},
        PositioningListCase{"10 /* note", {10}}, PositioningListCase{"calc(1 + 2 /* note", {3}},
        PositioningListCase{"/* note", {}}, PositioningListCase{"10--5", {}},
        PositioningListCase{"10-5x", {}}, PositioningListCase{"10-", {}},
        PositioningListCase{"1) 2", {}}));

/// @test A unit can contain an escape, and a number out of range becomes the largest one.
TEST(SVGTextElementTests, EscapesAndLargeNumbersInPositioningLists) {
  SVGDocument document = instantiateSubtree(
      R"(<text id="target" x="10\px/**/" rotate="1e400">ABC</text>)", kExperimentalOptions);
  const auto& positioning =
      document.querySelector("#target")->entityHandle().get<components::TextPositioningComponent>();
  EXPECT_THAT(positioning.x, testing::ElementsAre(LengthIs(10.0, Lengthd::Unit::Px)));
  EXPECT_THAT(positioning.rotateDegrees, testing::ElementsAre(std::numeric_limits<double>::max()));
}

/// @test An entry nested deeper than the CSS parser allows makes the attribute invalid.
TEST(SVGTextElementTests, NestingLimitInPositioningLists) {
  const auto parseX = [](int depth) {
    std::string value;
    for (int i = 0; i < depth; ++i) {
      value += "calc(";
    }
    value += "4" + std::string(depth, ')') + " 5";
    SVGDocument document = instantiateSubtree("<text id=\"target\" x=\"" + value + "\">ABC</text>");
    return document.querySelector("#target")
        ->entityHandle()
        .get<components::TextPositioningComponent>()
        .x;
  };
  EXPECT_THAT(parseX(10), testing::ElementsAre(LengthIs(4.0, Lengthd::Unit::None),
                                               LengthIs(5.0, Lengthd::Unit::None)));
  EXPECT_THAT(parseX(70), testing::IsEmpty());
}

/// @test One invalid entry makes the whole attribute invalid, in parsed markup and after an edit.
TEST(SVGTextElementTests, InvalidEntryInvalidatesPositioningList) {
  for (const std::string_view element : {"text", "tspan", "a", "textPath"}) {
    SCOPED_TRACE(element);
    const std::string open = "<text><" + std::string(element) + " id=\"target\"";
    const std::string close = ">ABC</" + std::string(element) + "></text>";
    SVGDocument document = instantiateSubtree(
        open + R"( x="1 bogus 9" y="1,2 bogus" dx="bogus 3" dy="4 bogus" rotate="10deg 20")" +
            close,
        kExperimentalOptions);
    SVGDocument edited = instantiateSubtree(
        open + R"( x="1" y="2" dx="3" dy="4" rotate="5")" + close, kExperimentalOptions);
    SVGElement target = edited.querySelector("#target").value();
    target.setAttribute("x", "1 bogus 9");
    target.setAttribute("y", "1,2 bogus");
    target.setAttribute("dx", "bogus 3");
    target.setAttribute("dy", "4 bogus");
    target.setAttribute("rotate", "10deg 20");

    for (const SVGElement& result : {document.querySelector("#target").value(), target}) {
      const auto& positioning = result.entityHandle().get<components::TextPositioningComponent>();
      EXPECT_THAT(positioning.x, testing::IsEmpty());
      EXPECT_THAT(positioning.y, testing::IsEmpty());
      EXPECT_THAT(positioning.dx, testing::IsEmpty());
      EXPECT_THAT(positioning.dy, testing::IsEmpty());
      EXPECT_THAT(positioning.rotateDegrees, testing::IsEmpty());
    }
  }
}

TEST(SVGTextElementTests, TextLengthAndAdjust) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>(
      R"(<text textLength="100" lengthAdjust="spacingAndGlyphs" />)", kExperimentalOptions);
  EXPECT_THAT(text->textLength(), Optional(LengthIs(100.0, Lengthd::Unit::None)));
  EXPECT_THAT(text->lengthAdjust(), testing::Eq(LengthAdjust::SpacingAndGlyphs));
}

/// @test Test that text content is read from child text nodes.
TEST(SVGTextElementTests, TextContentNodes) {
  auto text =
      instantiateSubtreeElementAs<SVGTextElement>("<text>contents</text>", kExperimentalOptions);
  EXPECT_THAT(text->textContent(), ToStringIs("contents"));
}

/// @test Test empty text content.
TEST(SVGTextElementTests, TextContentEmpty) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>("<text></text>", kExperimentalOptions);
  EXPECT_THAT(text->textContent(), ToStringIs(""));
}

/// @test Test text content with leading/trailing/internal whitespace.
TEST(SVGTextElementTests, TextContentWhitespace) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>("<text>  leading and trailing  </text>",
                                                          kExperimentalOptions);
  EXPECT_THAT(text->textContent(), ToStringIs("  leading and trailing  "));

  text = instantiateSubtreeElementAs<SVGTextElement>("<text>internal  whitespace</text>",
                                                     kExperimentalOptions);
  EXPECT_THAT(text->textContent(), ToStringIs("internal  whitespace"));
}

/// @test Test text content within a CDATA section.
TEST(SVGTextElementTests, TextContentCData) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>("<text><![CDATA[CDATA content]]></text>",
                                                          kExperimentalOptions);
  EXPECT_THAT(text->textContent(), ToStringIs("CDATA content"));
}

/// @test Test multiple adjacent text nodes.
TEST(SVGTextElementTests, TextContentMultipleNodes) {
  // Note: The parser implicitly concatenates adjacent text nodes.
  auto text = instantiateSubtreeElementAs<SVGTextElement>("<text>Part1<!-- comment -->Part2</text>",
                                                          kExperimentalOptions);
  EXPECT_THAT(text->textContent(), ToStringIs("Part1Part2"));
}

// Simple rendering test for a single-letter <text> element
TEST(SVGTextElementViewportTests, SimpleLetter) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    GTEST_SKIP() << "Active renderer does not support text rendering";
  }

  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <text x="5" y="12" font-family="fallback-font" font-size="12px" fill="black">T</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  // In both text tiers the crossbar's bottom edge is at y = 4.49, just above row 4's pixel center,
  // so the aliased snapshot covers a single crossbar row on every backend.
  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc).matchBackend().defaultPattern(R"(
      ................
      ................
      ................
      .....@@@@@@@....
      ........@.......
      ........@.......
      ........@.......
      ........@.......
      ........@.......
      ........@.......
      ........@.......
      ........@.......
      ................
      ................
      ................
      ................
  )"));
}

// Verify that a <text> element with multiple <tspan> children generates multiple
// computed text spans.
TEST(SVGTextElementViewportTests, MultipleTSpansComputed) {
  if (!ActiveRendererSupportsFeature(RendererBackendFeature::Text)) {
    GTEST_SKIP() << "Active renderer does not support text rendering";
  }

  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 16 16">
      <text id="root" x="0" y="12" font-family="fallback-font" font-size="12px" fill="black">
        <tspan>A</tspan><tspan dx="2">B</tspan>
      </text>
    </svg>
  )-",
                                       kExperimentalOptions);

  EXPECT_TRUE(RendererTestUtils::renderToAsciiImage(doc)
                  .matchBackend()
                  .defaultPattern(R"(
      ................
      ................
      ................
      ....@.......@@@@
      ...@@.......@...
      ...@.@......@...
      ..@@.@......@...
      ..@..@......@@@@
      ..@...@.....@...
      .@@@@@@.....@...
      .@....@@....@...
      .@.....@....@@@@
      ................
      ................
      ................
      ................
  )")
                  // Geode's aliased rendering covers one more pixel on the A's right stroke.
                  .geode(R"(
      ................
      ................
      ................
      ....@.......@@@@
      ...@@.......@...
      ...@.@......@...
      ..@@.@......@...
      ..@..@@.....@@@@
      ..@...@.....@...
      .@@@@@@.....@...
      .@....@@....@...
      .@.....@....@@@@
      ................
      ................
      ................
      ................
  )"));
}

TEST(SVGTextElementPublicApiTests, VerticalTextPathLengthMatchesStraightTextAdvance) {
  for (const std::string_view method : {"align", "stretch"}) {
    for (const bool adjusted : {false, true}) {
      SCOPED_TRACE(method);
      SCOPED_TRACE(adjusted);
      const std::string_view lengthAttributes =
          adjusted ? R"svg(textLength="24" lengthAdjust="spacingAndGlyphs")svg" : "";
      SVGDocument document = instantiateSubtree(
          std::string(R"svg(<path id="p" d="M40 10V180"/>
            <text id="ordinary" writing-mode="vertical-rl" font-size="20">A</text>
            <text id="path" writing-mode="vertical-rl" font-size="20" )svg") +
              std::string(lengthAttributes) + R"svg(><textPath href="#p" method=")svg" +
              std::string(method) + R"svg(">A</textPath></text>)svg",
          kExperimentalOptions);
      const auto ordinaryElement = document.querySelector("#ordinary");
      const auto pathElement = document.querySelector("#path");
      ASSERT_THAT(ordinaryElement, Optional(testing::_));
      ASSERT_THAT(pathElement, Optional(testing::_));
      const auto ordinary = ordinaryElement->cast<SVGTextElement>();
      const auto onPath = pathElement->cast<SVGTextElement>();
      const double advance = adjusted ? 24.0 : ordinary.getComputedTextLength();
      ASSERT_THAT(advance, testing::Gt(0.0));
      EXPECT_THAT(onPath.getComputedTextLength(), testing::DoubleNear(advance, 1e-6));
      EXPECT_THAT(onPath.getSubStringLength(0, 1), Optional(testing::DoubleNear(advance, 1e-6)));
      const Vector2d start = ValueOrTestFailure(onPath.getStartPositionOfChar(0));
      EXPECT_THAT(onPath.getEndPositionOfChar(0),
                  Optional(Vector2Near(start.x, start.y + advance)));
    }
  }
}

TEST(SVGTextElementPublicApiTests, AlignEndpointFollowsTheSlopedPathFrame) {
  for (const std::string_view writingMode : {"horizontal-tb", "vertical-rl"}) {
    SCOPED_TRACE(writingMode);
    SVGDocument document = instantiateSubtree(
        std::string("<path id='p' d='M20 20L180 140'/><text id='t' font-size='20' ") +
            "textLength='20' lengthAdjust='spacingAndGlyphs' writing-mode='" +
            std::string(writingMode) + "'><textPath href='#p'>A</textPath></text>",
        kExperimentalOptions);
    auto element = document.querySelector("#t");
    ASSERT_THAT(element, Optional(testing::_));
    auto text = element->cast<SVGTextElement>();
    ASSERT_THAT(text.getComputedTextLength(), testing::DoubleNear(20.0, 1e-6));
    const Vector2d start = ValueOrTestFailure(text.getStartPositionOfChar(0));
    EXPECT_THAT(text.getEndPositionOfChar(0),
                Optional(Vector2Near(start.x + 16.0, start.y + 12.0)));
  }
}

TEST(SVGTextElementPublicApiTests, PathEndpointIncludesAuthoredRotationInBothWritingModes) {
  for (const std::string_view method : {"align", "stretch"}) {
    for (const std::string_view writingMode : {"horizontal-tb", "vertical-rl"}) {
      SCOPED_TRACE(method);
      SCOPED_TRACE(writingMode);
      SVGDocument document = instantiateSubtree(
          std::string("<path id='p' d='M20 20L180 140'/><text id='t' font-size='20' ") +
              "textLength='20' lengthAdjust='spacingAndGlyphs' rotate='90' writing-mode='" +
              std::string(writingMode) + "'><textPath href='#p' method='" + std::string(method) +
              "'>A</textPath></text>",
          kExperimentalOptions);
      auto element = document.querySelector("#t");
      ASSERT_THAT(element, Optional(testing::_));
      auto text = element->cast<SVGTextElement>();
      ASSERT_THAT(text.getComputedTextLength(), testing::DoubleNear(20.0, 1e-6));
      const Vector2d start = ValueOrTestFailure(text.getStartPositionOfChar(0));
      EXPECT_THAT(text.getEndPositionOfChar(0),
                  Optional(Vector2Near(start.x - 12.0, start.y + 16.0)));
    }
  }
}

TEST(SVGTextElementPublicApiTests, UprightPathEndpointIncludesAuthoredRotation) {
  std::ifstream fontFile(
      Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/MPLUS1p-Regular.ttf"),
      std::ios::binary);
  ASSERT_THAT(fontFile.good(), testing::IsTrue());
  const auto bytes = std::make_shared<const std::vector<uint8_t>>(
      std::istreambuf_iterator<char>(fontFile), std::istreambuf_iterator<char>());
  ASSERT_THAT(bytes->empty(), testing::IsFalse());
  for (const bool withMark : {false, true}) {
    SCOPED_TRACE(withMark);
    for (const std::string_view method : {"align", "stretch"}) {
      SCOPED_TRACE(method);
      SVGDocument document = instantiateSubtree(
          std::string("<path id='p' d='M20 20L180 140'/><text id='t' font-size='20' ") +
              "font-family='EndpointCjk' textLength='20' lengthAdjust='spacingAndGlyphs' "
              "rotate='90' writing-mode='vertical-rl'><textPath href='#p' method='" +
              std::string(method) + "'>\xe6\x97\xa5" + (withMark ? "&#x301;" : "") +
              "</textPath></text>",
          kExperimentalOptions);
      FontManager manager(document.registry());
      css::FontFace face;
      face.familyName = RcString("EndpointCjk");
      css::FontFaceSource source;
      source.kind = css::FontFaceSource::Kind::Data;
      source.payload = bytes;
      source.trusted = true;
      face.sources.push_back(std::move(source));
      manager.addFontFace(face);
      const FontHandle font = manager.findFont("EndpointCjk");
      ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
      auto element = document.querySelector("#t");
      ASSERT_THAT(element, Optional(testing::_));
      auto text = element->cast<SVGTextElement>();
      ASSERT_THAT(text.getComputedTextLength(), testing::DoubleNear(20.0, 1e-6));
      const auto* geometry = document.registry().try_get<components::ComputedTextGeometryComponent>(
          element->unsafeEntityHandle().entity());
      ASSERT_THAT(geometry, testing::NotNull());
      const auto run =
          std::find_if(geometry->runs.begin(), geometry->runs.end(),
                       [](const TextRun& value) { return value.onPath && !value.glyphs.empty(); });
      ASSERT_THAT(run, Ne(geometry->runs.end()));
      ASSERT_THAT(run->font, Eq(font));
      ASSERT_THAT(run->glyphs, testing::SizeIs(withMark ? 2 : 1));
      ASSERT_THAT(run->glyphs[0].glyphIndex, testing::Gt(0));
      if (withMark) {
        ASSERT_THAT(run->glyphs[1].glyphIndex, testing::Gt(0));
        ASSERT_THAT(run->glyphs[1].xAdvance, testing::DoubleEq(0.0));
        ASSERT_THAT(run->glyphs[1].yAdvance, testing::DoubleEq(0.0));
        EXPECT_THAT(text.getEndPositionOfChar(1), Eq(text.getEndPositionOfChar(0)));
      }
      const Vector2d start = ValueOrTestFailure(text.getStartPositionOfChar(0));
      EXPECT_THAT(text.getEndPositionOfChar(0),
                  Optional(Vector2Near(start.x - 12.0, start.y + 16.0)));
    }
  }
}

TEST(SVGTextElementPublicApiTests, PathEndpointUsesAdvanceDirectionAcrossAContourCorner) {
  for (const std::string_view method : {"align", "stretch"}) {
    SCOPED_TRACE(method);
    SVGDocument document = instantiateSubtree(
        std::string("<path id='p' d='M0 0H100V100'/><text id='t' font-size='20' ") +
            "textLength='20' lengthAdjust='spacingAndGlyphs'><textPath href='#p' "
            "startOffset='85' method='" +
            std::string(method) + "'>A</textPath></text>",
        kExperimentalOptions);
    auto element = document.querySelector("#t");
    ASSERT_THAT(element, Optional(testing::_));
    auto text = element->cast<SVGTextElement>();
    ASSERT_THAT(text.getComputedTextLength(), testing::DoubleNear(20.0, 1e-6));
    ASSERT_THAT(text.getRotationOfChar(0), Optional(testing::DoubleNear(0.0, 1e-6)));
    const Vector2d start = ValueOrTestFailure(text.getStartPositionOfChar(0));
    EXPECT_THAT(text.getEndPositionOfChar(0), Optional(Vector2Near(start.x + 20.0, start.y)));
  }
}

TEST(SVGTextElementPublicApiTests, FlatEndpointsKeepTheirWritingModeAdvance) {
  for (const std::string_view writingMode : {"horizontal-tb", "vertical-rl"}) {
    SCOPED_TRACE(writingMode);
    SVGDocument document = instantiateSubtree(
        std::string("<text id='t' x='20' y='40' font-size='20' textLength='20' ") +
            "lengthAdjust='spacingAndGlyphs' writing-mode='" + std::string(writingMode) +
            "'>A</text>",
        kExperimentalOptions);
    auto element = document.querySelector("#t");
    ASSERT_THAT(element, Optional(testing::_));
    auto text = element->cast<SVGTextElement>();
    ASSERT_THAT(text.getComputedTextLength(), testing::DoubleNear(20.0, 1e-6));
    const Vector2d start = ValueOrTestFailure(text.getStartPositionOfChar(0));
    const Vector2d expected = writingMode == "horizontal-tb" ? Vector2d(start.x + 20.0, start.y)
                                                             : Vector2d(start.x, start.y + 20.0);
    EXPECT_THAT(text.getEndPositionOfChar(0), Optional(Vector2Near(expected.x, expected.y)));
  }
}

TEST(SVGTextElementPublicApiTests, TextGeometryApisReturnComputedValues) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABC</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  ASSERT_EQ(textElement.getNumberOfChars(), 3);
  EXPECT_NEAR(textElement.getComputedTextLength(), 25.0, 0.05);
  EXPECT_THAT(textElement.getSubStringLength(0, 2),
              testing::Optional(testing::DoubleNear(16.66, 0.05)));

  const Vector2d start = ValueOrTestFailure(textElement.getStartPositionOfChar(0));
  EXPECT_NEAR(start.x, 10.0, 0.5);
  EXPECT_NEAR(start.y, 20.0, 0.5);
  const Vector2d end = ValueOrTestFailure(textElement.getEndPositionOfChar(0));
  EXPECT_GE(end.x, start.x);
  EXPECT_NEAR(end.y, start.y, 1.0);

  const Box2d extent = ValueOrTestFailure(textElement.getExtentOfChar(0));
  EXPECT_THAT(extent, BoxEq(Vector2Near(10.4531, 11.3281), Vector2Near(18.125, 20.0)));
  EXPECT_EQ(textElement.getCharNumAtPosition((extent.topLeft + extent.bottomRight) * 0.5), 0);

  const std::vector<Path> paths = textElement.convertToPath();
  EXPECT_FALSE(paths.empty());
  // Both text tiers scale the font's unrounded advances and outlines to the requested size.
  const Box2d inkBounds = textElement.inkBoundingBox();
  EXPECT_THAT(inkBounds, BoxEq(Vector2Near(10.45, 11.204), Vector2Near(34.36, 20.12)));

  const Box2d objectBounds = textElement.objectBoundingBox();
  EXPECT_THAT(objectBounds, BoxEq(Vector2Near(10.0, 8.6), Vector2Near(34.984, 22.7)));
}

TEST(SVGTextElementPublicApiTests, AppendTextAndAdvanceTextChunkUpdateTextContent) {
  SVGDocument document;
  SVGTextElement text = SVGTextElement::Create(document);

  EXPECT_EQ(text.textContent(), "");
  text.advanceTextChunk();
  text.appendText("Hello");
  EXPECT_EQ(text.textContent(), "Hello");
  text.advanceTextChunk();
  text.appendText("World");
  EXPECT_EQ(text.textContent(), "HelloWorld");
}

TEST(SVGTextElementPublicApiTests, DetachedElementMutatorsDoNotRequireTree) {
  SVGDocument document;
  SVGTextElement text = SVGTextElement::Create(document);

  text.setTextLength(Lengthd(10.0, Lengthd::Unit::Px));
  text.setLengthAdjust(LengthAdjust::SpacingAndGlyphs);

  EXPECT_THAT(text.textLength(), Optional(LengthIs(10.0, Lengthd::Unit::Px)));
  EXPECT_EQ(text.lengthAdjust(), LengthAdjust::SpacingAndGlyphs);
}

TEST(SVGTextElementPublicApiTests, TspanMutatorsHandleMissingTreeComponent) {
  SVGDocument document;
  SVGTSpanElement text = SVGTSpanElement::Create(document);
  text.entityHandle().remove<::donner::components::TreeComponent>();

  text.setTextLength(Lengthd(12.0, Lengthd::Unit::Px));
  text.setLengthAdjust(LengthAdjust::SpacingAndGlyphs);

  EXPECT_THAT(text.textLength(), Optional(LengthIs(12.0, Lengthd::Unit::Px)));
  EXPECT_EQ(text.lengthAdjust(), LengthAdjust::SpacingAndGlyphs);
}

TEST(SVGTextElementPublicApiTests, EndPositionOfCharReturnsComputedValue) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABC</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();
  const Vector2d start = ValueOrTestFailure(textElement.getStartPositionOfChar(0));
  const Vector2d end = ValueOrTestFailure(textElement.getEndPositionOfChar(0));
  EXPECT_GT(end.x, start.x);
  EXPECT_NEAR(end.y, start.y, 1.0);
}

TEST(SVGTextElementPublicApiTests, SizeAdjustCharacterGeometryMatchesExplicitFontSize) {
  SVGDocument document = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200" font-family="MetricNotoSans">
      <text id="small" y="100" font-size="64" font-size-adjust="0.3">Text</text>
      <text id="small-control" y="100" font-size="35.82089552238806">Text</text>
      <text id="large" y="100" font-size="64" font-size-adjust="0.6">Text</text>
      <text id="large-control" y="100" font-size="71.64179104477612">Text</text>
    </svg>
  )",
                                            {}, Vector2i(500, 500));

  const std::string fontPath =
      Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/NotoSans-Regular.ttf");
  std::ifstream fontFile(fontPath, std::ios::binary);
  ASSERT_THAT(fontFile.good(), testing::IsTrue()) << "Cannot read the pinned Noto Sans fixture";
  const auto bytes = std::make_shared<const std::vector<uint8_t>>(
      std::istreambuf_iterator<char>(fontFile), std::istreambuf_iterator<char>());
  ASSERT_THAT(*bytes, testing::Not(testing::IsEmpty()));
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = bytes;
  source.trusted = true;
  css::FontFace face;
  face.familyName = RcString("MetricNotoSans");
  face.fontWeight = 400;
  face.sources.push_back(std::move(source));
  FontManager fontManager(document.registry());
  fontManager.addFontFace(face);
  const FontHandle font = fontManager.findFont("MetricNotoSans");
  ASSERT_THAT(fontManager.fontData(font), BytesEqual(*bytes));
  RecordProperty("font_fixture", "NotoSans-Regular.ttf");
  RecordProperty("font_units_per_em", 1000);
  RecordProperty("font_x_height", 536);

  // Each control uses 64 * adjustment / (536 / 1000), independent of backend metric quantization.
  for (const auto& [adjustedId, controlId] :
       {std::pair{"#small", "#small-control"}, std::pair{"#large", "#large-control"}}) {
    SCOPED_TRACE(adjustedId);
    const auto adjusted = document.querySelector(adjustedId)->cast<SVGTextElement>();
    const auto control = document.querySelector(controlId)->cast<SVGTextElement>();
    EXPECT_THAT(adjusted.getComputedTextLength(), testing::Gt(0.0));
    EXPECT_THAT(adjusted.getComputedTextLength(),
                testing::DoubleNear(control.getComputedTextLength(), 1e-4));
    for (size_t i = 0; i < 4; ++i) {
      SCOPED_TRACE(i);
      const Vector2d expectedSize = ValueOrTestFailure(control.getExtentOfChar(i)).size();
      EXPECT_THAT(ValueOrTestFailure(adjusted.getExtentOfChar(i)).size(),
                  Vector2Eq(testing::DoubleNear(expectedSize.x, 1e-4),
                            testing::DoubleNear(expectedSize.y, 1e-4)));
    }
    const auto& runs =
        document.registry()
            .get<components::ComputedTextGeometryComponent>(adjusted.unsafeEntityHandle().entity())
            .runs;
    const auto glyphRun = std::find_if(runs.begin(), runs.end(),
                                       [](const TextRun& run) { return !run.glyphs.empty(); });
    ASSERT_THAT(glyphRun != runs.end(), testing::IsTrue());
    EXPECT_THAT(glyphRun->font, testing::Eq(font));
    RecordProperty(std::string(adjustedId + 1) + "_used_size_px",
                   std::to_string(glyphRun->usedFontSizePx));
  }
}

TEST(SVGTextElementPublicApiTests, SpanLengthsUseTheSpansMeasuredLineMetrics) {
  SVGDocument document = instantiateSubtree(R"(
    <svg viewBox="0 0 300 200" font-family="MetricNotoSans">
      <text x="10" y="20" font-size="20" style="line-height:30px">A<tspan id="local"
        font-size="25" style="line-height:2;letter-spacing:.2lh" dy="1lh">BC</tspan></text>
      <text x="10" y="20" font-size="20">A<tspan id="control" font-size="25"
        letter-spacing="10px" dy="50px">BC</tspan></text>
      <text x="150" y="100" font-size="20"><tspan id="shift-local" font-size="25"
        style="line-height:2;baseline-shift:1lh">D</tspan></text>
      <text x="150" y="100" font-size="20"><tspan id="shift-control" font-size="25"
        baseline-shift="50px">D</tspan></text>
      <text x="10" y="150" font-size="20"><tspan id="length-local" font-size="25"
        style="line-height:2" textLength="2lh" lengthAdjust="spacingAndGlyphs"><tspan
        id="length-descendant">EF</tspan></tspan></text>
      <text x="10" y="150" font-size="20"><tspan id="length-control" font-size="25"
        textLength="100px" lengthAdjust="spacingAndGlyphs"><tspan>EF</tspan></tspan></text>
      <text x="210" y="40" font-size="20"><tspan id="normal-local" font-size="25"
        dy="1lh">G</tspan></text>
      <text x="210" y="40" font-size="20"><tspan id="normal-control" font-size="25"
        dy="34.05px">G</tspan></text>
      <text x="210" y="100" font-size="20"><tspan id="ex-local" font-size="25"
        style="line-height:2ex" dy="1lh">H</tspan></text>
      <text x="210" y="100" font-size="20"><tspan id="ex-control" font-size="25"
        dy="26.8px">H</tspan></text>
      <text x="1em" y="1em" font-size="20"><tspan id="ancestor-position-local"
        font-size="40" dx="1em" dy="1em">I</tspan></text>
      <text x="20px" y="20px" font-size="20"><tspan id="ancestor-position-control"
        font-size="40" dx="40px" dy="40px">I</tspan></text>
      <path id="position-track" d="M0 190H300"/>
      <text x="1em" font-size="20"><textPath href="#position-track"><tspan
        id="path-position-local" font-size="40" dx="1em">J</tspan></textPath></text>
      <text x="20px" font-size="20"><textPath href="#position-track"><tspan
        id="path-position-control" font-size="40" dx="40px">J</tspan></textPath></text>
    </svg>
  )",
                                            {}, Vector2i(300, 200));

  const std::string fontPath =
      Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/NotoSans-Regular.ttf");
  std::ifstream fontFile(fontPath, std::ios::binary);
  ASSERT_THAT(fontFile.good(), testing::IsTrue()) << "Cannot read the pinned Noto Sans fixture";
  const auto bytes = std::make_shared<const std::vector<uint8_t>>(
      std::istreambuf_iterator<char>(fontFile), std::istreambuf_iterator<char>());
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = bytes;
  source.trusted = true;
  css::FontFace face;
  face.familyName = RcString("MetricNotoSans");
  face.fontWeight = 400;
  face.sources.push_back(std::move(source));
  FontManager fontManager(document.registry());
  fontManager.addFontFace(face);
  ASSERT_THAT(fontManager.fontData(fontManager.findFont("MetricNotoSans")), BytesEqual(*bytes));

  const auto local = document.querySelector("#local")->cast<SVGTSpanElement>();
  const auto control = document.querySelector("#control")->cast<SVGTSpanElement>();
  for (size_t index = 0; index < 2; ++index) {
    EXPECT_THAT(local.getStartPositionOfChar(index),
                Optional(Vector2Near(ValueOrTestFailure(control.getStartPositionOfChar(index)).x,
                                     ValueOrTestFailure(control.getStartPositionOfChar(index)).y)));
  }
  const auto shiftLocal = document.querySelector("#shift-local")->cast<SVGTSpanElement>();
  const auto shiftControl = document.querySelector("#shift-control")->cast<SVGTSpanElement>();
  EXPECT_THAT(shiftLocal.getStartPositionOfChar(0),
              Optional(Vector2Near(ValueOrTestFailure(shiftControl.getStartPositionOfChar(0)).x,
                                   ValueOrTestFailure(shiftControl.getStartPositionOfChar(0)).y)));
  const auto lengthLocal = document.querySelector("#length-local")->cast<SVGTSpanElement>();
  const auto lengthControl = document.querySelector("#length-control")->cast<SVGTSpanElement>();
  const auto lengthDescendant =
      document.querySelector("#length-descendant")->cast<SVGTSpanElement>();
  ASSERT_EQ(lengthDescendant.getNumberOfChars(), 2);
  EXPECT_THAT(lengthLocal.getComputedTextLength(), testing::DoubleNear(100.0, 1e-6));
  EXPECT_THAT(lengthLocal.getComputedTextLength(),
              testing::DoubleNear(lengthControl.getComputedTextLength(), 1e-6));
  for (size_t index = 0; index < 2; ++index) {
    EXPECT_THAT(
        lengthLocal.getStartPositionOfChar(index),
        Optional(Vector2Near(ValueOrTestFailure(lengthControl.getStartPositionOfChar(index)).x,
                             ValueOrTestFailure(lengthControl.getStartPositionOfChar(index)).y)));
  }
  for (const auto& [localId, controlId] :
       {std::pair{"#normal-local", "#normal-control"}, std::pair{"#ex-local", "#ex-control"}}) {
    const auto measured = document.querySelector(localId)->cast<SVGTSpanElement>();
    const auto explicitPixels = document.querySelector(controlId)->cast<SVGTSpanElement>();
    EXPECT_THAT(
        measured.getStartPositionOfChar(0),
        Optional(Vector2Near(ValueOrTestFailure(explicitPixels.getStartPositionOfChar(0)).x,
                             ValueOrTestFailure(explicitPixels.getStartPositionOfChar(0)).y)));
  }
  const auto ancestorLocal =
      document.querySelector("#ancestor-position-local")->cast<SVGTSpanElement>();
  const auto ancestorControl =
      document.querySelector("#ancestor-position-control")->cast<SVGTSpanElement>();
  EXPECT_THAT(
      ancestorLocal.getStartPositionOfChar(0),
      Optional(Vector2Near(ValueOrTestFailure(ancestorControl.getStartPositionOfChar(0)).x,
                           ValueOrTestFailure(ancestorControl.getStartPositionOfChar(0)).y)));
  const auto pathLocal = document.querySelector("#path-position-local")->cast<SVGTSpanElement>();
  const auto pathControl =
      document.querySelector("#path-position-control")->cast<SVGTSpanElement>();
  EXPECT_THAT(pathLocal.getStartPositionOfChar(0),
              Optional(Vector2Near(ValueOrTestFailure(pathControl.getStartPositionOfChar(0)).x,
                                   ValueOrTestFailure(pathControl.getStartPositionOfChar(0)).y)));
}

TEST(SVGTextElementPublicApiTests, CalculatedBaselineShiftUsesDeclaringFontForPercentages) {
  SVGDocument document = instantiateSubtree(R"svg(
    <svg width="300" height="200" viewBox="0 0 300 200">
      <text x="20" y="120" font-size="20"><tspan id="local"
        baseline-shift="calc(50% + 0px)">A</tspan></text>
      <text x="20" y="120" font-size="20"><tspan id="literal" baseline-shift="50%">A</tspan></text>
      <text x="20" y="120" font-size="20"><tspan baseline-shift="calc(50% + 10vh)">
        <tspan id="nested" font-size="40" baseline-shift="calc(25% + 2px)">A</tspan></tspan></text>
      <text x="20" y="120" font-size="20"><tspan baseline-shift="30px">
        <tspan id="pixels" font-size="40" baseline-shift="12px">A</tspan></tspan></text>
    </svg>)svg",
                                            {}, Vector2i(300, 200));
  const auto position = [&](std::string_view selector) {
    return ValueOrTestFailure(
        document.querySelector(selector)->cast<SVGTSpanElement>().getStartPositionOfChar(0));
  };
  const Vector2d literal = position("#literal");
  const Vector2d pixels = position("#pixels");
  EXPECT_THAT(position("#local"), Vector2Near(literal.x, literal.y));
  EXPECT_THAT(position("#nested"), Vector2Near(pixels.x, pixels.y));
}

TEST(SVGTextElementPublicApiTests, SpanCanDisableInheritedSizeAdjustment) {
  SVGDocument document = instantiateSubtree(R"(
    <svg viewBox="0 0 200 200" font-size="64">
      <text font-size-adjust="0.3"><tspan id="reset" font-size-adjust="none">Text</tspan></text>
      <text id="control">Text</text>
    </svg>
  )");
  const auto reset = document.querySelector("#reset")->cast<SVGTSpanElement>();
  const auto control = document.querySelector("#control")->cast<SVGTextElement>();
  EXPECT_THAT(reset.getComputedTextLength(),
              testing::DoubleNear(control.getComputedTextLength(), 1e-4));
  EXPECT_THAT(ValueOrTestFailure(reset.getExtentOfChar(0)).size(),
              Vector2Near(ValueOrTestFailure(control.getExtentOfChar(0)).size().x,
                          ValueOrTestFailure(control.getExtentOfChar(0)).size().y));
}

TEST(SVGTextElementPublicApiTests, SelectSubstringIsNoOp) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABC</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();
  const double before = textElement.getComputedTextLength();
  EXPECT_THAT(textElement.selectSubString(0, 2), Succeeds());
  const double after = textElement.getComputedTextLength();
  EXPECT_DOUBLE_EQ(before, after);
}

TEST(SVGTextElementPublicApiTests, ZeroAdjustedSizePreservesAddressableCharacters) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="root" x="10" y="20" font-size="20" font-size-adjust="0">A<tspan id="span">BC</tspan></text>
    </svg>
  )-",
                                       kExperimentalOptions);
  auto root = doc.querySelector("#root")->cast<SVGTextElement>();
  auto span = doc.querySelector("#span")->cast<SVGTSpanElement>();
  ASSERT_EQ(root.getNumberOfChars(), 3);
  ASSERT_EQ(span.getNumberOfChars(), 2);
  EXPECT_DOUBLE_EQ(root.getComputedTextLength(), 0.0);
  EXPECT_THAT(root.getSubStringLength(1, 2), testing::Optional(testing::DoubleEq(0.0)));
  EXPECT_THAT(root.convertToPath(), testing::IsEmpty());
  EXPECT_THAT(root.inkBoundingBox().isEmpty(), testing::IsTrue());
  for (long index = 0; index < 3; ++index) {
    EXPECT_EQ(root.getStartPositionOfChar(index), Vector2d(10, 20));
    EXPECT_EQ(root.getEndPositionOfChar(index), Vector2d(10, 20));
    EXPECT_EQ(ValueOrTestFailure(root.getExtentOfChar(index)).size(), Vector2d::Zero());
  }
  EXPECT_EQ(span.getStartPositionOfChar(0), root.getStartPositionOfChar(1));
}

TEST(SVGTextElementPublicApiTests, ZeroAdjustedSizeFollowsAnchoringAndLengthAdjustment) {
  for (const std::string& length :
       {std::string(), std::string("textLength='40' lengthAdjust='spacingAndGlyphs'")}) {
    SCOPED_TRACE(length);
    SVGDocument doc = instantiateSubtree(
        "<svg viewBox='0 0 120 40'><text id='root' x='80' y='20' text-anchor='end' font-size='20'>"
        "<tspan " +
            length + ">A</tspan><tspan font-size-adjust='0'>B</tspan></text></svg>",
        kExperimentalOptions);
    auto root = doc.querySelector("#root")->cast<SVGTextElement>();
    ASSERT_EQ(root.getNumberOfChars(), 2);
    EXPECT_THAT(
        root.getEndPositionOfChar(0),
        testing::Optional(testing::Field("x", &Vector2d::x, testing::DoubleNear(80.0, 1e-6))));
    EXPECT_EQ(root.getStartPositionOfChar(1), root.getEndPositionOfChar(0));
    EXPECT_EQ(root.getEndPositionOfChar(1), root.getEndPositionOfChar(0));
  }
}

TEST(SVGTextElementPublicApiTests, ZeroAdjustedSizeConsumesPositionListsWithoutInk) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="root" x="10 30 60" y="20" dx="0 2 3" font-size="20" font-size-adjust="0">ABC</text>
    </svg>
  )-",
                                       kExperimentalOptions);
  auto root = doc.querySelector("#root")->cast<SVGTextElement>();
  ASSERT_EQ(root.getNumberOfChars(), 3);
  EXPECT_EQ(root.getStartPositionOfChar(0), Vector2d(10, 20));
  EXPECT_EQ(root.getStartPositionOfChar(1), Vector2d(32, 20));
  EXPECT_EQ(root.getStartPositionOfChar(2), Vector2d(63, 20));
  EXPECT_THAT(root.convertToPath(), testing::IsEmpty());
  EXPECT_THAT(root.inkBoundingBox().isEmpty(), testing::IsTrue());
}

TEST(SVGTextElementPublicApiTests, TspanApisFilterToOwnSubtree) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="root" x="10" y="20" font-family="fallback-font" font-size="12px">
        A<tspan id="span" dx="6" rotate="30">BC</tspan>
      </text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto root = doc.querySelector("#root")->cast<SVGTextElement>();
  auto span = doc.querySelector("#span")->cast<SVGTSpanElement>();

  ASSERT_EQ(root.getNumberOfChars(), 3);
  ASSERT_EQ(span.getNumberOfChars(), 2);
  EXPECT_NEAR(span.getComputedTextLength(), ValueOrTestFailure(root.getSubStringLength(1, 2)),
              1e-6);
  EXPECT_EQ(span.getExtentOfChar(0), root.getExtentOfChar(1));
  EXPECT_THAT(span.getRotationOfChar(0), testing::Optional(testing::DoubleEq(30.0)));
  EXPECT_EQ(span.getStartPositionOfChar(0), root.getStartPositionOfChar(1));
}

// An index at or past getNumberOfChars() is the spec's IndexSizeError.
TEST(SVGTextElementPublicApiTests, OutOfRangeCharacterIndexIsAnIndexSizeError) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="root" x="10" y="20" font-size="12px">AB<tspan id="span" rotate="30">CD</tspan></text>
      <text id="empty" x="10" y="30"></text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto root = doc.querySelector("#root")->cast<SVGTextElement>();
  auto span = doc.querySelector("#span")->cast<SVGTSpanElement>();
  auto empty = doc.querySelector("#empty")->cast<SVGTextElement>();
  ASSERT_EQ(root.getNumberOfChars(), 4);
  ASSERT_EQ(span.getNumberOfChars(), 2);
  ASSERT_EQ(empty.getNumberOfChars(), 0);

  constexpr std::size_t kHuge = std::numeric_limits<std::size_t>::max();
  for (const std::size_t index : {std::size_t{4}, std::size_t{5}, kHuge}) {
    SCOPED_TRACE(testing::Message() << "root index " << index);
    EXPECT_THAT(root.getStartPositionOfChar(index), IsDomError(DomErrorType::IndexSizeError));
    EXPECT_THAT(root.getEndPositionOfChar(index), IsDomError(DomErrorType::IndexSizeError));
    EXPECT_THAT(root.getExtentOfChar(index), IsDomError(DomErrorType::IndexSizeError));
    EXPECT_THAT(root.getRotationOfChar(index), IsDomError(DomErrorType::IndexSizeError));
    EXPECT_THAT(root.getSubStringLength(index, 0), IsDomError(DomErrorType::IndexSizeError));
    EXPECT_THAT(root.getSubStringLength(index, 1), IsDomError(DomErrorType::IndexSizeError));
  }

  // Indices on a tspan count from its own first character, so its range ends before the root's.
  EXPECT_THAT(root.getStartPositionOfChar(3), HoldsValue(testing::_));
  EXPECT_THAT(span.getStartPositionOfChar(1), Optional(Eq(root.getStartPositionOfChar(3))));
  EXPECT_THAT(span.getRotationOfChar(1), Optional(testing::DoubleEq(30.0)));
  EXPECT_THAT(span.getStartPositionOfChar(2), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(span.getEndPositionOfChar(2), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(span.getExtentOfChar(2), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(span.getRotationOfChar(2), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(span.getSubStringLength(2, 1), IsDomError(DomErrorType::IndexSizeError));

  // An element without addressable characters has no valid index, not even 0.
  EXPECT_THAT(empty.getStartPositionOfChar(0), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(empty.getEndPositionOfChar(0), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(empty.getExtentOfChar(0), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(empty.getRotationOfChar(0), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(empty.getSubStringLength(0, 0), IsDomError(DomErrorType::IndexSizeError));
}

// getSubStringLength clamps a range that runs past the last character instead of failing.
TEST(SVGTextElementPublicApiTests, SubStringLengthClampsRangePastTheEnd) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="root" x="10" y="20" font-size="12px">ABCD</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto root = doc.querySelector("#root")->cast<SVGTextElement>();
  ASSERT_EQ(root.getNumberOfChars(), 4);
  const double total = root.getComputedTextLength();
  ASSERT_THAT(total, testing::Gt(0.0));
  const Expected<double, DomError> last = root.getSubStringLength(3, 1);
  ASSERT_THAT(last, Optional(testing::Gt(0.0)));

  constexpr std::size_t kHuge = std::numeric_limits<std::size_t>::max();
  EXPECT_THAT(root.getSubStringLength(0, kHuge), Optional(testing::DoubleNear(total, 1e-9)));
  EXPECT_THAT(root.getSubStringLength(3, 2), Optional(testing::DoubleNear(*last, 1e-9)));
  EXPECT_THAT(root.getSubStringLength(3, kHuge), Optional(testing::DoubleNear(*last, 1e-9)));
  EXPECT_THAT(root.getSubStringLength(3, kHuge - 2), Optional(testing::DoubleNear(*last, 1e-9)));
  EXPECT_THAT(root.getSubStringLength(3, 0), Optional(testing::DoubleEq(0.0)));
}

// DOM text methods index UTF-16 code units: a supplementary code point is two characters and a
// combining mark is its own character. Units that belong to one typographic character report its
// geometry, and only the first of them carries its advance.
TEST(SVGTextElementPublicApiTests, CharacterIndicesCountUtf16CodeUnits) {
  // The rotate list is indexed by code point instead, so the b takes its sixth value.
  // Root units: a=0, U+1F600=1,2, e=3, U+0301=4; tspan units: U+1F600=5,6, b=7.
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="root" x="10" y="20" font-size="12px" rotate="10 20 30 40 50 60">a&#x1F600;e&#x301;<tspan id="span">&#x1F600;b</tspan></text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto root = doc.querySelector("#root")->cast<SVGTextElement>();
  auto span = doc.querySelector("#span")->cast<SVGTSpanElement>();
  ASSERT_EQ(root.getNumberOfChars(), 8);
  ASSERT_EQ(span.getNumberOfChars(), 3);

  const auto expectSameTypographicCharacter = [&root](std::size_t first, std::size_t alias) {
    SCOPED_TRACE(testing::Message() << "units " << first << " and " << alias);
    ASSERT_THAT(root.getStartPositionOfChar(first), HoldsValue(testing::_));
    EXPECT_THAT(root.getStartPositionOfChar(alias), Eq(root.getStartPositionOfChar(first)));
    EXPECT_THAT(root.getEndPositionOfChar(alias), Eq(root.getEndPositionOfChar(first)));
    EXPECT_THAT(root.getExtentOfChar(alias), Eq(root.getExtentOfChar(first)));
    EXPECT_THAT(root.getRotationOfChar(alias), Eq(root.getRotationOfChar(first)));
    ASSERT_THAT(root.getSubStringLength(first, 1), Optional(testing::Gt(0.0)));
    EXPECT_THAT(root.getSubStringLength(alias, 1), Optional(testing::DoubleEq(0.0)));
    EXPECT_THAT(root.getSubStringLength(first, 2),
                Optional(testing::DoubleEq(ValueOrTestFailure(root.getSubStringLength(first, 1)))));
  };
  expectSameTypographicCharacter(1, 2);  // Surrogate pair.
  expectSameTypographicCharacter(3, 4);  // Base letter and combining acute.
  expectSameTypographicCharacter(5, 6);  // Surrogate pair inside the tspan.

  EXPECT_THAT(root.getRotationOfChar(0), Optional(testing::DoubleEq(10.0)));
  EXPECT_THAT(root.getRotationOfChar(2), Optional(testing::DoubleEq(20.0)));
  EXPECT_THAT(root.getRotationOfChar(4), Optional(testing::DoubleEq(30.0)));
  EXPECT_THAT(root.getRotationOfChar(6), Optional(testing::DoubleEq(50.0)));
  EXPECT_THAT(root.getRotationOfChar(7), Optional(testing::DoubleEq(60.0)));

  // The unit after each sequence starts a new typographic character.
  EXPECT_THAT(root.getStartPositionOfChar(3), Ne(root.getStartPositionOfChar(1)));
  EXPECT_THAT(root.getStartPositionOfChar(5), Ne(root.getStartPositionOfChar(3)));
  EXPECT_THAT(root.getStartPositionOfChar(7), Ne(root.getStartPositionOfChar(5)));

  // The tspan's indices are the root's, shifted to the tspan's first unit.
  for (std::size_t index = 0; index < 3; ++index) {
    SCOPED_TRACE(testing::Message() << "span index " << index);
    EXPECT_THAT(span.getStartPositionOfChar(index), Eq(root.getStartPositionOfChar(index + 5)));
    EXPECT_THAT(span.getEndPositionOfChar(index), Eq(root.getEndPositionOfChar(index + 5)));
    EXPECT_THAT(span.getExtentOfChar(index), Eq(root.getExtentOfChar(index + 5)));
  }
  EXPECT_THAT(
      span.getSubStringLength(0, 3),
      Optional(testing::DoubleNear(ValueOrTestFailure(root.getSubStringLength(5, 3)), 1e-9)));
  EXPECT_THAT(root.getSubStringLength(0, 8),
              Optional(testing::DoubleNear(root.getComputedTextLength(), 1e-9)));
  EXPECT_THAT(span.getStartPositionOfChar(3), IsDomError(DomErrorType::IndexSizeError));
  EXPECT_THAT(root.getStartPositionOfChar(8), IsDomError(DomErrorType::IndexSizeError));
}

// ── Cache invalidation tests ────────────────────────────────────────────────

TEST(SVGTextElementCacheTests, GeometryIsCachedAcrossQueries) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 120 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABC</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  // First query populates cache.
  const double len1 = textElement.getComputedTextLength();
  // Second query should return same result from cache.
  const double len2 = textElement.getComputedTextLength();
  EXPECT_DOUBLE_EQ(len1, len2);
}

TEST(SVGTextElementCacheTests, SetTextLengthInvalidatesCache) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABCDEF</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  // textLength affects glyph positions, so use start position of last char.
  const Vector2d posBefore = ValueOrTestFailure(textElement.getStartPositionOfChar(5));

  // Setting textLength should invalidate the cache and change glyph positions.
  textElement.setTextLength(Lengthd(200.0, Lengthd::Unit::Px));
  const Vector2d posAfter = ValueOrTestFailure(textElement.getStartPositionOfChar(5));
  // The last character should have moved significantly.
  EXPECT_GT(std::abs(posAfter.x - posBefore.x), 10.0);
}

// With the default `lengthAdjust="spacing"`, the per-gap adjustment also accrues after the span's
// last character. SVG 2 does not define how following text moves; Chrome shifts it by the accrued
// amount, and the resvg references agree.
TEST(SVGTextElementPublicApiTests, TSpanTextLengthAdvancesFollowingText) {
  const auto layout = [](std::string_view spanAttributes) {
    return instantiateSubtree(std::string(R"(
    <svg viewBox="0 0 200 40">
      <text id="root" x="20" y="20" font-family="fallback-font" font-size="12px">Some<tspan
        id="span" )") + std::string(spanAttributes) +
                              R"(>long</tspan>text</text>
    </svg>
  )");
  };
  SVGDocument natural = layout("");
  SVGDocument adjusted = layout(R"(textLength="80")");

  auto naturalRoot = natural.querySelector("#root")->cast<SVGTextElement>();
  auto naturalSpan = natural.querySelector("#span")->cast<SVGTSpanElement>();
  auto root = adjusted.querySelector("#root")->cast<SVGTextElement>();
  auto span = adjusted.querySelector("#span")->cast<SVGTSpanElement>();
  const double adjustedStart = ValueOrTestFailure(span.getStartPositionOfChar(0)).x;
  const double adjustedEnd = ValueOrTestFailure(span.getEndPositionOfChar(3)).x;
  const double gapAdjustment =
      (ValueOrTestFailure(span.getStartPositionOfChar(1)).x - adjustedStart) -
      (ValueOrTestFailure(naturalSpan.getStartPositionOfChar(1)).x -
       ValueOrTestFailure(naturalSpan.getStartPositionOfChar(0)).x);
  const double naturalFollowingGap = ValueOrTestFailure(naturalRoot.getStartPositionOfChar(8)).x -
                                     ValueOrTestFailure(naturalSpan.getEndPositionOfChar(3)).x;

  EXPECT_NEAR(adjustedEnd - adjustedStart, 80.0, 0.5);
  EXPECT_THAT(gapAdjustment, testing::Gt(1.0));
  EXPECT_NEAR(ValueOrTestFailure(root.getStartPositionOfChar(8)).x - adjustedEnd,
              naturalFollowingGap + gapAdjustment, 1e-6);
}

TEST(SVGTextElementCacheTests, SetPositionInvalidatesCache) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">AB</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  const Vector2d startBefore = ValueOrTestFailure(textElement.getStartPositionOfChar(0));
  EXPECT_NEAR(startBefore.x, 10.0, 0.5);

  // Change X position.
  textElement.setX(Lengthd(50.0, Lengthd::Unit::Px));
  const Vector2d startAfter = ValueOrTestFailure(textElement.getStartPositionOfChar(0));
  EXPECT_NEAR(startAfter.x, 50.0, 0.5);
}

// Regression: the editor's font controls write presentation attributes onto the selected `<text>`
// element (`font-size`, `font-family`, `font-weight`, ...). Those are style inputs to text layout,
// so a write must drop the memoized `ComputedTextGeometryComponent` - both renderers draw straight
// out of that cache, and a stale entry makes every font control look like a no-op.
TEST(SVGTextElementCacheTests, FontSizeAttributeChangeInvalidatesCache) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABCDEF</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  // Prime the cache, the way the editor does when it measures the selection bounds.
  const double lengthBefore = textElement.getComputedTextLength();
  ASSERT_GT(lengthBefore, 0.0);

  textElement.setAttribute("font-size", "24px");

  // Doubling the font size doubles the advance width.
  EXPECT_THAT(textElement.getComputedTextLength(),
              testing::DoubleNear(lengthBefore * 2.0, lengthBefore * 0.05));
}

TEST(SVGTextElementCacheTests, TextAnchorAttributeChangeInvalidatesCache) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px">ABCDEF</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  const double length = textElement.getComputedTextLength();
  ASSERT_GT(length, 0.0);
  ASSERT_THAT(
      textElement.getStartPositionOfChar(0),
      testing::Optional(testing::Field("x", &Vector2d::x, testing::DoubleNear(100.0, 0.5))));

  textElement.setAttribute("text-anchor", "end");

  // `text-anchor: end` puts the *end* of the run on the anchor point.
  EXPECT_THAT(textElement.getStartPositionOfChar(0),
              testing::Optional(
                  testing::Field("x", &Vector2d::x, testing::DoubleNear(100.0 - length, 0.5))));
}

TEST(SVGTextElementCacheTests, StyleAttributeChangeInvalidatesCache) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABCDEF</text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  const double lengthBefore = textElement.getComputedTextLength();
  ASSERT_GT(lengthBefore, 0.0);

  textElement.setStyle("font-size: 24px");

  EXPECT_THAT(textElement.getComputedTextLength(),
              testing::DoubleNear(lengthBefore * 2.0, lengthBefore * 0.05));
}

// `font-size` inherits, so a write on an ancestor group must invalidate the text roots beneath it.
TEST(SVGTextElementCacheTests, InheritedFontChangeOnAncestorInvalidatesCache) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <g id="g">
        <text id="t" x="10" y="20" font-family="fallback-font">ABCDEF</text>
      </g>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto group = doc.querySelector("#g").value();
  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  group.setAttribute("font-size", "12px");
  const double lengthBefore = textElement.getComputedTextLength();
  ASSERT_GT(lengthBefore, 0.0);

  group.setAttribute("font-size", "24px");

  EXPECT_THAT(textElement.getComputedTextLength(),
              testing::DoubleNear(lengthBefore * 2.0, lengthBefore * 0.05));
}

// A write on a `<tspan>` must invalidate the enclosing `<text>` root's layout, not just its own.
TEST(SVGTextElementCacheTests, TSpanFontSizeAttributeChangeInvalidatesParent) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="root" x="10" y="20" font-family="fallback-font" font-size="12px"
        ><tspan id="span">ABC</tspan></text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto root = doc.querySelector("#root")->cast<SVGTextElement>();
  auto span = doc.querySelector("#span")->cast<SVGTSpanElement>();

  const double lengthBefore = root.getComputedTextLength();
  ASSERT_GT(lengthBefore, 0.0);

  span.setAttribute("font-size", "24px");

  EXPECT_THAT(root.getComputedTextLength(),
              testing::DoubleNear(lengthBefore * 2.0, lengthBefore * 0.05));
}

TEST(SVGTextElementCacheTests, TSpanPositionChangeInvalidatesParent) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="root" x="10" y="20" font-family="fallback-font" font-size="12px">
        A<tspan id="span">B</tspan>
      </text>
    </svg>
  )-",
                                       kExperimentalOptions);

  auto span = doc.querySelector("#span")->cast<SVGTSpanElement>();

  // Prime the cache.
  const Vector2d spanStartBefore = ValueOrTestFailure(span.getStartPositionOfChar(0));

  // Change dx on the tspan.
  span.setDx(Lengthd(20.0, Lengthd::Unit::Px));
  const Vector2d spanStartAfter = ValueOrTestFailure(span.getStartPositionOfChar(0));
  // The span's character should have moved by ~20px.
  EXPECT_NEAR(spanStartAfter.x - spanStartBefore.x, 20.0, 1.0);
}

// ── getRotationOfChar tests ─────────────────────────────────────────────────

TEST(SVGTextElementPublicApiTests, GetRotationOfCharWithRotateAttribute) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px"
            rotate="0 45 90">ABC</text>
    </svg>
  )-");

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  EXPECT_THAT(textElement.getRotationOfChar(0), testing::Optional(testing::DoubleEq(0.0)));
  EXPECT_THAT(textElement.getRotationOfChar(1), testing::Optional(testing::DoubleEq(45.0)));
  EXPECT_THAT(textElement.getRotationOfChar(2), testing::Optional(testing::DoubleEq(90.0)));
}

TEST(SVGTextElementPublicApiTests, GetRotationOfCharLastValueRepeats) {
  // Per SVG spec, the last rotate value is reused for remaining characters.
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px"
            rotate="15">ABCD</text>
    </svg>
  )-");

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  // All characters should get the single rotate value of 15.
  EXPECT_THAT(textElement.getRotationOfChar(0), testing::Optional(testing::DoubleEq(15.0)));
  EXPECT_THAT(textElement.getRotationOfChar(1), testing::Optional(testing::DoubleEq(15.0)));
  EXPECT_THAT(textElement.getRotationOfChar(2), testing::Optional(testing::DoubleEq(15.0)));
  EXPECT_THAT(textElement.getRotationOfChar(3), testing::Optional(testing::DoubleEq(15.0)));
}

// ── Word-spacing tests ──────────────────────────────────────────────────────

TEST(SVGTextElementPublicApiTests, WordSpacingAffectsCharacterPositions) {
  SVGDocument docNoSpacing = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">Hi World</text>
    </svg>
  )-");

  SVGDocument docWithSpacing = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px"
            style="word-spacing: 20px">Hi World</text>
    </svg>
  )-");

  auto textNoSpacing = docNoSpacing.querySelector("#t")->cast<SVGTextElement>();
  auto textWithSpacing = docWithSpacing.querySelector("#t")->cast<SVGTextElement>();

  // The character after the space ("W" at index 3) should be shifted right by the word-spacing.
  const double posWithout = ValueOrTestFailure(textNoSpacing.getStartPositionOfChar(3)).x;
  const double posWith = ValueOrTestFailure(textWithSpacing.getStartPositionOfChar(3)).x;

  // Word-spacing of 20px should shift characters after the space by ~20px.
  EXPECT_NEAR(posWith - posWithout, 20.0, 1.0);
}

// ── Letter-spacing tests ────────────────────────────────────────────────────

TEST(SVGTextElementPublicApiTests, LetterSpacingAffectsCharacterPositions) {
  SVGDocument docNoSpacing = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABC</text>
    </svg>
  )-");

  SVGDocument docWithSpacing = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px"
            style="letter-spacing: 10px">ABC</text>
    </svg>
  )-");

  auto textNoSpacing = docNoSpacing.querySelector("#t")->cast<SVGTextElement>();
  auto textWithSpacing = docWithSpacing.querySelector("#t")->cast<SVGTextElement>();

  // The third character 'C' (index 2) should be shifted right by letter-spacing * 2 (two gaps).
  const double posWithout = ValueOrTestFailure(textNoSpacing.getStartPositionOfChar(2)).x;
  const double posWith = ValueOrTestFailure(textWithSpacing.getStartPositionOfChar(2)).x;

  // Letter-spacing of 10px applied twice (A->B and B->C) should shift C by ~20px.
  EXPECT_NEAR(posWith - posWithout, 20.0, 1.0);
}

// ── Text-anchor tests ───────────────────────────────────────────────────────

TEST(SVGTextElementPublicApiTests, TextAnchorMiddleShiftsStartPosition) {
  SVGDocument docStart = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px"
            text-anchor="start">ABC</text>
    </svg>
  )-");

  SVGDocument docMiddle = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px"
            text-anchor="middle">ABC</text>
    </svg>
  )-");

  auto textStart = docStart.querySelector("#t")->cast<SVGTextElement>();
  auto textMiddle = docMiddle.querySelector("#t")->cast<SVGTextElement>();

  const double startX = ValueOrTestFailure(textStart.getStartPositionOfChar(0)).x;
  const double middleX = ValueOrTestFailure(textMiddle.getStartPositionOfChar(0)).x;

  // With text-anchor:middle, the text is shifted left by half the text length.
  const double textLen = textStart.getComputedTextLength();
  EXPECT_NEAR(startX - middleX, textLen / 2.0, 1.0);
}

TEST(SVGTextElementPublicApiTests, TextAnchorEndShiftsStartPosition) {
  SVGDocument docStart = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px"
            text-anchor="start">ABC</text>
    </svg>
  )-");

  SVGDocument docEnd = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px"
            text-anchor="end">ABC</text>
    </svg>
  )-");

  auto textStart = docStart.querySelector("#t")->cast<SVGTextElement>();
  auto textEnd = docEnd.querySelector("#t")->cast<SVGTextElement>();

  const double startX = ValueOrTestFailure(textStart.getStartPositionOfChar(0)).x;
  const double endX = ValueOrTestFailure(textEnd.getStartPositionOfChar(0)).x;

  // With text-anchor:end, the text is shifted left by the full text length.
  const double textLen = textStart.getComputedTextLength();
  EXPECT_NEAR(startX - endX, textLen, 1.0);
}

// `start` and `end` name logical edges: an rtl chunk starts at its right edge, so its default
// anchor places the text where an ltr `end` anchor does, and its `end` where an ltr `start` does.
TEST(SVGTextElementPublicApiTests, RtlDirectionMirrorsStartAndEndAnchors) {
  const auto firstCharacterX = [](std::string_view attributes) {
    SVGDocument document =
        instantiateSubtree(std::string(R"-(<svg viewBox="0 0 300 40">
      <g )-") + std::string(attributes) +
                           R"-(><text id="t" x="100" y="20" font-family="fallback-font"
        font-size="12px">ABC</text></g>
    </svg>)-");
    return ValueOrTestFailure(
               document.querySelector("#t")->cast<SVGTextElement>().getStartPositionOfChar(0))
        .x;
  };

  const double ltrStart = firstCharacterX(R"(text-anchor="start")");
  const double ltrMiddle = firstCharacterX(R"(text-anchor="middle")");
  const double ltrEnd = firstCharacterX(R"(text-anchor="end")");
  ASSERT_THAT(ltrStart - ltrEnd, testing::Gt(10.0)) << "the anchors must be distinguishable";

  // Both properties inherit from the group into the text.
  EXPECT_THAT(firstCharacterX(R"(direction="rtl")"), testing::DoubleNear(ltrEnd, 1e-6));
  EXPECT_THAT(firstCharacterX(R"(direction="rtl" text-anchor="end")"),
              testing::DoubleNear(ltrStart, 1e-6));
  EXPECT_THAT(firstCharacterX(R"(direction="rtl" text-anchor="middle")"),
              testing::DoubleNear(ltrMiddle, 1e-6));
  // The CSS declaration matches the presentation attribute.
  EXPECT_THAT(firstCharacterX(R"(style="direction: rtl")"), testing::DoubleNear(ltrEnd, 1e-6));
}

// A chunk that starts without an absolute x continues from the current text position. A
// right-to-left pen runs leftward from the chunk origin, so it ends one chunk width left of it;
// anchoring applies afterwards and does not move that position. Trailing spacing lands on the
// leftward side, while `dx` stays a physical shift.
TEST(SVGTextElementPublicApiTests, RtlChunkWithoutAbsoluteXContinuesLeftward) {
  struct Layout {
    double aStart, bEnd, cStart, dEnd;
  };
  const auto layOut = [](std::string_view textAttributes, std::string_view tspanAttributes) {
    SVGDocument document =
        instantiateSubtree(std::string(R"-(<svg viewBox="0 0 300 60">
      <text id="t" x="200" y="20" font-family="fallback-font" font-size="12px" )-") +
                           std::string(textAttributes) + R"-(>AB<tspan y="40" )-" +
                           std::string(tspanAttributes) + R"-(>CD</tspan></text></svg>)-");
    const auto text = document.querySelector("#t")->cast<SVGTextElement>();
    return Layout{ValueOrTestFailure(text.getStartPositionOfChar(0)).x,
                  ValueOrTestFailure(text.getEndPositionOfChar(1)).x,
                  ValueOrTestFailure(text.getStartPositionOfChar(2)).x,
                  ValueOrTestFailure(text.getEndPositionOfChar(3)).x};
  };
  const Layout ltr = layOut("", "");
  const double widthAB = ltr.bEnd - ltr.aStart;
  const double widthCD = ltr.dEnd - ltr.cStart;
  EXPECT_THAT(ltr.cStart, testing::DoubleNear(ltr.bEnd, 1e-6)) << "ltr: CD starts where AB ends";

  // start: AB ends at 200, so the pen ends at its left edge and CD ends there.
  const Layout start = layOut(R"(direction="rtl")", "");
  EXPECT_THAT(start.bEnd, testing::DoubleNear(200.0, 1e-6));
  EXPECT_THAT(start.dEnd, testing::DoubleNear(200.0 - widthAB, 1e-6));
  EXPECT_THAT(start.cStart, testing::Lt(start.aStart)) << "CD is left of AB";

  // middle: the pen still ends one AB width left of 200, and CD centers there.
  const Layout middle = layOut(R"(direction="rtl" text-anchor="middle")", "");
  EXPECT_THAT((middle.cStart + middle.dEnd) / 2.0, testing::DoubleNear(200.0 - widthAB, 1e-6));

  // end: AB starts at 200; CD starts at the pen end, one AB width left of 200.
  const Layout endAnchor = layOut(R"(direction="rtl" text-anchor="end")", "");
  EXPECT_THAT(endAnchor.aStart, testing::DoubleNear(200.0, 1e-6));
  EXPECT_THAT(endAnchor.cStart, testing::DoubleNear(200.0 - widthAB, 1e-6));

  // Trailing letter-spacing separates CD from AB on the left, by the gap ltr leaves on the right.
  const Layout ltrSpaced = layOut(R"(letter-spacing="3")", "");
  const Layout rtlSpaced = layOut(R"(direction="rtl" letter-spacing="3")", "");
  const double gap = ltrSpaced.cStart - ltrSpaced.bEnd;
  ASSERT_THAT(gap, testing::Gt(1.0)) << "letter-spacing must leave a visible gap";
  EXPECT_THAT(rtlSpaced.aStart - rtlSpaced.dEnd, testing::DoubleNear(gap, 1e-6));

  // Unpositioned ltr chunks in an rtl paragraph still follow the paragraph leftward: CD ends at
  // AB's left edge, and EF ends at CD's left edge.
  {
    SVGDocument document = instantiateSubtree(R"-(<svg viewBox="0 0 300 80">
      <text id="t" x="200" y="20" font-family="fallback-font" font-size="12px" direction="rtl">AB<tspan
        direction="ltr" y="40">CD</tspan><tspan direction="ltr" y="60">EF</tspan></text></svg>)-");
    const auto text = document.querySelector("#t")->cast<SVGTextElement>();
    EXPECT_THAT(
        text.getEndPositionOfChar(3),
        testing::Optional(testing::Field(
            "x", &Vector2d::x,
            testing::DoubleNear(ValueOrTestFailure(text.getStartPositionOfChar(0)).x, 1e-6))))
        << "CD ends at AB's pen end, its left edge";
    EXPECT_THAT(
        text.getEndPositionOfChar(5),
        testing::Optional(testing::Field(
            "x", &Vector2d::x,
            testing::DoubleNear(ValueOrTestFailure(text.getStartPositionOfChar(2)).x, 1e-6))))
        << "EF ends where CD starts";
  }

  // dx is a physical shift: it moves CD right even in an rtl paragraph.
  const Layout shifted = layOut(R"(direction="rtl")", R"(dx="5")");
  EXPECT_THAT(shifted.dEnd, testing::DoubleNear(start.dEnd + 5.0, 1e-6));
  EXPECT_THAT(shifted.dEnd - shifted.cStart, testing::DoubleNear(widthCD, 1e-6));
}

// Unpositioned chunks follow the paragraph direction of the `<text>` element, not their own: in a
// left-to-right paragraph an rtl chunk without an absolute x starts at the current text position
// and extends rightward, and the pen leaves it at its right edge.
TEST(SVGTextElementPublicApiTests, RtlChunkInLtrParagraphContinuesRightward) {
  SVGDocument document = instantiateSubtree(R"-(<svg viewBox="0 0 300 80">
    <text id="t" x="20" y="20" font-family="fallback-font" font-size="12px">AB<tspan
      direction="rtl" y="40">CD</tspan><tspan y="60">EF</tspan></text></svg>)-");
  const auto text = document.querySelector("#t")->cast<SVGTextElement>();
  const double abEnd = ValueOrTestFailure(text.getEndPositionOfChar(1)).x;
  const double cdLeft = std::min(ValueOrTestFailure(text.getStartPositionOfChar(2)).x,
                                 ValueOrTestFailure(text.getEndPositionOfChar(3)).x);
  const double cdRight = std::max(ValueOrTestFailure(text.getStartPositionOfChar(2)).x,
                                  ValueOrTestFailure(text.getEndPositionOfChar(3)).x);
  EXPECT_THAT(cdLeft, testing::DoubleNear(abEnd, 1e-6)) << "CD starts at AB's right edge";
  EXPECT_THAT(
      text.getStartPositionOfChar(4),
      testing::Optional(testing::Field("x", &Vector2d::x, testing::DoubleNear(cdRight, 1e-6))))
      << "EF continues at CD's right edge";
}

MATCHER(IsInIncreasingOrder, "is in increasing order") {
  return std::is_sorted(arg.begin(), arg.end());
}

/// The horizontal center of each of the first \p count characters of the `#t` element. Centers do
/// not depend on which edge a right-to-left character reports as its start.
std::vector<double> CharacterCenters(SVGDocument& document, long count) {
  const auto text = document.querySelector("#t")->cast<SVGTextElement>();
  std::vector<double> centers;
  for (long index = 0; index < count; ++index) {
    const Box2d extent = ValueOrTestFailure(text.getExtentOfChar(index));
    centers.push_back((extent.topLeft.x + extent.bottomRight.x) / 2.0);
  }
  return centers;
}

// `unicode-bidi` on a `tspan` places bidi controls around its content, as the CSS Writing Modes
// table defines; `direction` picks each control's direction.
TEST(SVGTextElementPublicApiTests, TspanUnicodeBidiEnclosesItsContentInControls) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Returns the centers of the six characters of "ab" + "cd" (the tspan) + "ef".
  const auto layOut = [](std::string_view textAttributes, std::string_view tspanAttributes) {
    SVGDocument document = instantiateSubtree(
        std::string(R"-(<svg viewBox="0 0 300 40"><text id="t" x="20" y="20" )-") +
        R"-(font-family="fallback-font" font-size="12px" )-" + std::string(textAttributes) +
        R"-(>ab<tspan )-" + std::string(tspanAttributes) + R"-(>cd</tspan>ef</text></svg>)-");
    return CharacterCenters(document, 6);
  };

  ASSERT_THAT(layOut("", ""), IsInIncreasingOrder());
  // `direction` alone, or `unicode-bidi: normal`, adds no controls around Latin letters.
  EXPECT_THAT(layOut("", R"(direction="rtl")"), IsInIncreasingOrder());
  EXPECT_THAT(layOut("", R"(direction="rtl" unicode-bidi="embed")"), IsInIncreasingOrder())
      << "an rtl embedding keeps left-to-right letters in order";

  for (const std::string_view value : {"bidi-override", "isolate-override"}) {
    SCOPED_TRACE(value);
    const auto x =
        layOut("", std::string(R"(direction="rtl" unicode-bidi=")") + std::string(value) + "\"");
    // Only the tspan's own letters run right to left, between `b` and `e`.
    EXPECT_THAT(x[3], testing::Lt(x[2])) << "d is left of c";
    EXPECT_THAT(x[1], testing::Lt(x[3])) << "the override stays after b";
    EXPECT_THAT(x[2], testing::Lt(x[4])) << "and before e";
  }

  // A left-to-right override inside a right-to-left override keeps its own letters in order.
  {
    SVGDocument document = instantiateSubtree(R"-(<svg viewBox="0 0 300 40"><text id="t" x="200"
      y="20" font-family="fallback-font" font-size="12px" direction="rtl"
      unicode-bidi="bidi-override">ab<tspan direction="ltr" unicode-bidi="isolate-override">cd</tspan>ef</text></svg>)-");
    const auto x = CharacterCenters(document, 4);
    EXPECT_THAT(x[3], testing::Gt(x[2])) << "d stays right of c";
    EXPECT_THAT(x[1], testing::Lt(x[0])) << "the enclosing override still reverses ab";
  }
}

// `unicode-bidi: plaintext` on a `tspan` isolates its content with a direction detected from its
// first strong character (FSI ... PDI), where `isolate` uses the element's `direction`.
TEST(SVGTextElementPublicApiTests, PlaintextTspanIsolatesWithItsDetectedDirection) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto layOut = [](std::string_view unicodeBidi) {
    SVGDocument document = instantiateSubtree(
        std::string(R"-(<svg viewBox="0 0 300 40"><text id="t" x="20" y="20" )-") +
        R"-(font-family="fallback-font" font-size="12px">ab<tspan direction="rtl" )-" +
        "unicode-bidi=\"" + std::string(unicodeBidi) + R"-(">!c</tspan></text></svg>)-");
    return CharacterCenters(document, 4);
  };
  // In an rtl isolate the leading `!` takes the isolate's direction and lands right of `c`.
  const auto isolated = layOut("isolate");
  EXPECT_THAT(isolated[2], testing::Gt(isolated[3])) << "! is right of c";
  // Plaintext detects `c`, a left-to-right letter, so `!` stays before it.
  EXPECT_THAT(layOut("plaintext"), IsInIncreasingOrder());
}

// Embeddings nested past the UAX #9 maximum depth of 125 overflow: the innermost override no
// longer opens a level, while the same override at a shallow depth still reverses its letters.
TEST(SVGTextElementPublicApiTests, OverrideNestedPastTheMaximumDepthIsIgnored) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const auto layOut = [](int depth) {
    std::string markup = R"-(<svg viewBox="0 0 300 40"><text id="t" x="20" y="20" )-"
                         R"-(font-family="fallback-font" font-size="12px">)-";
    for (int level = 0; level < depth; ++level) {
      markup += level % 2 == 0 ? R"(<tspan direction="rtl" unicode-bidi="embed">)"
                               : R"(<tspan direction="ltr" unicode-bidi="embed">)";
    }
    markup += R"(<tspan direction="rtl" unicode-bidi="bidi-override">ab</tspan>)";
    for (int level = 0; level < depth; ++level) {
      markup += "</tspan>";
    }
    markup += "</text></svg>";
    SVGDocument document = instantiateSubtree(markup);
    return CharacterCenters(document, 2);
  };
  const auto shallow = layOut(3);
  EXPECT_THAT(shallow[1], testing::Lt(shallow[0])) << "the override reverses ab";
  EXPECT_THAT(layOut(130), IsInIncreasingOrder()) << "the overflowing override is ignored";
}

// An element whose override spans an absolute position closes its controls at the end of one
// paragraph and reopens them in the next, so both chunks run right to left.
TEST(SVGTextElementPublicApiTests, TspanOverrideReopensAcrossChunks) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument document = instantiateSubtree(R"-(<svg viewBox="0 0 300 40"><text id="t" x="20"
    y="20" font-family="fallback-font" font-size="12px"><tspan direction="rtl"
    unicode-bidi="bidi-override" x="20 120">abc</tspan></text></svg>)-");
  const auto x = CharacterCenters(document, 3);
  EXPECT_THAT(x[1], testing::Gt(100.0)) << "b is in the second chunk";
  EXPECT_THAT(x[2], testing::Lt(x[1])) << "c is left of b inside the second chunk";
}

// `unicode-bidi: plaintext` on the `<text>` element takes each paragraph's base direction from
// its first strong character instead of `direction`.
TEST(SVGTextElementPublicApiTests, PlaintextDetectsTheParagraphBaseDirection) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  // Returns the start positions of `b` and of the period in "ab.".
  const auto layOut = [](std::string_view attributes) {
    SVGDocument document = instantiateSubtree(
        std::string(R"-(<svg viewBox="0 0 300 40"><text id="t" x="100" y="20" )-") +
        R"-(font-family="fallback-font" font-size="12px" )-" + std::string(attributes) +
        R"-(>ab.</text></svg>)-");
    const auto text = document.querySelector("#t")->cast<SVGTextElement>();
    return std::pair(ValueOrTestFailure(text.getStartPositionOfChar(1)).x,
                     ValueOrTestFailure(text.getStartPositionOfChar(2)).x);
  };
  {
    const auto [b, period] = layOut("");
    EXPECT_THAT(period, testing::Gt(b)) << "the period follows the word";
  }
  {
    // An rtl base sends the trailing neutral to the visual start of the line.
    const auto [b, period] = layOut(R"(direction="rtl")");
    EXPECT_THAT(period, testing::Lt(b)) << "the period moves left of the word";
  }
  {
    // Plaintext finds `a`, a left-to-right letter, first, so the period stays after the word.
    const auto [b, period] = layOut(R"(direction="rtl" unicode-bidi="plaintext")");
    EXPECT_THAT(period, testing::Gt(b)) << "the period follows the word";
  }
}

// Under `unicode-bidi: plaintext`, `text-anchor` and the continuation of an unpositioned chunk
// follow each paragraph's detected direction, as CSS resolves `start` and `end` against the
// paragraph's direction, not the `direction` property.
TEST(SVGTextElementPublicApiTests, PlaintextAnchorsAndContinuesInTheDetectedDirection) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  {
    // Both paragraphs detect left to right despite `direction="rtl"`: "ab" starts at x and "cd",
    // a chunk without an absolute x, continues rightward from its right edge.
    SVGDocument document = instantiateSubtree(R"-(<svg viewBox="0 0 300 80">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px" direction="rtl"
        unicode-bidi="plaintext">ab<tspan y="40">cd</tspan></text></svg>)-");
    const auto text = document.querySelector("#t")->cast<SVGTextElement>();
    EXPECT_THAT(
        text.getStartPositionOfChar(0),
        testing::Optional(testing::Field("x", &Vector2d::x, testing::DoubleNear(100.0, 1e-6))))
        << "ab starts at x";
    EXPECT_THAT(text.getStartPositionOfChar(2),
                testing::Optional(testing::Field(
                    "x", &Vector2d::x,
                    testing::DoubleNear(ValueOrTestFailure(text.getEndPositionOfChar(1)).x, 1e-6))))
        << "cd continues at ab's right edge";
  }
  {
    // A Hebrew paragraph detects right to left despite the default `direction="ltr"`, so its
    // start, the right edge, sits at x.
    SVGDocument document = instantiateSubtree(R"-(<svg viewBox="0 0 300 40">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px"
        unicode-bidi="plaintext">&#x5d0;&#x5d1;</text></svg>)-");
    const auto text = document.querySelector("#t")->cast<SVGTextElement>();
    const std::vector<double> edges{ValueOrTestFailure(text.getStartPositionOfChar(0)).x,
                                    ValueOrTestFailure(text.getEndPositionOfChar(0)).x,
                                    ValueOrTestFailure(text.getStartPositionOfChar(1)).x,
                                    ValueOrTestFailure(text.getEndPositionOfChar(1)).x};
    const auto [left, right] = std::minmax_element(edges.begin(), edges.end());
    ASSERT_THAT(*right - *left, testing::Gt(1.0)) << "the letters have advances";
    EXPECT_THAT(*right, testing::DoubleNear(100.0, 1e-6)) << "the word's right edge is at x";
  }
}

/// The leftmost and rightmost start or end position of characters [first, first + count) of the
/// `#t` element.
std::pair<double, double> HorizontalSpan(SVGDocument& document, long first, long count) {
  const auto text = document.querySelector("#t")->cast<SVGTextElement>();
  std::vector<double> edges;
  for (long index = first; index < first + count; ++index) {
    edges.push_back(ValueOrTestFailure(text.getStartPositionOfChar(index)).x);
    edges.push_back(ValueOrTestFailure(text.getEndPositionOfChar(index)).x);
  }
  const auto [left, right] = std::minmax_element(edges.begin(), edges.end());
  return {*left, *right};
}

/// Lays out \p content in a `<text>` at x = 100 with `unicode-bidi: plaintext` and \p attributes.
SVGDocument LayOutPlaintext(std::string_view attributes, std::string_view content) {
  return instantiateSubtree(
      std::string(R"-(<svg viewBox="0 0 300 80"><text id="t" x="100" y="20" )-") +
      R"-(font-family="fallback-font" font-size="12px" unicode-bidi="plaintext" )-" +
      std::string(attributes) + ">" + std::string(content) + "</text></svg>");
}

// With no strong character, UAX #9 rule P3 gives a plaintext paragraph level 0, left to right,
// whatever `direction` says: the neutral text starts at x as a left-to-right chunk does.
TEST(SVGTextElementPublicApiTests, PlaintextWithoutStrongCharactersIsLeftToRight) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  SVGDocument plaintext = LayOutPlaintext(R"(direction="rtl")", "!?");
  const auto [left, right] = HorizontalSpan(plaintext, 0, 2);
  ASSERT_THAT(right - left, testing::Gt(1.0)) << "the characters have advances";
  EXPECT_THAT(left, testing::DoubleNear(100.0, 1e-6)) << "the text starts at x";

  SVGDocument rtl = instantiateSubtree(R"-(<svg viewBox="0 0 300 40"><text id="t" x="100"
    y="20" font-family="fallback-font" font-size="12px" direction="rtl">!?</text></svg>)-");
  EXPECT_THAT(HorizontalSpan(rtl, 0, 2).second, testing::DoubleNear(100.0, 1e-6))
      << "without plaintext the rtl base ends the text at x";
}

// `middle` centers a chunk on x in either detected direction, and `end` names the edge opposite
// the detected start: the left edge of a right-to-left paragraph, the right edge of a
// left-to-right one, whatever `direction` says.
TEST(SVGTextElementPublicApiTests, PlaintextMiddleAndEndAnchorsFollowTheDetectedDirection) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  {
    SVGDocument document = LayOutPlaintext(R"(text-anchor="end")", "&#x5d0;&#x5d1;");
    const auto [left, right] = HorizontalSpan(document, 0, 2);
    ASSERT_THAT(right - left, testing::Gt(1.0));
    EXPECT_THAT(left, testing::DoubleNear(100.0, 1e-6)) << "an rtl paragraph ends at its left";
  }
  {
    SVGDocument document = LayOutPlaintext(R"(text-anchor="end" direction="rtl")", "ab");
    EXPECT_THAT(HorizontalSpan(document, 0, 2).second, testing::DoubleNear(100.0, 1e-6))
        << "an ltr paragraph ends at its right";
  }
  for (const std::string_view content : {"ab", "&#x5d0;&#x5d1;"}) {
    SCOPED_TRACE(content);
    SVGDocument document = LayOutPlaintext(R"(text-anchor="middle" direction="rtl")", content);
    const auto [left, right] = HorizontalSpan(document, 0, 2);
    EXPECT_THAT((left + right) / 2.0, testing::DoubleNear(100.0, 1e-6)) << "centered on x";
  }
}

// SVG does not define how an unpositioned chunk continues from a paragraph of the opposite
// direction. Donner leaves the pen where the previous paragraph's direction ends it and starts
// the next chunk there at its own start edge, so the two chunks share that edge.
TEST(SVGTextElementPublicApiTests, PlaintextChunksOfOppositeDirectionsShareAnEdge) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  {
    // "ab" ends at its right edge; the Hebrew chunk starts there with its right edge.
    SVGDocument document = LayOutPlaintext("", R"(ab<tspan y="40">&#x5d0;&#x5d1;</tspan>)");
    const auto latin = HorizontalSpan(document, 0, 2);
    const auto hebrew = HorizontalSpan(document, 2, 2);
    EXPECT_THAT(latin.first, testing::DoubleNear(100.0, 1e-6));
    EXPECT_THAT(hebrew.second, testing::DoubleNear(latin.second, 1e-6));
  }
  {
    // The Hebrew chunk ends at its left edge; "ab" starts there with its left edge.
    SVGDocument document = LayOutPlaintext("", R"(&#x5d0;&#x5d1;<tspan y="40">ab</tspan>)");
    const auto hebrew = HorizontalSpan(document, 0, 2);
    const auto latin = HorizontalSpan(document, 2, 2);
    EXPECT_THAT(hebrew.second, testing::DoubleNear(100.0, 1e-6));
    EXPECT_THAT(latin.first, testing::DoubleNear(hebrew.first, 1e-6));
  }
}

// `unicode-bidi` is not inherited: an override on the `<text>` element reverses its letters, while
// the same override on an enclosing group leaves the text's normal reordering alone.
TEST(SVGTextElementPublicApiTests, BidiOverrideAppliesOnlyToTheTextElementItself) {
  const auto letterOrder = [](std::string_view groupAttributes, std::string_view textAttributes) {
    SVGDocument document = instantiateSubtree(
        std::string(R"-(<svg viewBox="0 0 300 40"><g )-") + std::string(groupAttributes) +
        R"-(><text id="t" x="100" y="20" font-family="fallback-font" font-size="12px" )-" +
        std::string(textAttributes) + R"-(>ab</text></g></svg>)-");
    const auto text = document.querySelector("#t")->cast<SVGTextElement>();
    return ValueOrTestFailure(text.getStartPositionOfChar(1)).x -
           ValueOrTestFailure(text.getStartPositionOfChar(0)).x;
  };

  // Normal rtl reordering keeps the Latin word in order: `b` stays right of `a`.
  EXPECT_THAT(letterOrder(R"(direction="rtl")", ""), testing::Gt(0.0));
  if (IsTextBuiltIn()) {
    // The override on the text element runs every letter right to left.
    EXPECT_THAT(letterOrder(R"(direction="rtl")", R"(unicode-bidi="bidi-override")"),
                testing::Lt(0.0));
    EXPECT_THAT(letterOrder(R"(direction="rtl")", R"(unicode-bidi="isolate-override")"),
                testing::Lt(0.0));
  }
  // On the group it does not reach the text.
  EXPECT_THAT(letterOrder(R"(direction="rtl" unicode-bidi="bidi-override")", ""), testing::Gt(0.0));
  // A left-to-right override leaves left-to-right text unchanged.
  EXPECT_THAT(letterOrder("", R"(unicode-bidi="bidi-override")"), testing::Gt(0.0));
}

// ── Multiple tspan positioning tests ────────────────────────────────────────

TEST(SVGTextElementPublicApiTests, MultipleTSpanPerCharacterPositioning) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 300 40">
      <text id="root" x="10 30" y="20" font-family="fallback-font" font-size="12px">
        A<tspan id="span" x="50 70">BC</tspan>
      </text>
    </svg>
  )-");

  auto root = doc.querySelector("#root")->cast<SVGTextElement>();

  // Character 'A' should be at x=10.
  EXPECT_THAT(root.getStartPositionOfChar(0),
              testing::Optional(testing::Field("x", &Vector2d::x, testing::DoubleNear(10.0, 0.5))));

  // Character 'B' (first in tspan) should be at x=50 (tspan's own x overrides).
  EXPECT_THAT(root.getStartPositionOfChar(1),
              testing::Optional(testing::Field("x", &Vector2d::x, testing::DoubleNear(50.0, 0.5))));

  // Character 'C' (second in tspan) should be at x=70.
  EXPECT_THAT(root.getStartPositionOfChar(2),
              testing::Optional(testing::Field("x", &Vector2d::x, testing::DoubleNear(70.0, 0.5))));
}

// ── convertToPath tests ─────────────────────────────────────────────────────

TEST(SVGTextElementPublicApiTests, ConvertToPathReturnsPathPerGlyph) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABCD</text>
    </svg>
  )-");

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  const std::vector<Path> paths = textElement.convertToPath();
  // Each character should produce one path.
  EXPECT_EQ(static_cast<long>(paths.size()), textElement.getNumberOfChars());

  // Each path should be non-empty (all of A, B, C, D have outlines).
  for (const auto& path : paths) {
    EXPECT_FALSE(path.empty());
  }
}

// ── objectBoundingBox vs inkBoundingBox tests ───────────────────────────────

TEST(SVGTextElementPublicApiTests, ObjectBoundingBoxDiffersFromInkBoundingBox) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">Tg</text>
    </svg>
  )-");

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  const Box2d inkBounds = textElement.inkBoundingBox();
  const Box2d objectBounds = textElement.objectBoundingBox();

  // Both should be valid (non-empty) boxes.
  EXPECT_GT(inkBounds.width(), 0.0);
  EXPECT_GT(inkBounds.height(), 0.0);
  EXPECT_GT(objectBounds.width(), 0.0);
  EXPECT_GT(objectBounds.height(), 0.0);

  // objectBoundingBox accounts for line-height and baseline, so it should typically
  // be taller than the ink bounds. At minimum they should differ in some dimension.
  EXPECT_NE(inkBounds, objectBounds);
}

// ── getCharNumAtPosition tests ──────────────────────────────────────────────

TEST(SVGTextElementPublicApiTests, GetCharNumAtPositionFindsCorrectChar) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="10" y="20" font-family="fallback-font" font-size="12px">ABC</text>
    </svg>
  )-");

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  // Use the center of each character's extent to verify lookup.
  for (long i = 0; i < textElement.getNumberOfChars(); ++i) {
    const Box2d extent =
        ValueOrTestFailure(textElement.getExtentOfChar(static_cast<std::size_t>(i)));
    const Vector2d center = (extent.topLeft + extent.bottomRight) * 0.5;
    EXPECT_EQ(textElement.getCharNumAtPosition(center), i) << "Failed for character index " << i;
  }
}

TEST(SVGTextElementPublicApiTests, GetCharNumAtPositionReturnsNegativeForMiss) {
  SVGDocument doc = instantiateSubtree(R"-(
    <svg viewBox="0 0 200 40">
      <text id="t" x="100" y="20" font-family="fallback-font" font-size="12px">A</text>
    </svg>
  )-");

  auto textElement = doc.querySelector("#t")->cast<SVGTextElement>();

  // A point far away from the text should return -1.
  EXPECT_EQ(textElement.getCharNumAtPosition(Vector2d(0.0, 0.0)), -1);
}

/// Holding the list of one attribute while reading others, or changing it, keeps its values.
TEST(SVGTextElementTests, PositionListsAreIndependentCopies) {
  auto text = instantiateSubtreeElementAs<SVGTextElement>(
      R"(<text x="1 2" y="3" dx="4 5" dy="6" rotate="7 8">AB</text>)", kExperimentalOptions);

  const auto& x = text->xList();
  const auto& y = text->yList();
  const auto& dx = text->dxList();
  const auto& dy = text->dyList();
  const auto& rotate = text->rotateList();
  text->setX(Lengthd(100));
  text->setRotate(200.0);

  EXPECT_THAT(x, testing::ElementsAre(Lengthd(1), Lengthd(2)));
  EXPECT_THAT(y, testing::ElementsAre(Lengthd(3)));
  EXPECT_THAT(dx, testing::ElementsAre(Lengthd(4), Lengthd(5)));
  EXPECT_THAT(dy, testing::ElementsAre(Lengthd(6)));
  EXPECT_THAT(rotate, testing::ElementsAre(7.0, 8.0));
  EXPECT_THAT(text->xList(), testing::ElementsAre(Lengthd(100)));
  EXPECT_THAT(text->rotateList(), testing::ElementsAre(200.0));
}

}  // namespace donner::svg
