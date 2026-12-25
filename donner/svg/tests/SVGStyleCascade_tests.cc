#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/css/selectors/AttributeSelector.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGCircleElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGMaskElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/SVGSymbolElement.h"
#include "donner/svg/SVGUseElement.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/tests/RendererTestUtils.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::Eq;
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

/// A 16x16 file that shows the file \p inner as an image.
std::string ImageFile(std::string_view inner) {
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\">"
         "<image width=\"16\" height=\"16\" href=\"data:image/svg+xml;base64," +
         EncodeBase64Data(
             std::span(reinterpret_cast<const std::uint8_t*>(inner.data()), inner.size())) +
         "\"/></svg>";
}

/// A 16x16 file with \p stylesheet and an instance of a rect that covers it. The rect itself is
/// outside the file's bounds.
std::string UseFile(std::string_view stylesheet) {
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\"><style>" +
         std::string(stylesheet) +
         "</style><rect id=\"r\" x=\"16\" width=\"16\" height=\"16\"/>"
         "<use href=\"#r\" x=\"-16\"/></svg>";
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
  editor::tests::CompareBitmapToBitmap(RenderFile(ImageFile(RectFile(":defined { fill: red }"))),
                                       SolidBitmap(kRed), "defined_in_embedded_image",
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

/// Where a `<wrapper>` element is relative to the rect that a selector is matched against.
enum class WrapperPosition : std::uint8_t { None, Parent, NextSibling, PreviousSibling };

/// A selector and whether it matches the rect for each \ref WrapperPosition, in declaration order.
struct WrapperCase {
  std::string_view selector;
  std::array<bool, 4> matches;
};

constexpr WrapperCase kWrapperCases[] = {
    {"rect:root", {false, false, false, false}},
    {"rect:first-child", {true, true, true, false}},
    {"rect:last-child", {true, true, false, true}},
    {"rect:only-child", {true, true, false, false}},
    {"rect:nth-child(n)", {true, true, true, true}},
    {"rect:nth-child(1)", {true, true, true, false}},
    {"rect:nth-child(2)", {false, false, false, true}},
    {"rect:nth-last-child(1)", {true, true, false, true}},
    {"rect:nth-last-child(2)", {false, false, true, false}},
    {"rect:nth-of-type(1)", {true, true, true, true}},
    {"rect:nth-child(1 of wrapper, rect)", {true, true, true, false}},
    {"g > rect", {true, false, true, true}},
    {"g rect", {true, true, true, true}},
    {"g > * > rect", {false, true, false, false}},
    {"wrapper > rect", {false, true, false, false}},
    {"wrapper rect", {false, true, false, false}},
    {"rect:not(wrapper *)", {true, false, true, true}},
    {"wrapper + rect", {false, false, false, true}},
    {"wrapper ~ rect", {false, false, false, true}},
    {"rect:has(+ wrapper)", {false, false, true, false}},
    {"g:has(> wrapper) rect", {false, true, true, true}},
    {"g:has(> wrapper > rect) rect", {false, true, false, false}},
};

/// A document with \p contents, which has one rect, in a group that also has nodes that are not
/// elements. \p selector sets `stroke-width` to 7. A `<use>` has an instance of the group.
SVGDocument WrapperDocument(std::string_view selector, std::string_view contents) {
  return instantiateSubtree("<style><![CDATA[" + std::string(selector) +
                            " { stroke-width: 7 }]]></style>"
                            "<g id=\"group\"><!-- comment -->text" +
                            std::string(contents) + "</g><use href=\"#group\"/>");
}

xml::XMLNode XmlNodeOf(const SVGElement& element) {
  return xml::XMLNode::TryCast(element.unsafeEntityHandle()).value();
}

/// Creates an element through the raw XML API.
xml::XMLNode CreateRawElement(SVGDocument& document, std::string_view tagName) {
  xml::XMLDocument xmlDocument = document.xmlDocument();
  return xml::XMLNode::CreateElementNode(xmlDocument, tagName);
}

/// The computed `stroke-width` of each instance of \p element, without drawing a frame.
std::vector<std::optional<Lengthd>> InstanceStrokeWidths(SVGDocument& document, Entity element) {
  std::vector<std::optional<Lengthd>> widths;
  const Registry& registry = document.unsafeRegistry();
  for (const auto [entity, shadow, style] :
       registry.view<components::ShadowEntityComponent, components::ComputedStyleComponent>()
           .each()) {
    if (shadow.lightEntity == element) {
      widths.push_back(style.properties()->strokeWidth.get());
    }
  }
  return widths;
}

/// The computed `stroke-width` of \p rect and of its `<use>` instance, without drawing a frame.
std::vector<std::optional<Lengthd>> CurrentStrokeWidths(SVGDocument& document,
                                                        const SVGElement& rect) {
  std::vector<std::optional<Lengthd>> widths =
      InstanceStrokeWidths(document, rect.unsafeEntityHandle().entity());
  widths.insert(widths.begin(), rect.getComputedStyle().strokeWidth.get());
  return widths;
}

/// The computed `stroke-width` of \p rect and of its `<use>` instance, after a frame is drawn.
std::vector<std::optional<Lengthd>> RectAndInstanceStrokeWidth(SVGDocument& document,
                                                               const SVGElement& rect) {
  Renderer renderer;
  renderer.draw(document);
  return CurrentStrokeWidths(document, rect);
}

/// Matches the result of \ref CurrentStrokeWidths for a selector that matches both or
/// neither.
auto BothRectsHave(bool matches) {
  const testing::Matcher<std::optional<Lengthd>> width =
      Optional(testing::Eq(Lengthd(matches ? 7 : 1)));
  return testing::ElementsAre(width, width);
}

TEST(SVGStyleCascadeTests, SelectorsSeeParsedUnknownElements) {
  constexpr std::string_view kContents[] = {
      "<rect/>",
      "<wrapper><rect/></wrapper>",
      "<rect/><wrapper/>",
      "<wrapper/><rect/>",
  };
  for (const WrapperCase& testCase : kWrapperCases) {
    for (std::size_t i = 0; i < std::size(kContents); ++i) {
      SCOPED_TRACE(testing::Message() << testCase.selector << " in " << kContents[i]);
      SVGDocument document = WrapperDocument(testCase.selector, kContents[i]);
      EXPECT_THAT(RectAndInstanceStrokeWidth(document, document.querySelector("rect").value()),
                  BothRectsHave(testCase.matches[i]));
    }
  }
}

TEST(SVGStyleCascadeTests, SelectorsSeeRawXmlElements) {
  for (const WrapperCase& testCase : kWrapperCases) {
    for (const WrapperPosition position : {WrapperPosition::Parent, WrapperPosition::NextSibling,
                                           WrapperPosition::PreviousSibling}) {
      SCOPED_TRACE(testing::Message()
                   << testCase.selector << " position " << static_cast<int>(position));
      SVGDocument document = WrapperDocument(testCase.selector, "<rect/>");
      const SVGElement rect = document.querySelector("rect").value();
      xml::XMLNode node = XmlNodeOf(rect);
      xml::XMLNode group = node.parentElement().value();
      xml::XMLNode wrapper = CreateRawElement(document, "wrapper");
      group.insertBefore(wrapper,
                         position == WrapperPosition::NextSibling ? node.nextSibling() : node);
      if (position == WrapperPosition::Parent) {
        wrapper.appendChild(node);
      }
      EXPECT_THAT(RectAndInstanceStrokeWidth(document, rect),
                  BothRectsHave(testCase.matches[static_cast<std::size_t>(position)]));
    }
  }
}

// Each step edits a document that was already styled and drawn.
TEST(SVGStyleCascadeTests, SelectorsFollowRawXmlElementEdits) {
  for (const WrapperCase& testCase : kWrapperCases) {
    SCOPED_TRACE(testCase.selector);
    SVGDocument document = WrapperDocument(testCase.selector, "<rect/>");
    const SVGElement rect = document.querySelector("rect").value();
    xml::XMLNode node = XmlNodeOf(rect);
    xml::XMLNode group = node.parentElement().value();
    const auto expectMatches = [&](std::string_view step, WrapperPosition position) {
      SCOPED_TRACE(step);
      EXPECT_THAT(RectAndInstanceStrokeWidth(document, rect),
                  BothRectsHave(testCase.matches[static_cast<std::size_t>(position)]));
    };
    expectMatches("before", WrapperPosition::None);

    xml::XMLNode wrapper = CreateRawElement(document, "wrapper");
    group.insertBefore(wrapper, node);
    expectMatches("insert before the rect", WrapperPosition::PreviousSibling);
    wrapper.appendChild(node);
    expectMatches("move the rect into it", WrapperPosition::Parent);
    group.insertBefore(node, wrapper);
    expectMatches("move the rect out", WrapperPosition::NextSibling);
    group.insertBefore(wrapper, node);
    expectMatches("move it before the rect", WrapperPosition::PreviousSibling);
    wrapper.remove();
    expectMatches("remove", WrapperPosition::None);
  }
}

// Each class edit is made in a document that was already styled and drawn.
TEST(SVGStyleCascadeTests, ClassEditsMatchThroughRawXmlElements) {
  constexpr std::pair<std::string_view, WrapperPosition> kSelectors[] = {
      {".on > wrapper > rect", WrapperPosition::Parent},
      {".on rect:nth-child(1)", WrapperPosition::Parent},
      {".on > wrapper + rect", WrapperPosition::PreviousSibling},
      {".on > rect:nth-child(2)", WrapperPosition::PreviousSibling},
  };
  for (const auto& [selector, position] : kSelectors) {
    SCOPED_TRACE(selector);
    SVGDocument document = WrapperDocument(selector, "<rect/>");
    const SVGElement rect = document.querySelector("rect").value();
    SVGElement group = document.querySelector("#group").value();
    xml::XMLNode node = XmlNodeOf(rect);
    xml::XMLNode wrapper = CreateRawElement(document, "wrapper");
    XmlNodeOf(group).insertBefore(wrapper, node);
    if (position == WrapperPosition::Parent) {
      wrapper.appendChild(node);
    }
    EXPECT_THAT(RectAndInstanceStrokeWidth(document, rect), BothRectsHave(false));
    group.setClassName("on");
    EXPECT_THAT(RectAndInstanceStrokeWidth(document, rect), BothRectsHave(true));
    group.setClassName("");
    EXPECT_THAT(RectAndInstanceStrokeWidth(document, rect), BothRectsHave(false));
  }
}

/// Checks that \p selector matches neither the rect, nor its instance, nor the instance of the
/// circle before the rect after that circle is removed. The circle's instance stays until the next
/// frame, and the path length query styles the instances before that.
void ExpectNoMatchAfterRemovingCircle(std::string_view selector) {
  SCOPED_TRACE(selector);
  SVGDocument document = WrapperDocument(selector, "<circle/><rect width=\"5\" height=\"6\"/>");
  const SVGRectElement rect = document.querySelector("rect").value().cast<SVGRectElement>();
  Renderer renderer;
  renderer.draw(document);

  xml::XMLNode circle = XmlNodeOf(document.querySelector("circle").value());
  const Entity removed = circle.entityHandle().entity();
  circle.remove();
  ASSERT_FALSE(document.unsafeRegistry().valid(removed));
  EXPECT_THAT(rect.computedPathLength(), testing::DoubleEq(22));
  EXPECT_THAT(InstanceStrokeWidths(document, removed),
              testing::ElementsAre(Optional(testing::Eq(Lengthd(1)))));
  EXPECT_THAT(CurrentStrokeWidths(document, rect), BothRectsHave(false));
  EXPECT_THAT(RectAndInstanceStrokeWidth(document, rect), BothRectsHave(false));
}

TEST(SVGStyleCascadeTests, RulesDoNotMatchInstancesOfRemovedElements) {
  ExpectNoMatchAfterRemovingCircle("circle:empty");
  ExpectNoMatchAfterRemovingCircle("#group > :not(rect)");
}

TEST(SVGStyleCascadeTests, RemovedElementsAreNotSiblingsInInstances) {
  ExpectNoMatchAfterRemovingCircle("circle + rect");
  ExpectNoMatchAfterRemovingCircle("rect:nth-child(2)");
  ExpectNoMatchAfterRemovingCircle("circle:empty + rect");
  ExpectNoMatchAfterRemovingCircle("circle:empty ~ rect");
  ExpectNoMatchAfterRemovingCircle("rect:nth-child(2 of circle:empty, rect)");
  ExpectNoMatchAfterRemovingCircle("g:has(> circle:empty) rect");
}

TEST(SVGStyleCascadeTests, RawXmlSiblingRenders) {
  constexpr std::string_view kStylesheet =
      "rect:first-child { fill: blue } wrapper + rect { fill: red }";
  SVGDocument document = instantiateSubtree("<style>" + std::string(kStylesheet) +
                                            "</style><g><rect width=\"16\" height=\"16\"/></g>");
  const xml::XMLNode rect = XmlNodeOf(document.querySelector("rect").value());
  rect.parentElement().value().insertBefore(CreateRawElement(document, "wrapper"), rect);
  Renderer renderer;
  renderer.draw(document);
  editor::tests::CompareBitmapToBitmap(renderer.takeSnapshot(), SolidBitmap(kRed),
                                       "raw_xml_sibling",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGStyleCascadeTests, UnknownElementInEmbeddedImageRenders) {
  editor::tests::CompareBitmapToBitmap(
      RenderFile(ImageFile("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\">"
                           "<style>rect:nth-child(2) { fill: blue } wrapper + rect { fill: red }"
                           "</style><wrapper/><rect width=\"16\" height=\"16\"/></svg>")),
      SolidBitmap(kRed), "unknown_element_in_image", editor::tests::PixelmatchIdentityParams());
}

/// The initial value of `stroke-width`.
const Lengthd kInitialWidth(1);

/// The computed `stroke-width` of the root element of \p document and of its only rect.
std::vector<std::optional<Lengthd>> RootAndRectStrokeWidth(SVGDocument& document) {
  std::vector<std::optional<Lengthd>> widths = {
      document.svgElement().getComputedStyle().strokeWidth.get()};
  if (const std::optional<SVGElement> rect = document.querySelector("rect")) {
    widths.push_back(rect->getComputedStyle().strokeWidth.get());
  }
  return widths;
}

/// The `font-size` that the root element of a document with \p stylesheet computes to.
std::optional<Lengthd> RootFontSize(std::string_view stylesheet) {
  SVGDocument document =
      instantiateSubtree("<style>" + std::string(stylesheet) + "</style><rect/>");
  return document.svgElement().getComputedStyle().fontSize.get();
}

// Each rule excludes every element in the document, so only a node that is not an element can match
// it. The document node would then pass its value on to the root element and to the rect.
TEST(SVGStyleCascadeTests, RulesDoNotMatchTheDocumentNode) {
  constexpr std::string_view kSelectors[] = {
      "*",
      "*|*",
      ":root",
      ":first-child",
      ":last-child",
      ":only-child",
      ":first-of-type",
      ":last-of-type",
      ":only-of-type",
      ":not(.missing)",
      ":not(:defined)",
      ":is(:root, .missing)",
      ":where(:root)",
      ":has(rect)",
      ":has(> svg)",
  };
  for (const std::string_view selector : kSelectors) {
    SCOPED_TRACE(selector);
    SVGDocument document =
        instantiateSubtree("<style><![CDATA[" + std::string(selector) +
                           ":not(svg):not(style):not(rect) { stroke-width: 7 }]]></style><rect/>");
    EXPECT_THAT(RootAndRectStrokeWidth(document), testing::Each(Optional(kInitialWidth)));
  }
}

TEST(SVGStyleCascadeTests, RootElementFontSizeIsRelativeToTheInitialValue) {
  const std::optional<Lengthd> expected(Lengthd(24, Lengthd::Unit::Px));
  EXPECT_THAT(RootFontSize("svg { font-size: 2em }"), testing::Eq(expected));
  EXPECT_THAT(RootFontSize("* { font-size: 2em }"), testing::Eq(expected));
  EXPECT_THAT(RootFontSize(":root { font-size: 2em }"), testing::Eq(expected));
  EXPECT_THAT(RootFontSize(":root { font-size: 200% }"), testing::Eq(expected));
}

TEST(SVGStyleCascadeTests, RootElementInheritsInitialValues) {
  SVGDocument document = instantiateSubtree(R"svg(
    <style>
      :not(svg):not(style):not(rect) { opacity: 0.25; --width: 7 }
      svg { opacity: inherit; stroke-width: var(--width, 3) }
    </style>
    <rect/>
  )svg");
  EXPECT_THAT(document.svgElement().getComputedStyle().opacity.get(), Optional(testing::Eq(1.0)));
  EXPECT_THAT(document.svgElement().getComputedStyle().strokeWidth.get(),
              Optional(testing::Eq(Lengthd(3))));
  const std::optional<SVGElement> rect = document.querySelector("rect");
  ASSERT_THAT(rect, Optional(testing::_));
  std::ignore = rect->getComputedStyle();
  EXPECT_THAT(FindCustomPropertyDeclaration(*rect, "--width"), testing::Eq(std::nullopt));
}

TEST(SVGStyleCascadeTests, RuleThatExcludesEveryElementDoesNotPaint) {
  constexpr std::string_view kStylesheet = ":not(svg):not(style):not(rect):not(use) { fill: red }";
  editor::tests::CompareBitmapToBitmap(RenderFile(RectFile(kStylesheet)), SolidBitmap(kBlack),
                                       "excludes_every_element",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(RenderFile(ImageFile(RectFile(kStylesheet))),
                                       SolidBitmap(kBlack), "excludes_every_element_in_image",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(RenderFile(UseFile(kStylesheet)), SolidBitmap(kBlack),
                                       "excludes_every_element_in_use",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGStyleCascadeTests, RootPseudoClassMatchesOnlyTheRootOfEachDocument) {
  editor::tests::CompareBitmapToBitmap(RenderFile(ImageFile(RectFile(":root { fill: red }"))),
                                       SolidBitmap(kRed), "root_of_image",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(RenderFile(UseFile("rect:root { fill: red }")),
                                       SolidBitmap(kBlack), "root_of_use_instance",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(SVGStyleCascadeTests, StylesheetEditDoesNotMatchTheDocumentNode) {
  SVGDocument document = instantiateSubtree("<style>.missing { stroke-width: 7 }</style><rect/>");
  Renderer renderer;
  renderer.draw(document);
  const components::StyleCascadeMetrics& metrics =
      document.unsafeRegistry().ctx().get<components::StyleCascadeMetrics>();
  const std::uint64_t cascadedBefore = metrics.counters.elementsCascaded;

  const std::string_view oldSelector = ".missing";
  const std::size_t start = document.source().find(oldSelector);
  const auto result = document.applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + oldSelector.size())},
      .replacement = ":not(svg):not(style):not(rect)",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);
  renderer.draw(document);
  EXPECT_THAT(metrics.counters.elementsCascaded - cascadedBefore, testing::Eq(0u));
  EXPECT_THAT(RootAndRectStrokeWidth(document), testing::Each(Optional(kInitialWidth)));
}

// The file has a comment, a processing instruction and text around its elements. Rules whose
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

TEST(SVGStyleCascadeTests, ProgrammaticDocumentReportsMatchedRuleWithoutSourceRanges) {
  SVGDocument document;
  SVGStyleElement stylesheet = SVGStyleElement::Create(document);
  stylesheet.setContents(".hit { fill: red; }");
  document.svgElement().appendChild(stylesheet);
  SVGRectElement rect = SVGRectElement::Create(document);
  rect.setClassName("hit");
  document.svgElement().appendChild(rect);

  std::vector<SVGMatchedStyleRule> matches = CollectMatchedStyleRules(rect);
  std::erase_if(matches, [](const auto& match) { return match.isUserAgentStylesheet; });
  ASSERT_THAT(matches, testing::SizeIs(1));
  EXPECT_THAT(matches[0].stylesheetElement, Optional(testing::_));
  EXPECT_THAT(matches[0].ruleCssRange, Optional(testing::_));
  EXPECT_THAT(matches[0].selectorCssRange, Optional(testing::_));
  EXPECT_THAT(matches[0].ruleSourceRange, testing::Eq(std::nullopt));
  EXPECT_THAT(matches[0].selectorSourceRange, testing::Eq(std::nullopt));
  EXPECT_THAT(matches[0].declarationSourceRanges, testing::IsEmpty());
}

TEST(SVGStyleCascadeTests, ParsedMatchProjectionChargesCountAndBytesAcrossElements) {
  auto document = instantiateSubtree(R"svg(
    <style>.live { fill: blue; stroke: green }</style>
    <rect id="a" class="live"/><rect id="b" class="live"/>
  )svg");
  const auto a = document.querySelector("#a");
  const auto b = document.querySelector("#b");
  ASSERT_TRUE(a);
  ASSERT_TRUE(b);

  SVGStyleQueryBudget probe;
  ASSERT_FALSE(CollectMatchedStyleSelectors(*a, &probe).empty());
  const auto count = SVGStyleQueryBudget::kMaximumDeclarations - probe.remainingDeclarations;
  const auto bytes =
      SVGStyleQueryBudget::kMaximumDeclarationBytes - probe.remainingDeclarationBytes;
  ASSERT_GE(count, 2u);
  ASSERT_GT(bytes, 0u);
  for (const bool limitCount : {false, true}) {
    SVGStyleQueryBudget budget;
    if (limitCount) {
      budget.remainingDeclarations = count;
    } else {
      budget.remainingDeclarationBytes = bytes;
    }
    ASSERT_FALSE(CollectMatchedStyleSelectors(*a, &budget).empty());
    ASSERT_FALSE(budget.rejected);
    EXPECT_TRUE(CollectMatchedStyleSelectors(*b, &budget).empty());
    EXPECT_TRUE(budget.rejected);
    EXPECT_TRUE(CollectMatchedStyleSelectors(*a, &budget).empty());
  }
}

TEST(SVGStyleCascadeTests, ParsedMatchQueryIncludesImportsAndExpandedPropertySlots) {
  auto document = instantiateSubtree(R"svg(
    <style>@import url("data:text/css,%23target%7Bmarker:url(%23m)%7D");
      .live { fill: blue }
    </style>
    <marker id="m"/><rect id="target" class="live"/>
  )svg");
  ParseWarningSink warnings;
  ASSERT_TRUE(document.unsafeRegistry()
                  .ctx()
                  .get<components::ResourceManagerContext>()
                  .loadStylesheetImports(warnings));
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));

  SVGStyleQueryBudget budget;
  auto matches = CollectMatchedStyleSelectors(*target, &budget);
  ASSERT_FALSE(budget.rejected);
  std::erase_if(matches, [](const auto& match) { return match.isUserAgentStylesheet; });
  ASSERT_THAT(matches, testing::SizeIs(2));

  const auto imported = std::ranges::find_if(matches, [](const auto& match) {
    return std::ranges::any_of(match.selector.entries, [](const auto& entry) {
      return std::ranges::any_of(entry.compoundSelector.entries, [](const auto& simple) {
        const auto* id = std::get_if<css::IdSelector>(&simple);
        return id && id->name == "target";
      });
    });
  });
  ASSERT_NE(imported, matches.end());
  EXPECT_FALSE(imported->stylesheetElement);
  ASSERT_THAT(imported->declarations, testing::SizeIs(1));
  EXPECT_THAT(imported->declarations[0].affectedProperties,
              testing::UnorderedElementsAre("marker-start", "marker-mid", "marker-end"));

  const auto live = std::ranges::find_if(matches, [](const auto& match) {
    return std::ranges::any_of(match.declarations, [](const auto& declaration) {
      return declaration.declaration.name == "fill";
    });
  });
  ASSERT_NE(live, matches.end());
  EXPECT_TRUE(live->stylesheetElement);
  ASSERT_THAT(live->declarations, testing::SizeIs(1));
  EXPECT_THAT(live->declarations[0].affectedProperties, testing::ElementsAre("fill"));
}

TEST(SVGStyleCascadeTests, ReportsAuthorRulesOutsideTheStylesheetQueries) {
  SVGDocument plain =
      instantiateSubtree(R"svg(<style>.a { fill: red }</style><rect class="a"/>)svg");
  EXPECT_THAT(HasAuthorStyleRulesOutsideQueries(plain), testing::IsFalse());

  SVGDocument imported = instantiateSubtree(
      R"svg(<style>@import url("data:text/css,.a%7Bfill:red%7D"); .b { fill: blue }</style>)svg");
  EXPECT_THAT(HasAuthorStyleRulesOutsideQueries(imported), testing::IsTrue());

  // Rules of a programmatic stylesheet have no document source, so the source-backed rule query
  // omits them.
  SVGDocument programmatic;
  SVGStyleElement stylesheet = SVGStyleElement::Create(programmatic);
  stylesheet.setContents(".hit { fill: red; }");
  programmatic.svgElement().appendChild(stylesheet);
  EXPECT_THAT(HasAuthorStyleRulesOutsideQueries(programmatic), testing::IsTrue());
}

TEST(SVGStyleCascadeTests, CustomPropertySourceUsesNormalAndImportantLayerWinners) {
  auto doc = instantiateSubtree(R"svg(
    <style><![CDATA[
      @layer base, theme;
      @layer base { #parent { --normal: red; --priority: green !important; } }
      @layer theme {
        g { --n\6frmal: blue; --priority: red !important; }
        rect { --normal: inherit; --priority: unset; fill: var(--normal); }
      }
    ]]></style>
    <g id="parent"><rect id="target"/></g>
  )svg");
  const auto target = doc.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));

  EXPECT_THAT(FindCustomPropertyDeclaration(*target, "--normal"), testing::Eq(std::nullopt));
  std::ignore = target->getComputedStyle();
  const auto normal = FindCustomPropertyDeclaration(*target, "--normal");
  ASSERT_THAT(normal, Optional(testing::_));
  EXPECT_EQ(normal->start, FileOffset::Offset(doc.source().find(R"(--n\6frmal)")));
  EXPECT_EQ(normal->end, FileOffset::Offset(doc.source().find(R"(--n\6frmal)") + 10));
  const auto priority = FindCustomPropertyDeclaration(*target, "--priority");
  ASSERT_THAT(priority, Optional(testing::_));
  EXPECT_EQ(priority->start, FileOffset::Offset(doc.source().find("--priority: green")));
  EXPECT_EQ(priority->end, FileOffset::Offset(doc.source().find("--priority: green") + 10));
  EXPECT_THAT(FindCustomPropertyDeclaration(*target, "--Normal"), testing::Eq(std::nullopt));
}

TEST(SVGStyleCascadeTests, CustomPropertySourceMapsInlineXmlReferencesAndLiveEdits) {
  auto doc = instantiateSubtree(R"svg(
    <style>rect { --t&#111;ne: red; --blocked: blue; --cycle: red; }</style>
    <rect id="target" style="--other: &amp;; --t&#111;n&#x65;: blue; --blocked: initial;
        --cycle: var(--cycle); fill: var(--tone)" />
  )svg");
  const auto target = doc.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));
  std::ignore = target->getComputedStyle();
  constexpr std::string_view authoredName = "--t&#111;n&#x65;";
  const auto before = FindCustomPropertyDeclaration(*target, "--tone");
  ASSERT_THAT(before, Optional(testing::_));
  const auto start = doc.source().find(authoredName);
  EXPECT_EQ(before->start, FileOffset::Offset(start));
  EXPECT_EQ(before->end, FileOffset::Offset(start + authoredName.size()));
  EXPECT_THAT(FindCustomPropertyDeclaration(*target, "--blocked"), testing::Eq(std::nullopt));
  EXPECT_THAT(FindCustomPropertyDeclaration(*target, "--cycle"), testing::Eq(std::nullopt));

  const auto result = doc.applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + authoredName.size())},
      .replacement = "--Tone",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);
  std::ignore = target->getComputedStyle();
  const auto after = FindCustomPropertyDeclaration(*target, "--tone");
  ASSERT_THAT(after, Optional(testing::_));
  EXPECT_EQ(after->start, FileOffset::Offset(doc.source().find("--t&#111;ne: red")));
  EXPECT_EQ(after->end, FileOffset::Offset(doc.source().find("--t&#111;ne: red") + 11));
  const auto sheet = doc.querySelector("style");
  ASSERT_THAT(sheet, Optional(testing::_));
  const auto stylesheet = sheet->tryCast<SVGStyleElement>();
  ASSERT_THAT(stylesheet, Optional(testing::_));
  const auto projected =
      MapStylesheetSourceRange(*stylesheet, {FileOffset::Offset(7), FileOffset::Offset(13)});
  EXPECT_THAT(projected,
              Optional(testing::AllOf(
                  testing::Field("start", &SourceRange::start, testing::Eq(after->start)),
                  testing::Field("end", &SourceRange::end, testing::Eq(after->end)))));
  const auto uppercase = FindCustomPropertyDeclaration(*target, "--Tone");
  ASSERT_THAT(uppercase, Optional(testing::_));
  EXPECT_EQ(uppercase->start, FileOffset::Offset(doc.source().find("--Tone: blue")));
  EXPECT_EQ(uppercase->end, FileOffset::Offset(doc.source().find("--Tone: blue") + 6));
}

