#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::Optional;

namespace donner::svg {
namespace {

using css::Color;
using css::RGBA;

/// Renders \p source, parsed as a whole file. The bitmap is empty if it does not parse.
RendererBitmap RenderFile(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  ParseResult<SVGDocument> parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError());
  if (parsed.hasError()) {
    return {};
  }
  SVGDocument document = std::move(parsed.result());
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// The bitmap a 16x16 file renders to when one opaque \p color covers it.
RendererBitmap SolidBitmap(RGBA color) {
  RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(16, 16);
  bitmap.rowBytes = 16 * 4;
  bitmap.alphaType = AlphaType::Unpremultiplied;
  for (int i = 0; i < 16 * 16; ++i) {
    bitmap.pixels.insert(bitmap.pixels.end(), {color.r, color.g, color.b, color.a});
  }
  return bitmap;
}

/// A 16x16 file with \p stylesheet and one rect that covers it. The file also has the kinds of
/// node that are not elements.
std::string RectFile(std::string_view stylesheet) {
  return "<?xml version=\"1.0\"?><!-- before --><?before data?>"
         "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\"><style>" +
         std::string(stylesheet) +
         "</style><!-- inside --><?inside data?>text<![CDATA[data]]>"
         "<rect id=\"r\" class=\"c\" width=\"16\" height=\"16\"/></svg><!-- after -->";
}

const RGBA kRed(255, 0, 0, 255);
const RGBA kBlack(0, 0, 0, 255);

TEST(SVGStyleCascadeTests, DefinedPseudoClassRenders) {
  editor::tests::CompareBitmapToBitmap(RenderFile(RectFile(":defined { fill: red }")),
                                       SolidBitmap(kRed), "defined",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGStyleCascadeTests, DefinedPseudoClassInsideIsRenders) {
  editor::tests::CompareBitmapToBitmap(RenderFile(RectFile(":is(:defined) { fill: red }")),
                                       SolidBitmap(kRed), "is_defined",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGStyleCascadeTests, NotDefinedPseudoClassRenders) {
  editor::tests::CompareBitmapToBitmap(RenderFile(RectFile("*:not(:defined) { stroke-width: 2 }")),
                                       SolidBitmap(kBlack), "not_defined",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGStyleCascadeTests, DefinedPseudoClassInEmbeddedImageRenders) {
  const std::string inner = RectFile(":defined { fill: red }");
  const std::string outer =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\">"
      "<image width=\"16\" height=\"16\" href=\"data:image/svg+xml;base64," +
      EncodeBase64Data(
          std::span(reinterpret_cast<const std::uint8_t*>(inner.data()), inner.size())) +
      "\"/></svg>";
  editor::tests::CompareBitmapToBitmap(RenderFile(outer), SolidBitmap(kRed),
                                       "defined_in_embedded_image",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGStyleCascadeTests, DefinedPseudoClassDoesNotMatchRawXmlElement) {
  auto [document, rect] = instantiateSubtreeElement(R"svg(
    <rect id="r" width="5" height="6"/>
    <style>
      :defined:not(rect) { stroke-width: 7 }
      :not(:defined):not(rect) { stroke-width: 3 }
    </style>
  )svg");
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode node = xml::XMLNode::TryCast(rect.unsafeEntityHandle()).value();
  xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "wrapper");
  node.parentElement().value().appendChild(wrapper);
  wrapper.appendChild(node);

  // The rect matches neither rule, so it inherits the raw XML element's value.
  EXPECT_THAT(rect.getComputedStyle().strokeWidth.get(),
              Optional(testing::Eq(Lengthd(3, Lengthd::Unit::None))));
}

// The cascade also styles the document node and the nodes before the root element. Rules whose
// selector does not parse are dropped, so this checks that the rest are safe to match, not what
// they match.
TEST(SVGStyleCascadeTests, SelectorFormsRenderWithNodesThatAreNotElements) {
  constexpr std::string_view kSelectors[] = {
      ":root",
      ":scope",
      ":empty",
      ":first-child",
      ":last-child",
      ":only-child",
      ":first-of-type",
      ":last-of-type",
      ":only-of-type",
      ":defined",
      ":nth-child(n)",
      ":nth-child(2n+1 of :defined)",
      ":nth-last-child(n)",
      ":nth-last-child(n of :defined)",
      ":nth-of-type(n)",
      ":nth-last-of-type(n)",
      ":is(rect, :defined)",
      ":where(:defined)",
      ":not(:defined)",
      ":not(rect)",
      ":has(> :defined)",
      ":has(:defined)",
      ":has(+ :defined)",
      ":has(~ :defined)",
      ":hover",
      ":unknown",
      ":unknown(1)",
      "::before",
      "*",
      "rect",
      "#r",
      ".c",
      "[id]",
      "[id=r]",
      "[id~=r]",
      "[id|=r]",
      "[id^=r]",
      "[id$=r]",
      "[id*=r]",
      "[*|id]",
  };
  constexpr std::string_view kForms[] = {
      "S",         "*S",
      "*|*S",      "|*S",
      ":not(S)",   ":is(S)",
      ":where(S)", ":has(S)",
      "S *",       "S > *",
      "S + *",     "S ~ *",
      "* S",       "* > S",
      "* + S",     "* ~ S",
      "S:defined", ":defined S",
      "S > S",     ":not(:is(S))",
      ":is(S, *)", ":nth-child(n of S)",
  };
  int index = 0;
  for (const std::string_view selector : kSelectors) {
    std::string stylesheet;
    for (const std::string_view form : kForms) {
      std::string rule;
      for (const char c : form) {
        if (c == 'S') {
          rule += selector;
        } else {
          rule += c == '>' ? "&gt;" : std::string(1, c);
        }
      }
      stylesheet += rule + " { stroke-width: 2 }\n";
    }
    SCOPED_TRACE(selector);
    editor::tests::CompareBitmapToBitmap(RenderFile(RectFile(stylesheet)), SolidBitmap(kBlack),
                                         "selector_form_" + std::to_string(index++),
                                         editor::tests::PixelmatchIdentityParams());
  }
}

// ---------------------------------------------------------------------------
// 1. Inline style overrides presentation attribute
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, InlineStyleOverridesAttribute) {
  // fill="blue" sets fill via presentation attribute (specificity 0,0,0),
  // style="fill: red" sets fill via inline style (higher specificity).
  // Inline style should win.
  auto doc = instantiateSubtree(R"(
    <rect id="r" fill="blue" style="fill: red" width="10" height="10" />
  )");
  auto rect = doc.querySelector("rect");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0xFF, 0, 0, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 2. CSS class selector
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, CSSClassSelector) {
  auto doc = instantiateSubtree(R"(
    <style>.foo { fill: green }</style>
    <rect class="foo" width="10" height="10" />
  )");
  auto rect = doc.querySelector("rect");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0x80, 0, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 3. CSS id selector
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, CSSIdSelector) {
  auto doc = instantiateSubtree(R"(
    <style>#bar { stroke: blue }</style>
    <rect id="bar" width="10" height="10" />
  )");
  auto rect = doc.querySelector("#bar");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.stroke.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0, 0xFF, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 4. Specificity: id selector beats class selector
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, SpecificityIdBeatsClass) {
  // Both rules match, but #box (0,1,0,0) has higher specificity than .red (0,0,1,0).
  auto doc = instantiateSubtree(R"(
    <style>
      .red { fill: red }
      #box { fill: blue }
    </style>
    <rect id="box" class="red" width="10" height="10" />
  )");
  auto rect = doc.querySelector("#box");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0, 0xFF, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 5. !important overrides higher-specificity rule
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, ImportantOverridesHigherSpecificity) {
  // .red has lower specificity than #box, but !important should win.
  auto doc = instantiateSubtree(R"(
    <style>
      .red { fill: red !important }
      #box { fill: blue }
    </style>
    <rect id="box" class="red" width="10" height="10" />
  )");
  auto rect = doc.querySelector("#box");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0xFF, 0, 0, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 6. Inheritance: fill on parent <g> inherits to child <rect>
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, InheritedPropertyFromParent) {
  // fill has PropertyCascade::PaintInherit, so it inherits from parent to child.
  auto doc = instantiateSubtree(R"(
    <g fill="lime">
      <rect id="child" width="10" height="10" />
    </g>
  )");
  auto rect = doc.querySelector("#child");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0xFF, 0, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 7. Inherited property override: child overrides inherited fill
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, ChildOverridesInheritedProperty) {
  auto doc = instantiateSubtree(R"(
    <g fill="lime">
      <rect id="child" fill="red" width="10" height="10" />
    </g>
  )");
  auto rect = doc.querySelector("#child");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0xFF, 0, 0, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 8. Non-inherited property: opacity does NOT inherit
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, NonInheritedPropertyDoesNotInherit) {
  // opacity has PropertyCascade::None, so the child should get the default (1.0),
  // not the parent's value (0.5).
  auto doc = instantiateSubtree(R"(
    <g opacity="0.5">
      <rect id="child" width="10" height="10" />
    </g>
  )");
  auto rect = doc.querySelector("#child");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  // opacity should be the initial value 1.0, not the parent's 0.5.
  EXPECT_THAT(style.opacity.get(), Optional(1.0));
}

// ---------------------------------------------------------------------------
// 9. Later rule wins for equal specificity within a single stylesheet
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, LaterRuleWinsEqualSpecificity) {
  // Two rules with the same selector and specificity in one <style> block:
  // the later rule in source order should win.
  auto doc = instantiateSubtree(R"(
    <style>
      rect { fill: red }
      rect { fill: blue }
    </style>
    <rect width="10" height="10" />
  )");
  auto rect = doc.querySelector("rect");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0, 0xFF, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 10. Presentation attribute sets fill
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, PresentationAttribute) {
  auto doc = instantiateSubtree(R"(
    <rect fill="blue" width="10" height="10" />
  )");
  auto rect = doc.querySelector("rect");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0, 0xFF, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 11. Descendant selector: g rect { fill: purple }
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, DescendantSelector) {
  auto doc = instantiateSubtree(R"(
    <style>g rect { fill: purple }</style>
    <g>
      <rect id="inside" width="10" height="10" />
    </g>
    <rect id="outside" width="10" height="10" />
  )");

  // The rect inside the <g> should match the descendant selector.
  auto inside = doc.querySelector("#inside");
  ASSERT_TRUE(inside.has_value());
  EXPECT_THAT(inside->getComputedStyle().fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0x80, 0, 0x80, 0xFF))))));

  // The rect outside the <g> should NOT match "g rect", so fill defaults to black.
  auto outside = doc.querySelector("#outside");
  ASSERT_TRUE(outside.has_value());
  EXPECT_THAT(outside->getComputedStyle().fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0, 0, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 12. Computed style after mutation: change class, verify style updates
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, ComputedStyleAfterClassMutation) {
  auto doc = instantiateSubtree(R"(
    <style>
      .a { fill: red }
      .b { fill: blue }
    </style>
    <rect id="r" class="a" width="10" height="10" />
  )");
  auto rect = doc.querySelector("#r");
  ASSERT_TRUE(rect.has_value());

  // Initially has class "a", so fill should be red.
  EXPECT_THAT(rect->getComputedStyle().fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0xFF, 0, 0, 0xFF))))));

  // Mutate the class to "b".
  rect->setClassName("b");

  // After mutation, fill should be blue.
  EXPECT_THAT(rect->getComputedStyle().fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0, 0xFF, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 13. currentColor: color: red; fill: currentColor -> fill resolves to red
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, CurrentColorResolvesToColor) {
  // When fill is set to currentColor, it should store a paint server with
  // Color(CurrentColor), and the 'color' property provides the resolved value.
  auto doc = instantiateSubtree(R"(
    <rect id="r" style="color: red; fill: currentColor" width="10" height="10" />
  )");
  auto rect = doc.querySelector("#r");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  // Verify the color property is red.
  EXPECT_THAT(style.color.get(), Optional(Color(RGBA(0xFF, 0, 0, 0xFF))));

  // Verify fill is set to currentColor (not yet resolved to RGBA at the property level).
  auto fillValue = style.fill.get();
  ASSERT_TRUE(fillValue.has_value());
  ASSERT_TRUE(fillValue->is<PaintServer::Solid>());
  EXPECT_TRUE(fillValue->get<PaintServer::Solid>().color.isCurrentColor());
}