TEST(SVGStyleCascadeTests, CustomPropertySourceTracksCompleteMergedInlineStyle) {
  auto doc = instantiateSubtree(R"svg(
    <rect id="target" style="fill: red; --Tone: blue !important; --tone: green" />
    <rect id="escaped" style="--T\6fne: purple" />
  )svg");
  auto target = doc.querySelector("#target");
  const auto escapedTarget = doc.querySelector("#escaped");
  ASSERT_THAT(target, Optional(testing::_));
  ASSERT_THAT(escapedTarget, Optional(testing::_));
  std::ignore = target->getComputedStyle();
  std::ignore = escapedTarget->getComputedStyle();

  constexpr std::string_view escapedName = R"(--T\6fne)";
  const auto escaped = FindCustomPropertyDeclaration(*escapedTarget, "--Tone");
  ASSERT_THAT(escaped, Optional(testing::_));
  EXPECT_EQ(escaped->start, FileOffset::Offset(doc.source().find(escapedName)));
  EXPECT_EQ(escaped->end, FileOffset::Offset(doc.source().find(escapedName) + escapedName.size()));
  EXPECT_THAT(FindCustomPropertyDeclaration(*escapedTarget, "--tone"), testing::Eq(std::nullopt));

  // This semantically and textually identical update leaves both the attribute and source intact.
  // Refresh metadata from the complete merged attribute so the declaration offset still points
  // after fill, rather than to byte zero of the update fragment.
  target->updateStyle("--tone: green");
  std::ignore = target->getComputedStyle();
  const auto unchanged = FindCustomPropertyDeclaration(*target, "--tone");
  ASSERT_THAT(unchanged, Optional(testing::_));
  const auto unchangedStart = doc.source().find("--tone: green");
  EXPECT_EQ(unchanged->start, FileOffset::Offset(unchangedStart));
  EXPECT_EQ(unchanged->end, FileOffset::Offset(unchangedStart + 6));
  const auto important = FindCustomPropertyDeclaration(*target, "--Tone");
  ASSERT_THAT(important, Optional(testing::_));
  const auto importantStart = doc.source().find("--Tone: blue !important");
  EXPECT_EQ(important->start, FileOffset::Offset(importantStart));
  EXPECT_EQ(important->end, FileOffset::Offset(importantStart + 6));

  target->updateStyle("--tone: gold !important");
  std::ignore = target->getComputedStyle();
  EXPECT_THAT(FindCustomPropertyDeclaration(*target, "--tone"), testing::Eq(std::nullopt))
      << "a semantic attribute edit invalidates the old document-source projection";
  const auto merged = target->getAttribute("style");
  ASSERT_THAT(merged, Optional(testing::_));
  auto reparsed = instantiateSubtree(R"(<rect id="target" style=")" +
                                     std::string(std::string_view(*merged)) + R"("/>)");
  const auto reparsedTarget = reparsed.querySelector("#target");
  ASSERT_THAT(reparsedTarget, Optional(testing::_));
  std::ignore = reparsedTarget->getComputedStyle();
  const auto changed = FindCustomPropertyDeclaration(*reparsedTarget, "--tone");
  ASSERT_THAT(changed, Optional(testing::_));
  const auto changedStart = reparsed.source().find("--tone: gold !important");
  EXPECT_EQ(changed->start, FileOffset::Offset(changedStart));
  EXPECT_EQ(changed->end, FileOffset::Offset(changedStart + 6));
}

TEST(SVGStyleCascadeTests, UpdatingAnInlineStyleKeepsTheLastValidPaint) {
  auto doc = instantiateSubtree(R"(<rect id="target" style="fill: red" />)");
  auto target = doc.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));
  target->updateStyle("fill: not-a-color");
  EXPECT_THAT(target->getComputedStyle().fill.get(),
              Optional(PaintServer::Solid(Color(RGBA(255, 0, 0, 255)))));
  target->updateStyle("fill: blue; fill: not-a-color");
  EXPECT_THAT(target->getComputedStyle().fill.get(),
              Optional(PaintServer::Solid(Color(RGBA(0, 0, 255, 255)))));
}

TEST(SVGStyleCascadeTests, InlineSourceRefreshKeepsAcceptedShorthandAndLonghandUpdates) {
  auto doc = instantiateSubtree(R"svg(
    <text id="font" style="font: 10px serif; --Tone: blue !important; --tone: green"/>
    <path id="marker" style="marker: url(#original)"/>
  )svg");
  auto text = doc.querySelector("#font");
  auto path = doc.querySelector("#marker");
  ASSERT_THAT(text, Optional(testing::_));
  ASSERT_THAT(path, Optional(testing::_));
  text->updateStyle("--tone: green");
  std::ignore = text->getComputedStyle();
  const auto verifySourceName = [&](std::string_view name, std::string_view authored) {
    const auto range = FindCustomPropertyDeclaration(*text, name);
    ASSERT_THAT(range, Optional(testing::_));
    const auto start = doc.source().find(authored);
    ASSERT_NE(start, std::string_view::npos);
    EXPECT_THAT(range->start, testing::Eq(FileOffset::Offset(start)));
    EXPECT_THAT(range->end, testing::Eq(FileOffset::Offset(start + name.size())));
  };
  verifySourceName("--tone", "--tone: green");
  verifySourceName("--Tone", "--Tone: blue");

  text->updateStyle("font-size: 30px; font-size: invalid");
  EXPECT_THAT(text->getComputedStyle().fontSize.get(), Optional(Lengthd(30, Lengthd::Unit::Px)));
  EXPECT_THAT(FindCustomPropertyDeclaration(*text, "--tone"), testing::Eq(std::nullopt));
  text->updateStyle("font-size: 36px !important; font-size: invalid");
  EXPECT_THAT(text->getComputedStyle().fontSize.get(), Optional(Lengthd(36, Lengthd::Unit::Px)));

  path->updateStyle("marker-end: url(#changed); marker-end: invalid");
  const auto& markers = path->getComputedStyle();
  EXPECT_THAT(markers.markerStart.get(), Optional(Reference(RcString("#original"))));
  EXPECT_THAT(markers.markerEnd.get(), Optional(Reference(RcString("#changed"))));
}