// ---------------------------------------------------------------------------
// 14. CSS type selector (element selector) with lower specificity than class
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, TypeSelectorLowerSpecificityThanClass) {
  auto doc = instantiateSubtree(R"(
    <style>
      rect { fill: red }
      .cls { fill: blue }
    </style>
    <rect class="cls" width="10" height="10" />
  )");
  auto rect = doc.querySelector("rect");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  // .cls (0,0,1,0) beats rect (0,0,0,1), so fill should be blue.
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0, 0xFF, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 15. Stylesheet rule overrides presentation attribute (stylesheet > attr)
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, StylesheetOverridesPresentationAttribute) {
  // A CSS rule with type selector has specificity (0,0,0,1), while a presentation
  // attribute has specificity (0,0,0,0). The stylesheet rule should win.
  auto doc = instantiateSubtree(R"(
    <style>rect { fill: green }</style>
    <rect fill="red" width="10" height="10" />
  )");
  auto rect = doc.querySelector("rect");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(),
              Optional(PaintServer(PaintServer::Solid(Color(RGBA(0, 0x80, 0, 0xFF))))));
}

// ---------------------------------------------------------------------------
// 16. Inherited visibility from parent
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, InheritedVisibility) {
  // visibility has PropertyCascade::Inherit, so it should inherit from parent.
  auto doc = instantiateSubtree(R"(
    <g visibility="hidden">
      <rect id="child" width="10" height="10" />
    </g>
  )");
  auto rect = doc.querySelector("#child");
  ASSERT_TRUE(rect.has_value());

  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.visibility.get(), Optional(Visibility::Hidden));
}