TEST(SVGStyleCascadeTests, UpdatingAnInlineStyleTerminatesEofRecoveredConstructs) {
  for (const std::string_view declaration :
       {"--note: x /*", "--note: var(--fallback, x /*", "--note: foo(",
        "--note: outer([inner{value", R"(--note: "/*)", R"(--note: "/*")", "--note: url(path",
        R"(--n\6fte: f\6f o()"}) {
    SCOPED_TRACE(declaration);
    auto doc = instantiateSubtree(std::string(R"(<rect style='fill: red; )") +
                                  std::string(declaration) + R"('/>)");
    auto target = doc.querySelector("rect");
    ASSERT_THAT(target, Optional(testing::_));
    target->updateStyle("fill: blue");
    const auto merged = target->getAttribute("style");
    ASSERT_THAT(merged, Optional(testing::_));
    auto reparsed =
        instantiateSubtree(R"(<rect style=')" + std::string(std::string_view(*merged)) + R"('/>)");
    const auto restored = reparsed.querySelector("rect");
    ASSERT_THAT(restored, Optional(testing::_));
    EXPECT_THAT(restored->getComputedStyle().fill.get(),
                Optional(PaintServer::Solid(Color(RGBA(0, 0, 255, 255)))));
  }
}

TEST(SVGStyleCascadeTests, UnrelatedInlineUpdatePreservesEscapedCustomPropertySpelling) {
  auto doc =
      instantiateSubtree(R"SVG(<rect id="target" style="--a\:b: red; fill: var(--a\:b)" />)SVG");
  auto target = doc.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));
  target->updateStyle("opacity: 0.5");
  const auto merged = target->getAttribute("style");
  ASSERT_THAT(merged, Optional(testing::_));
  EXPECT_THAT(std::string(std::string_view(*merged)),
              testing::Eq(R"(--a\:b: red; fill: var(--a\:b); opacity: 0.5)"));
  EXPECT_THAT(target->getComputedStyle().fill.get(),
              Optional(PaintServer::Solid(Color(RGBA(255, 0, 0, 255)))));
  auto reparsed = instantiateSubtree(R"(<rect id="target" style=")" +
                                     std::string(std::string_view(*merged)) + R"("/>)");
  const auto again = reparsed.querySelector("#target");
  ASSERT_THAT(again, Optional(testing::_));
  EXPECT_THAT(again->getComputedStyle().fill.get(),
              Optional(PaintServer::Solid(Color(RGBA(255, 0, 0, 255)))));
  const auto range = FindCustomPropertyDeclaration(*again, "--a:b");
  ASSERT_THAT(range, Optional(testing::_));
  EXPECT_EQ(range->start, FileOffset::Offset(reparsed.source().find(R"(--a\:b)")));
  EXPECT_EQ(range->end, FileOffset::Offset(reparsed.source().find(R"(--a\:b)") + 6));
}

TEST(SVGStyleCascadeTests, LayerPrecedenceComputesCustomValuesBeforeInheritance) {
  auto doc = instantiateSubtree(R"(
    <style>
      @layer base, theme;
      @layer base { #parent { --normal: red; } g { --priority: green !important; } }
      @layer theme {
        g { --normal: blue; --inherited: var(--normal); }
        #parent { --priority: red !important; }
        rect { fill: var(--inherited); stroke: var(--priority); --normal: red; }
        circle { fill: var(--normal); stroke: var(--priority); }
      }
    </style>
    <g id="parent">
      <rect id="fixed" width="10" height="10" />
      <circle id="inherited" r="5" />
    </g>
  )");
  const auto fixed = doc.querySelector("#fixed");
  const auto inherited = doc.querySelector("#inherited");
  ASSERT_THAT(fixed, Optional(testing::_));
  ASSERT_THAT(inherited, Optional(testing::_));
  const PaintServer blue = PaintServer::Solid(Color(RGBA(0, 0, 255, 255)));
  const PaintServer green = PaintServer::Solid(Color(RGBA(0, 128, 0, 255)));
  for (const auto* element : {&*fixed, &*inherited}) {
    const auto& style = element->getComputedStyle();
    EXPECT_THAT(style.fill.get(), Optional(blue));
    EXPECT_THAT(style.stroke.get(), Optional(green));
  }
}

TEST(SVGStyleCascadeTests, NestedLayerNormalAndImportantOrder) {
  auto doc = instantiateSubtree(R"(
    <style>
      @layer a, b;
      @layer b { rect { fill: blue; stroke: blue !important; } }
      @layer a { #r { fill: green; stroke: green !important; } }
      @layer a.child { rect { fill: red; stroke: red !important; } }
    </style>
    <rect id="r" fill="yellow" stroke="yellow" width="10" height="10" />
  )");
  auto rect = doc.querySelector("#r");
  ASSERT_THAT(rect, Optional(testing::_));
  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(), Optional(PaintServer::Solid(Color(RGBA(0, 0, 255, 255)))));
  EXPECT_THAT(style.stroke.get(), Optional(PaintServer::Solid(Color(RGBA(255, 0, 0, 255)))));
}

TEST(SVGStyleCascadeTests, MatchedStyleQueryReportsLayerPrecedenceInTreeOrder) {
  auto doc = instantiateSubtree(R"(
    <style>@layer base { #target { fill: red; } }</style>
    <style>@layer theme { rect { fill: blue; } }</style>
    <rect id="target" width="10" height="10" />
  )");
  const auto target = doc.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));

  auto rules = CollectMatchedStyleRules(*target);
  std::erase_if(rules, [](const auto& rule) { return rule.isUserAgentStylesheet; });
  ASSERT_THAT(rules, testing::SizeIs(2));
  EXPECT_THAT(rules[0].specificity.abc().a, testing::Eq(1));
  EXPECT_THAT(rules[1].specificity.abc().a, testing::Eq(0));
  EXPECT_THAT(rules[1].specificity, testing::Gt(rules[0].specificity));
  EXPECT_THAT(css::Specificity::Important(rules[0].specificity),
              testing::Gt(css::Specificity::Important(rules[1].specificity)));
}

TEST(SVGStyleCascadeTests, LayeredPropertyDoesNotOverrideExplicitChildViaInheritance) {
  auto doc = instantiateSubtree(R"(
    <style>
      @layer early, late;
      @layer early { rect { fill: red; } }
      @layer late { #parent { fill: blue; stroke: blue !important; } }
    </style>
    <g id="parent">
      <rect id="child" stroke="red" width="10" height="10" />
      <circle id="inherited" r="5" />
    </g>
  )");
  const auto child = doc.querySelector("#child");
  const auto inherited = doc.querySelector("#inherited");
  ASSERT_THAT(child, Optional(testing::_));
  ASSERT_THAT(inherited, Optional(testing::_));
  const auto& childStyle = child->getComputedStyle();
  EXPECT_THAT(childStyle.fill.get(), Optional(PaintServer::Solid(Color(RGBA(255, 0, 0, 255)))));
  EXPECT_THAT(childStyle.stroke.get(), Optional(PaintServer::Solid(Color(RGBA(255, 0, 0, 255)))));
  EXPECT_THAT(inherited->getComputedStyle().fill.get(),
              Optional(PaintServer::Solid(Color(RGBA(0, 0, 255, 255)))));
}

TEST(SVGStyleCascadeTests, UnlayeredRulesAndInlineStylesKeepTheirPrecedence) {
  auto doc = instantiateSubtree(R"(
    <style>
      @layer base { #r { fill: blue; stroke: blue !important; } }
      rect { fill: red; stroke: red !important; }
    </style>
    <rect id="r" fill="yellow" style="stroke: green !important" width="10" height="10" />
  )");
  auto rect = doc.querySelector("#r");
  ASSERT_THAT(rect, Optional(testing::_));
  const auto& style = rect->getComputedStyle();
  EXPECT_THAT(style.fill.get(), Optional(PaintServer::Solid(Color(RGBA(255, 0, 0, 255)))));
  EXPECT_THAT(style.stroke.get(), Optional(PaintServer::Solid(Color(RGBA(0, 128, 0, 255)))));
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

TEST(SVGStyleCascadeTests, UseXYAttributesLoseToInlineStyleAndStylesheet) {
  auto inlineDoc = instantiateSubtree(R"svg(
    <defs>
      <rect id="box" width="4" height="3" fill="black"/>
      <symbol id="sym" viewBox="0 0 4 4" preserveAspectRatio="none">
        <rect width="4" height="4" fill="black"/>
      </symbol>
    </defs>
    <use id="uBox" href="#box" x="1" y="2" style="x: 5px; y: 6px"/>
    <use id="uSym" href="#sym" x="9" y="9" width="6" height="3" style="x: 2px; y: 11px"/>
  )svg");

  const auto maybeUBox = inlineDoc.querySelector("#uBox");
  ASSERT_THAT(maybeUBox, Optional(testing::_));
  const auto uBox = maybeUBox->cast<SVGUseElement>();
  EXPECT_THAT(uBox.x(), Eq(Lengthd(1.0, Lengthd::Unit::None)));
  EXPECT_THAT(uBox.y(), Eq(Lengthd(2.0, Lengthd::Unit::None)));
  EXPECT_THAT(uBox.computedX(), Eq(Lengthd(5.0, Lengthd::Unit::Px)));
  EXPECT_THAT(uBox.computedY(), Eq(Lengthd(6.0, Lengthd::Unit::Px)));
  EXPECT_THAT(uBox.worldBounds(), Optional(Box2d(Vector2d(5.0, 6.0), Vector2d(9.0, 9.0))));

  const auto maybeUSym = inlineDoc.querySelector("#uSym");
  ASSERT_THAT(maybeUSym, Optional(testing::_));
  const auto uSym = maybeUSym->cast<SVGUseElement>();
  EXPECT_THAT(uSym.worldBounds(), Optional(Box2d(Vector2d(2.0, 11.0), Vector2d(8.0, 14.0))));

  const AsciiImage expectedInline = RendererTestUtils::renderToAsciiImage(R"svg(
    <rect x="5" y="6" width="4" height="3" fill="black"/>
    <rect x="2" y="11" width="6" height="3" fill="black"/>
  )svg");
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(inlineDoc).generated,
              Eq(expectedInline.generated));

  auto sheetDoc = instantiateSubtree(R"svg(
    <style>
      use { x: 2px; y: 3px; }
      .cls { x: 5px; y: 6px; }
      #byId { x: 9px; y: 10px; }
    </style>
    <defs>
      <rect id="box" width="3" height="2" fill="black"/>
    </defs>
    <use id="byType" href="#box" x="1" y="1"/>
    <use id="byClass" class="cls" href="#box" x="1" y="1"/>
    <use id="byId" class="cls" href="#box" x="1" y="1"/>
  )svg");

  const auto maybeByType = sheetDoc.querySelector("#byType");
  ASSERT_THAT(maybeByType, Optional(testing::_));
  const auto byType = maybeByType->cast<SVGUseElement>();
  EXPECT_THAT(byType.worldBounds(), Optional(Box2d(Vector2d(2.0, 3.0), Vector2d(5.0, 5.0))));

  const auto maybeByClass = sheetDoc.querySelector("#byClass");
  ASSERT_THAT(maybeByClass, Optional(testing::_));
  const auto byClass = maybeByClass->cast<SVGUseElement>();
  EXPECT_THAT(byClass.worldBounds(), Optional(Box2d(Vector2d(5.0, 6.0), Vector2d(8.0, 8.0))));

  const auto maybeById = sheetDoc.querySelector("#byId");
  ASSERT_THAT(maybeById, Optional(testing::_));
  const auto byId = maybeById->cast<SVGUseElement>();
  EXPECT_THAT(byId.worldBounds(), Optional(Box2d(Vector2d(9.0, 10.0), Vector2d(12.0, 12.0))));

  const AsciiImage expectedSheet = RendererTestUtils::renderToAsciiImage(R"svg(
    <rect x="2" y="3" width="3" height="2" fill="black"/>
    <rect x="5" y="6" width="3" height="2" fill="black"/>
    <rect x="9" y="10" width="3" height="2" fill="black"/>
  )svg");
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(sheetDoc).generated,
              Eq(expectedSheet.generated));
}

/// An inherited property, a value for the parent, and an attribute value that is invalid for it.
struct InvalidAttributeCase {
  const char* name;
  const char* parentValue;
  const char* invalidValue;
};

void PrintTo(const InvalidAttributeCase& value, std::ostream* os) {
  *os << value.name << "=\"" << value.invalidValue << "\"";
}

/// The computed style of `#t`, a rect with \p attributes inside a group with \p parentAttributes.
std::string ComputedStyleOf(std::string_view parentAttributes, std::string_view attributes) {
  SVGDocument document = instantiateSubtree("<g " + std::string(parentAttributes) +
                                            "><rect id='t' " + std::string(attributes) + "/></g>");
  std::ostringstream result;
  result << document.querySelector("#t").value().getComputedStyle();
  return result.str();
}

std::string AttributeText(std::string_view name, std::string_view value) {
  return std::string(name) + "=\"" + std::string(value) + "\"";
}

class InvalidPresentationAttributeTest : public testing::TestWithParam<InvalidAttributeCase> {};

// SVG 2 section 4.2: an invalid presentation attribute counts as the property's initial value, so
// it hides the inherited value.
TEST_P(InvalidPresentationAttributeTest, ComputesToInitialValue) {
  const auto& [name, parentValue, invalidValue] = GetParam();
  const std::string parent = AttributeText(name, parentValue);
  const std::string initial = ComputedStyleOf(parent, AttributeText(name, "initial"));
  ASSERT_THAT(ComputedStyleOf(parent, ""), testing::Ne(initial))
      << "the parent must set a value other than the initial one";

  EXPECT_THAT(ComputedStyleOf(parent, AttributeText(name, invalidValue)), Eq(initial));
}

TEST_P(InvalidPresentationAttributeTest, RuntimeEditMatchesParseAndRemovalRestoresInheritance) {
  const auto& [name, parentValue, invalidValue] = GetParam();
  const std::string parent = AttributeText(name, parentValue);
  for (const std::string_view style : {"", "style=\"opacity: 0.5\""}) {
    SCOPED_TRACE(style);
    SVGDocument document =
        instantiateSubtree("<g " + parent + "><rect id='t' " + AttributeText(name, parentValue) +
                           " " + std::string(style) + "/></g>");
    SVGElement target = document.querySelector("#t").value();
    const auto computed = [&]() {
      std::ostringstream result;
      result << target.getComputedStyle();
      return result.str();
    };

    target.setAttribute(name, invalidValue);
    EXPECT_THAT(target.getAttribute(name), Optional(RcString(invalidValue)));
    EXPECT_THAT(computed(), Eq(ComputedStyleOf(parent, std::string(style) + " " +
                                                           AttributeText(name, "initial"))));

    target.removeAttribute(name);
    EXPECT_THAT(target.getAttribute(name), Eq(std::nullopt));
    EXPECT_THAT(computed(), Eq(ComputedStyleOf(parent, style)));
  }
}

INSTANTIATE_TEST_SUITE_P(InheritedProperties, InvalidPresentationAttributeTest,
                         testing::Values(InvalidAttributeCase{"fill", "red", "bogus"},
                                         InvalidAttributeCase{"fill", "red", ""},
                                         InvalidAttributeCase{"fill", "red", "lime !important"},
                                         InvalidAttributeCase{"fill", "red", "var(1)"},
                                         InvalidAttributeCase{"color", "red", "bogus"},
                                         InvalidAttributeCase{"stroke", "red", "bogus"},
                                         InvalidAttributeCase{"stroke-width", "5", "-2"},
                                         InvalidAttributeCase{"stroke-dasharray", "10 4", "10 -4"},
                                         InvalidAttributeCase{"stroke-linejoin", "round", "arcs"},
                                         InvalidAttributeCase{"stroke-linecap", "round", "bogus"},
                                         InvalidAttributeCase{"fill-rule", "evenodd", "bogus"},
                                         InvalidAttributeCase{"clip-rule", "evenodd", "bogus"},
                                         InvalidAttributeCase{"fill-opacity", "0.5", "bogus"},
                                         InvalidAttributeCase{"visibility", "hidden", "bogus"},
                                         InvalidAttributeCase{"text-anchor", "end", "bogus"},
                                         InvalidAttributeCase{"font-size", "30", "-4"},
                                         InvalidAttributeCase{"font-weight", "bold", "bogus"},
                                         InvalidAttributeCase{"marker-start", "url(#m)", "bogus"}));

TEST(SVGStyleCascadeTests, InvalidPresentationAttributeCascade) {
  const PaintServer black(PaintServer::Solid(Color(RGBA(0, 0, 0, 0xFF))));
  const PaintServer red(PaintServer::Solid(Color(RGBA(0xFF, 0, 0, 0xFF))));
  const PaintServer lime(PaintServer::Solid(Color(RGBA(0, 0xFF, 0, 0xFF))));
  SVGDocument document = instantiateSubtree(R"svg(
    <style>.ruled { fill: lime }</style>
    <g fill="red">
      <rect id="plain" fill="bogus"/>
      <rect id="ruled" class="ruled" fill="bogus"/>
      <rect id="inline" style="fill: lime" fill="bogus"/>
      <rect id="invalidDeclaration" style="fill: bogus"/>
      <rect id="failedVariable" fill="var(--missing)"/>
      <rect id="revert" fill="revert"/>
      <rect id="revertLayer" fill="Revert-Layer"/>
      <rect id="commentedInherit" fill="inherit/**/"/>
      <rect id="escapedInherit" fill="\69nherit"/>
    </g>
  )svg");
  const auto fill = [&](std::string_view selector) {
    return document.querySelector(selector).value().getComputedStyle().fill.get();
  };

  EXPECT_THAT(fill("#plain"), Optional(black));
  EXPECT_THAT(fill("#ruled"), Optional(lime));
  EXPECT_THAT(fill("#inline"), Optional(lime));
  // An invalid declaration is ignored, and a failed substitution is `unset`.
  EXPECT_THAT(fill("#invalidDeclaration"), Optional(red));
  EXPECT_THAT(fill("#failedVariable"), Optional(red));
  // The attribute's own declaration is rolled back, which leaves inheritance.
  EXPECT_THAT(fill("#revert"), Optional(red));
  EXPECT_THAT(fill("#revertLayer"), Optional(red));
  EXPECT_THAT(fill("#commentedInherit"), Optional(red));
  EXPECT_THAT(fill("#escapedInherit"), Optional(red));
}

/// `revert` and `revert-layer` leave inheritance, however the keyword is written. Any other value
/// next to them makes the attribute invalid, which gives the initial value.
TEST(SVGStyleCascadeTests, RollbackKeywordsInPresentationAttributes) {
  const PaintServer black(PaintServer::Solid(Color(RGBA(0, 0, 0, 0xFF))));
  const PaintServer red(PaintServer::Solid(Color(RGBA(0xFF, 0, 0, 0xFF))));
  struct Case {
    std::string_view value;
    const PaintServer& expected;
  };
  for (const auto& [value, expected] : {
           Case{"revert", red},
           Case{"REVERT", red},
           Case{" revert\t", red},
           Case{"revert/**/", red},
           Case{"revert /* x", red},
           Case{"/**/revert", red},
           Case{" /* a */ Revert /* b */ ", red},
           Case{R"(\72 evert)", red},
           Case{"revert-layer", red},
           Case{"Revert-LAYER", red},
           Case{" revert-layer ", red},
           Case{"revert-layer/**/", red},
           Case{"/**/revert-layer", red},
           Case{R"(revert\2dlayer)", red},
           Case{"revert red", black},
           Case{"revert/**/red", black},
           Case{"revert/**/-layer", black},
           Case{"revert revert-layer", black},
       }) {
    SCOPED_TRACE(value);
    SVGDocument document =
        instantiateSubtree(R"(<g fill="red"><rect id="parsed" fill=")" + std::string(value) +
                           R"("/><rect id="edited" fill="blue"/></g>)");
    SVGElement edited = document.querySelector("#edited").value();
    edited.setAttribute("fill", value);
    EXPECT_THAT(document.querySelector("#parsed").value().getComputedStyle().fill.get(),
                Optional(expected));
    EXPECT_THAT(edited.getComputedStyle().fill.get(), Optional(expected));
  }
}

// The user agent sheet hides the overflow of a nested `<svg>`; SVG 2 uses this case as its example.
TEST(SVGStyleCascadeTests, InvalidPresentationAttributeOverridesUserAgentSheet) {
  SVGDocument document = instantiateSubtree(R"svg(
    <svg id="absent"/>
    <svg id="invalid" overflow="invalid"/>
  )svg");
  SVGElement absent = document.querySelector("#absent").value();
  const auto overflow = [](const SVGElement& element) {
    return element.getComputedStyle().overflow.get();
  };
  EXPECT_THAT(overflow(absent), Optional(Overflow::Hidden));
  EXPECT_THAT(overflow(document.querySelector("#invalid").value()), Optional(Overflow::Visible));

  absent.setAttribute("overflow", "invalid");
  EXPECT_THAT(overflow(absent), Optional(Overflow::Visible));
  absent.removeAttribute("overflow");
  EXPECT_THAT(overflow(absent), Optional(Overflow::Hidden));
}

TEST(SVGStyleCascadeTests, InvalidGeometryAttributeYieldsToAuthorRule) {
  SVGDocument document = instantiateSubtree(R"svg(
    <style>.ruled { r: 7px }</style>
    <circle id="plain" r="5"/>
    <circle id="ruled" class="ruled" r="5"/>
  )svg");
  auto plain = document.querySelector("#plain")->cast<SVGCircleElement>();
  auto ruled = document.querySelector("#ruled")->cast<SVGCircleElement>();
  plain.setAttribute("r", "bogus");
  ruled.setAttribute("r", "bogus");
  EXPECT_THAT(plain.computedR(), Eq(Lengthd(0)));
  EXPECT_THAT(ruled.computedR(), Eq(Lengthd(7, Lengthd::Unit::Px)));
}