// ---------------------------------------------------------------------------
// Tree-position dependence of the author stylesheets in a document
// ---------------------------------------------------------------------------

TEST(SVGStyleCascadeTests, AuthorStyleDependsOnTreePositionIgnoresTheUserAgentStylesheet) {
  // The user agent stylesheet is always present and does use combinators, so a document with no
  // author rules must still report no dependence.
  auto doc = instantiateSubtree(R"(
    <rect id="r" width="10" height="10" />
  )");
  EXPECT_FALSE(AuthorStyleDependsOnTreePosition(doc));
}

TEST(SVGStyleCascadeTests, AuthorStyleDependsOnTreePositionReportsElementOnlySelectors) {
  auto doc = instantiateSubtree(R"(
    <style>rect { fill: red } #layer { fill: blue }</style>
    <g id="layer"><rect id="r" width="10" height="10" /></g>
  )");
  EXPECT_FALSE(AuthorStyleDependsOnTreePosition(doc));
}

TEST(SVGStyleCascadeTests, AuthorStyleDependsOnTreePositionReportsDescendantSelectors) {
  auto doc = instantiateSubtree(R"(
    <style>#layer rect { fill: blue }</style>
    <g id="layer"><rect id="r" width="10" height="10" /></g>
  )");
  EXPECT_TRUE(AuthorStyleDependsOnTreePosition(doc));
}

}  // namespace
}  // namespace donner::svg