TEST(SVGStyleCascadeTests, UseXYLiveAttributeEditsAndCppSetters) {
  auto doc = instantiateSubtree(R"svg(
    <style>
      use { y: 6px; }
    </style>
    <defs>
      <rect id="box" width="4" height="3" fill="black"/>
    </defs>
    <use id="u" href="#box" x="1" y="2"/>
    <use id="uBad" href="#box" x="bogus" y="2"/>
  )svg");

  const auto maybeUBad = doc.querySelector("#uBad");
  ASSERT_THAT(maybeUBad, Optional(testing::_));
  const auto uBad = maybeUBad->cast<SVGUseElement>();
  EXPECT_THAT(uBad.x(), Eq(Lengthd(0.0, Lengthd::Unit::None)));
  EXPECT_THAT(uBad.worldBounds(), Optional(Box2d(Vector2d(0.0, 6.0), Vector2d(4.0, 9.0))));

  const auto maybeUse = doc.querySelector("#u");
  ASSERT_THAT(maybeUse, Optional(testing::_));
  auto use = maybeUse->cast<SVGUseElement>();
  EXPECT_THAT(use.worldBounds(), Optional(Box2d(Vector2d(1.0, 6.0), Vector2d(5.0, 9.0))));

  // Updating presentation attributes applies where CSS does not declare the property (`x`), and
  // yields where `<style>` declares `y`.
  use.setAttribute("x", "4");
  use.setAttribute("y", "9");
  EXPECT_THAT(use.x(), Eq(Lengthd(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(use.y(), Eq(Lengthd(9.0, Lengthd::Unit::None)));
  EXPECT_THAT(use.worldBounds(), Optional(Box2d(Vector2d(4.0, 6.0), Vector2d(8.0, 9.0))));

  // Live `setAttribute` with an invalid presentation value applies the initial value while storing
  // the raw attribute string, like parsing it does.
  use.setAttribute("x", "bogus");
  EXPECT_THAT(use.getAttribute("x"), Optional(RcString("bogus")));
  EXPECT_THAT(use.x(), Eq(Lengthd(0.0, Lengthd::Unit::None)));
  EXPECT_THAT(use.worldBounds(), Optional(Box2d(Vector2d(0.0, 6.0), Vector2d(4.0, 9.0))));

  use.removeAttribute("x");
  use.removeAttribute("y");
  EXPECT_THAT(use.x(), Eq(Lengthd(0.0, Lengthd::Unit::None)));
  EXPECT_THAT(use.worldBounds(), Optional(Box2d(Vector2d(0.0, 6.0), Vector2d(4.0, 9.0))));

  // C++ typed setters write at Override specificity, beating stylesheet and inline !important
  // rules, and survive removing the XML attribute.
  use.setStyle("x: 9px !important; y: 10px !important");
  EXPECT_THAT(use.worldBounds(), Optional(Box2d(Vector2d(9.0, 10.0), Vector2d(13.0, 13.0))));

  use.setX(Lengthd(2.0, Lengthd::Unit::Px));
  use.setY(Lengthd(4.0, Lengthd::Unit::Px));
  use.removeAttribute("y");
  EXPECT_THAT(use.worldBounds(), Optional(Box2d(Vector2d(2.0, 4.0), Vector2d(6.0, 7.0))));
}

TEST(SVGStyleCascadeTests, UseWidthHeightAndSymbolMaskPatternAttributesBeatCss) {
  // 1. `<use>` with `width`/`height` attributes and competing CSS `width`/`height` keeps the
  // attribute dimensions (suppressing CSS `width`/`height` when no XML attributes are authored is
  // tracked separately in #3255).
  auto useSizeWithCss = instantiateSubtree(R"svg(
    <style>
      use { width: 14px; height: 12px; }
    </style>
    <defs>
      <symbol id="sym" viewBox="0 0 4 4" preserveAspectRatio="none">
        <rect width="4" height="4" fill="black"/>
      </symbol>
    </defs>
    <use id="withAttrs" href="#sym" x="1" y="1" width="8" height="4"
         style="width: 14px; height: 12px"/>
  )svg");
  auto useSizeBaseline = instantiateSubtree(R"svg(
    <defs>
      <symbol id="sym" viewBox="0 0 4 4" preserveAspectRatio="none">
        <rect width="4" height="4" fill="black"/>
      </symbol>
    </defs>
    <use id="withAttrs" href="#sym" x="1" y="1" width="8" height="4"/>
  )svg");
  const auto maybeWithAttrs = useSizeWithCss.querySelector("#withAttrs");
  ASSERT_THAT(maybeWithAttrs, Optional(testing::_));
  const auto withAttrs = maybeWithAttrs->cast<SVGUseElement>();
  EXPECT_THAT(withAttrs.computedWidth(), Optional(Lengthd(8.0, Lengthd::Unit::None)));
  EXPECT_THAT(withAttrs.computedHeight(), Optional(Lengthd(4.0, Lengthd::Unit::None)));
  EXPECT_THAT(withAttrs.worldBounds(), Optional(Box2d(Vector2d(1.0, 1.0), Vector2d(9.0, 5.0))));
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(useSizeWithCss).generated,
              Eq(RendererTestUtils::renderToAsciiImage(useSizeBaseline).generated));

  // 2. `<symbol>` with all four geometry attributes beats competing CSS rules.
  auto symbolWithCss = instantiateSubtree(R"svg(
    <style>
      symbol, #symAttrs { x: 8px; y: 8px; width: 12px; height: 10px; }
    </style>
    <defs>
      <symbol id="symAttrs" viewBox="0 0 4 4" preserveAspectRatio="none"
              x="1" y="2" width="6" height="4"
              style="x: 8px; y: 8px; width: 12px; height: 10px">
        <rect width="4" height="4" fill="black"/>
      </symbol>
    </defs>
    <use id="uSymAttrs" href="#symAttrs" x="2" y="1"/>
  )svg");
  auto symbolBaseline = instantiateSubtree(R"svg(
    <defs>
      <symbol id="symAttrs" viewBox="0 0 4 4" preserveAspectRatio="none"
              x="1" y="2" width="6" height="4">
        <rect width="4" height="4" fill="black"/>
      </symbol>
    </defs>
    <use id="uSymAttrs" href="#symAttrs" x="2" y="1"/>
  )svg");
  const auto maybeUSymAttrs = symbolWithCss.querySelector("#uSymAttrs");
  ASSERT_THAT(maybeUSymAttrs, Optional(testing::_));
  EXPECT_THAT(maybeUSymAttrs->cast<SVGUseElement>().worldBounds(),
              Optional(Box2d(Vector2d(3.0, 3.0), Vector2d(9.0, 7.0))));
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(symbolWithCss).generated,
              Eq(RendererTestUtils::renderToAsciiImage(symbolBaseline).generated));

  // 3. `<mask>` and `<pattern>` geometry attributes remain plain non-presentation attributes.
  auto maskedWithCss = instantiateSubtree(R"svg(
    <style>
      mask, #m { x: 8px; y: 8px; width: 8px; height: 8px; }
    </style>
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="8" height="16"
            style="x: 8px; y: 8px; width: 8px; height: 8px">
        <rect width="16" height="16" fill="white"/>
      </mask>
    </defs>
    <rect width="16" height="16" fill="black" mask="url(#m)"/>
  )svg");
  auto maskedBaseline = instantiateSubtree(R"svg(
    <defs>
      <mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="8" height="16">
        <rect width="16" height="16" fill="white"/>
      </mask>
    </defs>
    <rect width="16" height="16" fill="black" mask="url(#m)"/>
  )svg");
  const auto maybeMask = maskedWithCss.querySelector("#m");
  ASSERT_THAT(maybeMask, Optional(testing::_));
  const auto mask = maybeMask->cast<SVGMaskElement>();
  EXPECT_THAT(mask.x(), Optional(Lengthd(0.0, Lengthd::Unit::None)));
  EXPECT_THAT(mask.width(), Optional(Lengthd(8.0, Lengthd::Unit::None)));
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(maskedWithCss).generated,
              Eq(RendererTestUtils::renderToAsciiImage(maskedBaseline).generated));

  auto patternWithCss = instantiateSubtree(R"svg(
    <style>
      pattern, #p { x: 4px; y: 4px; width: 16px; height: 16px; }
    </style>
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" x="0" y="0" width="8" height="8"
               style="x: 4px; y: 4px; width: 16px; height: 16px">
        <rect width="4" height="4" fill="black"/>
      </pattern>
    </defs>
    <rect width="16" height="16" fill="url(#p)"/>
  )svg");
  auto patternBaseline = instantiateSubtree(R"svg(
    <defs>
      <pattern id="p" patternUnits="userSpaceOnUse" x="0" y="0" width="8" height="8">
        <rect width="4" height="4" fill="black"/>
      </pattern>
    </defs>
    <rect width="16" height="16" fill="url(#p)"/>
  )svg");
  const auto maybePattern = patternWithCss.querySelector("#p");
  ASSERT_THAT(maybePattern, Optional(testing::_));
  const auto pattern = maybePattern->cast<SVGPatternElement>();
  EXPECT_THAT(pattern.x(), Eq(Lengthd(0.0, Lengthd::Unit::None)));
  EXPECT_THAT(pattern.width(), Optional(Lengthd(8.0, Lengthd::Unit::None)));
  EXPECT_THAT(RendererTestUtils::renderToAsciiImage(patternWithCss).generated,
              Eq(RendererTestUtils::renderToAsciiImage(patternBaseline).generated));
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

auto OptionalAuthoredSourceRangeIs(std::size_t start, std::size_t end) {
  return Optional(
      testing::AllOf(testing::Field("start", &SourceRange::start, FileOffset::Offset(start)),
                     testing::Field("end", &SourceRange::end, FileOffset::Offset(end))));
}

TEST(SVGStyleCascadeTests, CustomPropertySourceBatchSharesCascadeAndPreservesRequestOrder) {
  auto doc = instantiateSubtree(R"svg(
    <style><![CDATA[
      @layer base, theme;
      @layer base { g { --tone: red; --priority: green !important; } }
      @layer theme {
        #parent { --t\6fne: blue; --priority: red !important; }
        rect { --tone: inherit; }
      }
    ]]></style>
    <g id="parent"><rect id="target" style="--local: gold"/></g>
  )svg");
  const auto target = doc.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));
  std::ignore = target->getComputedStyle();

  const std::vector<std::string_view> names{"--tone",    "--priority", "--local",
                                            "--missing", "--tone",     "--Tone"};
  const auto batch = FindCustomPropertyDeclarations(*target, names, 1024 * 1024);
  ASSERT_TRUE(batch.complete);
  EXPECT_FALSE(batch.budgetExceeded);
  const auto atName = [&](std::string_view authored) {
    const auto start = doc.source().find(authored);
    return OptionalAuthoredSourceRangeIs(start, start + authored.size());
  };
  const auto missing = testing::Eq(std::nullopt);
  const auto expectedDeclarations =
      testing::ElementsAre(atName(R"(--t\6fne)"), atName("--priority"), atName("--local"), missing,
                           atName(R"(--t\6fne)"), missing);
  EXPECT_THAT(batch.declarations, expectedDeclarations);
  EXPECT_THAT(FindCustomPropertyDeclaration(*target, "--tone"), atName(R"(--t\6fne)"));

  std::size_t separateWork = 0;
  for (const std::string_view name : names) {
    const std::vector<std::string_view> one{name};
    const auto separate = FindCustomPropertyDeclarations(*target, one, 1024 * 1024);
    ASSERT_TRUE(separate.complete);
    separateWork += separate.work;
  }
  EXPECT_LT(batch.work, separateWork);

  ASSERT_GT(batch.work, 0u);
  const auto exact = FindCustomPropertyDeclarations(*target, names, batch.work);
  EXPECT_TRUE(exact.complete);
  EXPECT_FALSE(exact.budgetExceeded);
  EXPECT_EQ(exact.work, batch.work);
  EXPECT_THAT(exact.declarations, expectedDeclarations);
  const auto refused = FindCustomPropertyDeclarations(*target, names, batch.work - 1);
  EXPECT_FALSE(refused.complete);
  EXPECT_TRUE(refused.budgetExceeded);
  EXPECT_EQ(refused.work, batch.work - 1);
  EXPECT_THAT(refused.declarations,
              testing::ElementsAre(missing, missing, missing, missing, missing, missing));
}

TEST(SVGStyleCascadeTests, CustomPropertySourceBatchDistinguishesUnpreparedFromBudgetRefusal) {
  auto doc = instantiateSubtree(R"(<rect id="target" style="--tone: blue"/>)");
  const auto target = doc.querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));
  const std::vector<std::string_view> names{"--tone", "--tone", "fill"};

  const auto unprepared = FindCustomPropertyDeclarations(*target, names, 128);
  EXPECT_FALSE(unprepared.complete);
  EXPECT_FALSE(unprepared.budgetExceeded);
  EXPECT_GT(unprepared.work, 0u);
  EXPECT_LT(unprepared.work, 128u);
  const auto missing = testing::Eq(std::nullopt);
  EXPECT_THAT(unprepared.declarations, testing::ElementsAre(missing, missing, missing));

  std::ignore = target->getComputedStyle();
  const auto noWork = FindCustomPropertyDeclarations(*target, names, 0);
  EXPECT_FALSE(noWork.complete);
  EXPECT_TRUE(noWork.budgetExceeded);
  EXPECT_EQ(noWork.work, 0u);
}

TEST(SVGStyleCascadeTests, EmptySubstringPrefixAndSuffixAttributeSelectorsMatchNothing) {
  auto doc = instantiateSubtree(R"svg(
    <style><![CDATA[
      rect { fill: black; stroke: black; }
      [a] { stroke: blue; }
      [a=""] { fill: green; }
      [a="" i] { opacity: 0.5; }
      [a*=""] { fill: red; }
      [a^=""] { fill: red; }
      [a$=""] { fill: red; }
      [a*="" i] { stroke: red; }
      [a^="" i] { stroke: red; }
      [a$="" i] { stroke: red; }
      [|a*=""] { fill: red; }
      [*|a*=""] { fill: red; }
      [ns|a*=""] { fill: red; }
    ]]></style>
    <g id="container" xmlns:ns="urn:example:ns">
      <rect id="non-empty" a="x" ns:a="x" width="10" height="10" />
      <rect id="empty-val" a="" ns:a="" width="10" height="10" />
      <rect id="absent" width="10" height="10" />
    </g>
  )svg");

  auto container = doc.querySelector("#container");
  auto nonEmpty = doc.querySelector("#non-empty");
  auto emptyVal = doc.querySelector("#empty-val");
  auto absent = doc.querySelector("#absent");
  ASSERT_THAT(container, Optional(testing::_));
  ASSERT_THAT(nonEmpty, Optional(testing::_));
  ASSERT_THAT(emptyVal, Optional(testing::_));
  ASSERT_THAT(absent, Optional(testing::_));

  const auto queriedId = [](auto& queryRoot, std::string_view selector) -> std::optional<RcString> {
    if (const std::optional<SVGElement> match = queryRoot.querySelector(selector)) {
      return match->id();
    }
    return std::nullopt;
  };

  for (const std::string_view selector : {
           "[a*=\"\"]",
           "[a^=\"\"]",
           "[a$=\"\"]",
           "[a*=\"\" i]",
           "[a^=\"\" i]",
           "[a$=\"\" i]",
           "[a*=\"\" s]",
           "[a^=\"\" s]",
           "[a$=\"\" s]",
           "[|a*=\"\"]",
           "[*|a*=\"\"]",
           "[ns|a*=\"\"]",
           "[a~=\"\"]",
           "[a~=\"\" i]",
       }) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(queriedId(doc, selector), testing::Eq(std::nullopt));
    EXPECT_THAT(queriedId(*container, selector), testing::Eq(std::nullopt));
  }

  EXPECT_THAT(queriedId(doc, "[a]"), Optional(testing::Eq("non-empty")));
  EXPECT_THAT(queriedId(doc, "[a=\"\"]"), Optional(testing::Eq("empty-val")));
  EXPECT_THAT(queriedId(doc, "[a=\"\" i]"), Optional(testing::Eq("empty-val")));

  const PaintServer black = PaintServer::Solid(Color(RGBA(0, 0, 0, 255)));
  const PaintServer blue = PaintServer::Solid(Color(RGBA(0, 0, 255, 255)));
  const PaintServer green = PaintServer::Solid(Color(RGBA(0, 128, 0, 255)));

  const auto& nonEmptyStyle = nonEmpty->getComputedStyle();
  EXPECT_THAT(nonEmptyStyle.fill.get(), Optional(black));
  EXPECT_THAT(nonEmptyStyle.stroke.get(), Optional(blue));
  EXPECT_THAT(nonEmptyStyle.opacity.get(), Optional(testing::DoubleEq(1.0)));

  const auto& emptyValStyle = emptyVal->getComputedStyle();
  EXPECT_THAT(emptyValStyle.fill.get(), Optional(green));
  EXPECT_THAT(emptyValStyle.stroke.get(), Optional(blue));
  EXPECT_THAT(emptyValStyle.opacity.get(), Optional(testing::DoubleEq(0.5)));

  const auto& absentStyle = absent->getComputedStyle();
  EXPECT_THAT(absentStyle.fill.get(), Optional(black));
  EXPECT_THAT(absentStyle.stroke.get(), Optional(black));
  EXPECT_THAT(absentStyle.opacity.get(), Optional(testing::DoubleEq(1.0)));

  absent->setAttribute("a", "");
  const auto& mutatedEmptyStyle = absent->getComputedStyle();
  EXPECT_THAT(mutatedEmptyStyle.fill.get(), Optional(green));
  EXPECT_THAT(mutatedEmptyStyle.stroke.get(), Optional(blue));
  EXPECT_THAT(mutatedEmptyStyle.opacity.get(), Optional(testing::DoubleEq(0.5)));
  EXPECT_THAT(queriedId(doc, "[a*=\"\"]"), testing::Eq(std::nullopt));
}

TEST(SVGStyleCascadeTests, SubstringAttributeSelectorsBuildPrefixTableOnceAcrossCascadeAndQuery) {
  constexpr std::size_t kElementCount = 200;
  std::string svgSource = R"svg(
    <style><![CDATA[
      rect { fill: black; stroke: black; }
      [data-tag*="aabaac"] { fill: green; }
      [*|tag*="AABAAC" i] { stroke: blue; }
    ]]></style>
    <g id="container" xmlns:ns="urn:example:ns">
  )svg";
  for (std::size_t i = 0; i < kElementCount; ++i) {
    const std::string suffix = std::to_string(1000 + i);
    std::string value;
    if (i % 4 == 1) {
      value = "aabaabaac_" + suffix;
    } else if (i % 4 == 3) {
      value = "AaBaAbAaC_" + suffix;
    } else {
      value = "aabaabaab_" + suffix;
    }
    svgSource += "<rect id=\"r" + std::to_string(i) + "\" data-tag=\"" + value + "\" ns:tag=\"" +
                 value + "\" width=\"10\" height=\"10\" />\n";
  }
  svgSource += "</g>";

  const std::size_t before = css::details::SubstringPrefixTableBuildsForTesting();
  auto doc = instantiateSubtree(svgSource);

  auto r0 = doc.querySelector("#r0");
  auto r1 = doc.querySelector("#r1");
  auto r3 = doc.querySelector("#r3");
  ASSERT_THAT(r0, Optional(testing::_));
  ASSERT_THAT(r1, Optional(testing::_));
  ASSERT_THAT(r3, Optional(testing::_));

  const PaintServer black = PaintServer::Solid(Color(RGBA(0, 0, 0, 255)));
  const PaintServer green = PaintServer::Solid(Color(RGBA(0, 128, 0, 255)));
  const PaintServer blue = PaintServer::Solid(Color(RGBA(0, 0, 255, 255)));

  EXPECT_THAT(r0->getComputedStyle().fill.get(), Optional(black));
  EXPECT_THAT(r0->getComputedStyle().stroke.get(), Optional(black));
  EXPECT_THAT(r1->getComputedStyle().fill.get(), Optional(green));
  EXPECT_THAT(r1->getComputedStyle().stroke.get(), Optional(blue));
  EXPECT_THAT(r3->getComputedStyle().fill.get(), Optional(black));
  EXPECT_THAT(r3->getComputedStyle().stroke.get(), Optional(blue));

  const auto match197 = doc.querySelector("[data-tag*='aabaac_1197']");
  const auto match199 = doc.querySelector("[*|tag*='AABAAC_1199' i]");
  ASSERT_THAT(match197, Optional(testing::_));
  ASSERT_THAT(match199, Optional(testing::_));
  EXPECT_EQ(match197->id(), "r197");
  EXPECT_EQ(match199->id(), "r199");

  const std::size_t after = css::details::SubstringPrefixTableBuildsForTesting();
  EXPECT_EQ(after - before, 4u);
}

}  // namespace
TEST(SVGStyleCascadeTests, CustomPropertySourceChargesEncodedInlineOwnerOnlyOncePerBatch) {
  constexpr std::string_view encodedName = "--o&#110;e";
  constexpr std::string_view extra = "ordinary trivia";
  const auto query = [&](std::string_view comment, std::span<const std::string_view> names) {
    std::string body = R"svg(<rect id="target" style="--o&#110;e:red; --two:blue;
        --three:green; --label:'A &amp; B'; /*)svg";
    body += comment;
    body += R"svg(*/"/>)svg";
    auto document = instantiateSubtree(body);
    const auto target = document.querySelector("#target");
    EXPECT_THAT(target, Optional(testing::_));
    if (!target) {
      return std::size_t{};
    }
    std::ignore = target->getComputedStyle();
    constexpr std::size_t kWork = 4096;
    const auto batch = FindCustomPropertyDeclarations(*target, names, kWork);
    EXPECT_TRUE(batch.complete);
    EXPECT_FALSE(batch.budgetExceeded);
    EXPECT_THAT(batch.declarations, testing::SizeIs(names.size()));
    const auto offset = document.source().find(encodedName);
    if (!batch.declarations.empty()) {
      EXPECT_THAT(batch.declarations.front(),
                  OptionalAuthoredSourceRangeIs(offset, offset + encodedName.size()));
    }
    if (batch.work > 0) {
      const auto rejected = FindCustomPropertyDeclarations(*target, names, batch.work - 1);
      EXPECT_FALSE(rejected.complete);
      EXPECT_TRUE(rejected.budgetExceeded);
    }
    return batch.work;
  };
  const std::array<std::string_view, 1> one{"--one"};
  const std::array<std::string_view, 3> all{"--one", "--two", "--three"};
  EXPECT_EQ(query(extra, one) - query("", one), 2 * extra.size());
  EXPECT_EQ(query(extra, all) - query("", all), 2 * extra.size());
}

/// Matches an element whose computed fill is the opaque color \p rgba.
MATCHER_P(FillIs, rgba, "has the fill " + testing::PrintToString(rgba)) {
  return testing::ExplainMatchResult(Optional(PaintServer::Solid(Color(rgba))),
                                     arg.getComputedStyle().fill.get(), result_listener);
}

constexpr RGBA kBlue(0, 0, 255, 255);
constexpr RGBA kLime(0, 255, 0, 255);

TEST(SVGStyleCascadeTests, DisabledStylesheetLeavesTheCascadeAndReturns) {
  auto doc = instantiateSubtree(R"(
    <style id="low">rect { fill: red; } g { fill: lime; }</style>
    <style id="high">rect { fill: blue; }</style>
    <rect id="r" width="10" height="10" />
    <g><circle id="inherits" r="4" /></g>
  )");
  const SVGElement rect = doc.querySelector("#r").value();
  const SVGElement circle = doc.querySelector("#inherits").value();
  SVGStyleElement low = doc.querySelector("#low")->cast<SVGStyleElement>();
  SVGStyleElement high = doc.querySelector("#high")->cast<SVGStyleElement>();
  ASSERT_THAT(rect, FillIs(kBlue));
  ASSERT_THAT(circle, FillIs(kLime));

  high.setDisabled(true);
  EXPECT_THAT(rect, FillIs(kRed));
  low.setDisabled(true);
  EXPECT_THAT(rect, FillIs(RGBA(0, 0, 0, 255)));
  EXPECT_THAT(circle, FillIs(RGBA(0, 0, 0, 255)));

  // The order of the sheets is kept, whichever order they are enabled in.
  high.setDisabled(false);
  low.setDisabled(false);
  EXPECT_THAT(rect, FillIs(kBlue));
  EXPECT_THAT(circle, FillIs(kLime));
}

TEST(SVGStyleCascadeTests, DisabledStylesheetDoesNotOrderLayers) {
  auto doc = instantiateSubtree(R"(
    <style id="order">@layer strong, weak;</style>
    <style>
      @layer weak { rect { fill: red; } }
      @layer strong { rect { fill: blue; } }
    </style>
    <rect id="r" width="10" height="10" />
  )");
  const SVGElement rect = doc.querySelector("#r").value();
  SVGStyleElement order = doc.querySelector("#order")->cast<SVGStyleElement>();
  ASSERT_THAT(rect, FillIs(kRed));

  order.setDisabled(true);
  EXPECT_THAT(rect, FillIs(kBlue));
  order.setDisabled(false);
  EXPECT_THAT(rect, FillIs(kRed));
}

TEST(SVGStyleCascadeTests, InactiveStylesheetHasNoMatchedRules) {
  auto doc = instantiateSubtree(R"(
    <style id="s">rect { fill: red; }</style>
    <rect id="r" width="10" height="10" />
  )");
  const SVGElement rect = doc.querySelector("#r").value();
  const auto authorRules = [&rect] {
    auto rules = CollectMatchedStyleRules(rect);
    std::erase_if(rules, [](const auto& rule) { return rule.isUserAgentStylesheet; });
    return rules;
  };
  ASSERT_THAT(authorRules(), testing::SizeIs(1));

  SVGStyleElement style = doc.querySelector("#s")->cast<SVGStyleElement>();
  style.setDisabled(true);
  EXPECT_THAT(authorRules(), testing::IsEmpty());

  // The rule still exists, so an editor can show the one at a source position.
  EXPECT_THAT(FindStyleRuleAtSourceOffset(doc, doc.source().find("red")),
              testing::Ne(std::nullopt));

  // The same applies to a stylesheet whose media do not match.
  style.setDisabled(false);
  style.setMedia("print");
  EXPECT_THAT(authorRules(), testing::IsEmpty());
  EXPECT_THAT(FindStyleRuleAtSourceOffset(doc, doc.source().find("red")),
              testing::Ne(std::nullopt));
}

TEST(SVGStyleCascadeTests, SourceLookupFindsRulesInNonMatchingMediaAndDisabledStylesheets) {
  auto verifyCollectedAndVisited = [](const SVGDocument& doc, std::size_t offset,
                                      std::string_view expectedProperty,
                                      std::optional<SVGStylesheetRule>* outRule = nullptr) {
    const auto collected = CollectStylesheetRuleAtSourceOffset(doc, offset);
    ASSERT_THAT(collected, testing::Optional(testing::_));
    ASSERT_THAT(collected->stylesheetElement, testing::Optional(testing::_));
    ASSERT_THAT(collected->ruleCssRange, testing::Optional(testing::_));

    bool visited = false;
    bool sawProperty = false;
    const bool ok = VisitAuthoredStylesheetDeclarations(
        *collected->stylesheetElement, collected->ruleIndex, *collected->ruleCssRange,
        [&](std::string_view, std::span<const css::Declaration> declarations) {
          visited = true;
          for (const css::Declaration& decl : declarations) {
            if (decl.name == expectedProperty) {
              sawProperty = true;
            }
          }
        });
    EXPECT_TRUE(ok);
    EXPECT_TRUE(visited);
    EXPECT_TRUE(sawProperty);
    if (outRule != nullptr) {
      *outRule = *collected;
    }
  };

  // Non-matching media attribute without XML entities: Find, Collect, and Visit all succeed.
  {
    auto doc = instantiateSubtree(R"(
      <style media="print">svg > rect { fill: red; }</style>
      <rect id="r" width="10" height="10" />
    )");
    const std::size_t offset = doc.source().find("fill: red");
    ASSERT_NE(offset, std::string_view::npos);
    EXPECT_THAT(FindStyleRuleAtSourceOffset(doc, offset), testing::Optional(testing::_));
    verifyCollectedAndVisited(doc, offset, "fill");
  }

  // Non-matching media attribute with XML entity: Collect and Visit succeed.
  {
    auto doc = instantiateSubtree(R"(
      <style media="print">svg &gt; rect { fill: red; }</style>
      <rect id="r" width="10" height="10" />
    )");
    const std::size_t offset = doc.source().find("fill: red");
    ASSERT_NE(offset, std::string_view::npos);
    verifyCollectedAndVisited(doc, offset, "fill");
  }

  // Non-matching @media rule before an active rule: both are found, and the active rule's
  // ruleIndex matches CollectMatchedStyleRules and CollectStylesheetRules.
  {
    auto doc = instantiateSubtree(R"(
      <style>@media print { svg > rect { fill: red; } } rect { fill: blue; }</style>
      <rect id="r" width="10" height="10" />
    )");
    const std::size_t printOffset = doc.source().find("fill: red");
    const std::size_t activeOffset = doc.source().find("fill: blue");
    ASSERT_NE(printOffset, std::string_view::npos);
    ASSERT_NE(activeOffset, std::string_view::npos);

    const auto printFound = FindStyleRuleAtSourceOffset(doc, printOffset);
    ASSERT_THAT(printFound, testing::Optional(testing::_));
    std::optional<SVGStylesheetRule> printCollected;
    verifyCollectedAndVisited(doc, printOffset, "fill", &printCollected);
    ASSERT_THAT(printCollected, testing::Optional(testing::_));
    EXPECT_EQ(printFound->ruleIndex, printCollected->ruleIndex);

    const auto activeFound = FindStyleRuleAtSourceOffset(doc, activeOffset);
    ASSERT_THAT(activeFound, testing::Optional(testing::_));
    std::optional<SVGStylesheetRule> activeCollected;
    verifyCollectedAndVisited(doc, activeOffset, "fill", &activeCollected);
    ASSERT_THAT(activeCollected, testing::Optional(testing::_));
    EXPECT_EQ(activeFound->ruleIndex, activeCollected->ruleIndex);
    EXPECT_NE(printFound->ruleIndex, activeFound->ruleIndex);

    auto matched = CollectMatchedStyleRules(*doc.querySelector("#r"));
    std::erase_if(matched, [](const auto& rule) { return rule.isUserAgentStylesheet; });
    ASSERT_THAT(matched, testing::SizeIs(1));
    EXPECT_EQ(matched.front().ruleIndex, activeFound->ruleIndex);

    const auto activeRules = CollectStylesheetRules(doc);
    ASSERT_THAT(activeRules, testing::SizeIs(1));
    EXPECT_EQ(activeRules.front().ruleIndex, activeFound->ruleIndex);
  }

  // Non-matching @media rule with XML entity: Collect and Visit succeed.
  {
    auto doc = instantiateSubtree(R"(
      <style>@media print { svg &gt; rect { fill: red; } }</style>
      <rect id="r" width="10" height="10" />
    )");
    const std::size_t offset = doc.source().find("fill: red");
    ASSERT_NE(offset, std::string_view::npos);
    verifyCollectedAndVisited(doc, offset, "fill");
  }

  // Disabled stylesheet: Find, Collect, and Visit still succeed.
  {
    auto doc = instantiateSubtree(R"(
      <style id="s">svg &gt; rect { fill: red; }</style>
      <rect id="r" width="10" height="10" />
    )");
    doc.querySelector("#s")->cast<SVGStyleElement>().setDisabled(true);
    const std::size_t offset = doc.source().find("fill: red");
    ASSERT_NE(offset, std::string_view::npos);
    verifyCollectedAndVisited(doc, offset, "fill");
  }
}

TEST(SVGStyleCascadeTests, NewContentsEnableAStylesheet) {
  auto doc = instantiateSubtree(R"(
    <style id="s">rect { fill: red; }</style>
    <rect id="r" width="10" height="10" />
  )");
  const SVGElement rect = doc.querySelector("#r").value();
  SVGStyleElement style = doc.querySelector("#s")->cast<SVGStyleElement>();
  style.setDisabled(true);
  ASSERT_THAT(rect, FillIs(RGBA(0, 0, 0, 255)));

  style.setContents("rect { fill: blue; }");
  EXPECT_FALSE(style.disabled());
  EXPECT_THAT(rect, FillIs(kBlue));

  style.setDisabled(true);
  style.setContents("");
  EXPECT_FALSE(style.disabled());
}

/// A source edit inside one rule restyles only what that rule can match. It also enables the sheet,
/// so the rules it did not touch apply again too.
TEST(SVGStyleCascadeTests, SourceEditOfADisabledStylesheetBringsBackEveryRule) {
  auto doc = instantiateSubtree(R"(
    <style id="s">.a { fill: red; } .b { fill: blue; }</style>
    <rect id="a" class="a" width="10" height="10" />
    <rect id="b" class="b" width="10" height="10" />
  )");
  const SVGElement a = doc.querySelector("#a").value();
  const SVGElement b = doc.querySelector("#b").value();
  SVGStyleElement style = doc.querySelector("#s")->cast<SVGStyleElement>();
  style.setDisabled(true);
  // Only a document that has been rendered restyles edits narrowly.
  Renderer renderer;
  renderer.draw(doc);
  ASSERT_THAT(a, FillIs(RGBA(0, 0, 0, 255)));
  ASSERT_THAT(b, FillIs(RGBA(0, 0, 0, 255)));

  const std::size_t start = doc.source().find("red");
  ASSERT_NE(start, std::string_view::npos);
  const auto edited = doc.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + 3)},
      .replacement = "lime",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(edited.applied);

  EXPECT_FALSE(style.disabled());
  EXPECT_THAT(a, FillIs(kLime));
  EXPECT_THAT(b, FillIs(kBlue));
}

TEST(SVGStyleCascadeTests, SourceEditElsewhereKeepsAStylesheetDisabled) {
  auto doc = instantiateSubtree(R"(
    <g id="g"><style id="s">rect { fill: red; }</style></g>
    <rect id="r" width="10" height="10" />
  )");
  const SVGElement rect = doc.querySelector("#r").value();
  const SVGStyleElement style = doc.querySelector("#s")->cast<SVGStyleElement>();
  doc.querySelector("#s")->cast<SVGStyleElement>().setDisabled(true);

  // A namespace declaration reads the contents of the elements in its scope again.
  const std::size_t offset = doc.source().find(" id=\"g\"");
  ASSERT_NE(offset, std::string_view::npos);
  const auto edited = doc.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset)},
      .replacement = " xmlns:x=\"http://example.test/x\"",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(edited.applied);
  EXPECT_TRUE(style.disabled());
  EXPECT_THAT(rect, FillIs(RGBA(0, 0, 0, 255)));
}

}  // namespace donner::svg
