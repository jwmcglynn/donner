/// @file
/// Elements inserted into an SVG document through \ref donner::xml::XMLNode behave like the same
/// elements in parsed source.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLNodeTypeComponent.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLWriter.h"
#include "donner/base/xml/components/TreeMutationContext.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"

using testing::ElementsAre;
using testing::Eq;
using testing::Ne;
using testing::Optional;

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;

SVGDocument ParseSVG(std::string_view source) {
  ParseWarningSink sink = ParseWarningSink::Disabled();
  ParseResult<SVGDocument> result = parser::SVGParser::ParseSVG(source, sink);
  EXPECT_THAT(result, NoParseError());
  return std::move(result.result());
}

/// A document with \p content next to an existing `<rect>`.
std::string Source(std::string_view content) {
  return R"(<svg xmlns="http://www.w3.org/2000/svg" xmlns:s="http://www.w3.org/2000/svg" )"
         R"(xmlns:f="urn:foreign" width="64" height="64"><g id="to">)" +
         std::string(content) + R"(</g><rect id="last" y="50" width="4" height="4"/></svg>)";
}

xml::XMLNode XmlNode(const SVGElement& element) {
  return xml::XMLNode::TryCast(element.unsafeEntityHandle()).value();
}

/// Copy \p node to \p document through the public XML API.
xml::XMLNode CopyNode(xml::XMLDocument& document, const xml::XMLNode& node) {
  if (node.type() == xml::XMLNode::Type::Data) {
    return xml::XMLNode::CreateDataNode(document, node.value().value());
  }
  xml::XMLNode copy = xml::XMLNode::CreateElementNode(document, node.tagName());
  for (const xml::XMLQualifiedNameRef& name : node.attributes()) {
    copy.setAttribute(name, node.getAttribute(name).value());
  }
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    copy.appendChild(CopyNode(document, *child));
  }
  return copy;
}

enum class Order {
  SubtreeFirst,  //!< Build the subtree, then insert it.
  ParentFirst,   //!< Insert each element, then add its children to it. Elements with text are
                 //!< inserted complete: text added to an inserted element does not change it.
};

bool HasText(const xml::XMLNode& node) {
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == xml::XMLNode::Type::Data) {
      return true;
    }
  }
  return false;
}

void InsertCopy(xml::XMLDocument& document, xml::XMLNode parent, const xml::XMLNode& node,
                Order order) {
  if (order == Order::SubtreeFirst || node.type() != xml::XMLNode::Type::Element || HasText(node)) {
    parent.appendChild(CopyNode(document, node));
    return;
  }
  xml::XMLNode copy = xml::XMLNode::CreateElementNode(document, node.tagName());
  for (const xml::XMLQualifiedNameRef& name : node.attributes()) {
    copy.setAttribute(name, node.getAttribute(name).value());
  }
  parent.appendChild(copy);
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    InsertCopy(document, copy, *child, order);
  }
}

RendererBitmap Render(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// The document of \ref Source, with \p content inserted into `#to` through the XML API.
SVGDocument InsertedDocument(std::string_view content, Order order = Order::SubtreeFirst) {
  SVGDocument document = ParseSVG(Source(""));
  (void)Render(document);  // The insertion must also update a document that was already drawn.
  const std::string source = Source(content);
  xml::XMLDocument contentDocument =
      xml::XMLParser::Parse(source, xml::XMLParser::Options::ParseAll()).result();
  const xml::XMLNode from = contentDocument.root().firstChild()->firstChild().value();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode to = XmlNode(document.querySelector("#to").value());
  for (auto child = from.firstChild(); child; child = child->nextSibling()) {
    InsertCopy(xmlDocument, to, *child, order);
  }
  return document;
}

/// Type, name, attributes and computed style of \p element and its descendants, one line each.
std::vector<std::string> Describe(const SVGElement& element, const std::string& indent = "") {
  std::map<std::string, std::string> attributes;
  for (const xml::XMLQualifiedNameRef& name : element.attributes()) {
    attributes.emplace(name.toString(), element.getAttribute(name).value().str());
  }
  std::ostringstream line;
  line << indent << element.type() << " " << element.tagName().toString();
  for (const auto& [name, value] : attributes) {
    line << " " << name << "=" << value;
  }
  line << " | fill=" << element.getComputedStyle().fill.get().value()
       << " opacity=" << element.getComputedStyle().opacity.get().value();
  std::vector<std::string> result{line.str()};
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    for (std::string& descendant : Describe(*child, indent + "  ")) {
      result.push_back(std::move(descendant));
    }
  }
  return result;
}

std::vector<ElementType> ChildTypes(const SVGElement& element) {
  std::vector<ElementType> types;
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    types.push_back(child->type());
  }
  return types;
}

/// Contents of `#to`. All views refer to string literals.
struct InsertedContent {
  std::string_view name;
  std::string_view content;
};

class SVGInsertedXmlElementTest : public testing::TestWithParam<InsertedContent> {};

constexpr InsertedContent kContents[] = {
    {"Rect", R"(<rect id="a" class="b" x="5" y="6" width="20" height="10" fill="red"/>)"},
    {"Group", R"svg(<g opacity="0.5" transform="translate(5)"><path d="M 0 0 h 9 v 9 z"/></g>)svg"},
    {"AttributesThatDoNotParse",
     R"(<g fill="red" stroke="blue"><rect width="20" height="20" fill="bogus"/>)"
     R"(<rect y="25" rx="bogus" width="20" height="9"/><polyline points="1,40 9,40 x"/>)"
     R"(<text x="5 bogus" y="60" stroke="bogus">T</text></g>)"},
    {"Unknown", R"(<wrapper id="w" class="k"><rect width="20" height="20"/></wrapper>)"},
    {"Prefix", R"(<s:rect width="20" height="20" style="fill: blue"/>)"},
    {"ForeignNamespace", R"(<f:rect width="20" height="20"><rect width="9" height="9"/></f:rect>)"},
    {"Text", R"(<text x="4" y="40" font-size="20">a<tspan fill="red">b</tspan>c</text>)"},
    {"Style", R"(<style>rect { fill: green } #last { opacity: 0.5 }</style>)"},
    {"StyleWithOtherMedia",
     R"(<style type="text/css" media="print" title="t">rect { fill: green }</style>)"},
    {"ConditionalProcessing",
     R"(<rect width="20" height="20" fill="red" requiredExtensions="urn:unknown"/>)"
     R"(<rect y="25" width="20" height="20" fill="red" requiredExtensions=""/>)"
     R"(<rect x="25" width="20" height="20" fill="blue" systemLanguage="en, de"/>)"},
    {"Link", R"(<a href="#last" target="_blank"><rect width="20" height="20"/></a>)"},
    {"Title", R"(<title>A title</title><desc>A description</desc>)"},
    {"Gradient",
     R"(<linearGradient id="g"><stop stop-color="red"/><stop offset="1" stop-color="blue"/>)"
     R"svg(</linearGradient><rect width="40" height="40" fill="url(#g)"/>)svg"},
    {"Use", R"(<defs><circle id="c" r="8" cx="9" cy="9"/></defs><use href="#c" x="10"/>)"},
    {"Image",
     R"(<image width="20" height="20" href="data:image/png;base64,)"
     R"(iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5E)"
     R"(rkJggg=="/>)"},
    {"InvalidAttribute",
     R"(<text fill="no color" y="40" font-size="20">a</text><wrapper fill="?" id="w"/>)"},
};

TEST_P(SVGInsertedXmlElementTest, EqualsTheParsedElement) {
  SVGDocument parsed = ParseSVG(Source(GetParam().content));
  const std::vector<std::string> expected = Describe(parsed.svgElement());
  const RendererBitmap expectedBitmap = Render(parsed);

  for (const Order order : {Order::SubtreeFirst, Order::ParentFirst}) {
    SCOPED_TRACE(order == Order::SubtreeFirst ? "subtree first" : "parent first");
    SVGDocument inserted = InsertedDocument(GetParam().content, order);
    EXPECT_THAT(Describe(inserted.svgElement()), testing::ElementsAreArray(expected));
    CompareBitmapToBitmap(Render(inserted), expectedBitmap,
                          "inserted_xml_" + std::string(GetParam().name),
                          PixelmatchIdentityParams());
  }
}

INSTANTIATE_TEST_SUITE_P(Contents, SVGInsertedXmlElementTest, testing::ValuesIn(kContents),
                         [](const auto& info) { return std::string(info.param.name); });

TEST(SVGInsertedXmlElement, IsTheTypedElement) {
  SVGDocument document = InsertedDocument(R"(<rect id="a" class="b" width="20" height="10"/>)");
  const SVGElement element = document.querySelector("#a").value();
  ASSERT_THAT(element.type(), Eq(ElementType::Rect));
  EXPECT_THAT(element.cast<SVGRectElement>().width(), Eq(Lengthd(20)));
  EXPECT_THAT(element.parentElement(), Optional(Eq(document.querySelector("#to").value())));
  EXPECT_THAT(document.querySelector(".b"), Optional(Eq(element)));
  EXPECT_THAT(document.getElementById("a"), Optional(Eq(element)));
}

TEST(SVGInsertedXmlElement, WrapperIsVisibleToQueriesAndTraversal) {
  SVGDocument document = ParseSVG(Source(R"(<rect id="r"/>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const SVGElement rect = document.querySelector("#r").value();
  const SVGElement to = document.querySelector("#to").value();
  xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "wrapper");
  XmlNode(to).insertBefore(wrapper, XmlNode(rect));
  wrapper.appendChild(XmlNode(rect));

  const std::optional<SVGElement> element = document.querySelector("wrapper");
  ASSERT_THAT(element, Ne(std::nullopt));
  EXPECT_THAT(element->type(), Eq(ElementType::Unknown));
  EXPECT_THAT(rect.parentElement(), Optional(Eq(*element)));
  EXPECT_THAT(rect.closest(":not(rect)"), Optional(Eq(*element)));
  EXPECT_THAT(to.firstChild(), Optional(Eq(*element)));
  EXPECT_THAT(element->firstChild(), Optional(Eq(rect)));
}

TEST(SVGInsertedXmlElement, ReplaceChildBuildsTheNewElement) {
  SVGDocument document = ParseSVG(Source(R"(<rect id="r" width="5" height="5"/>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode circle = xml::XMLNode::CreateElementNode(xmlDocument, "circle");
  circle.setAttribute("r", "9");
  XmlNode(document.querySelector("#to").value())
      .replaceChild(circle, XmlNode(document.querySelector("#r").value()));

  EXPECT_THAT(document.querySelector("#r"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("circle")->cast<SVGCircleElement>().r(), Eq(Lengthd(9)));
}

// The namespace of an element can depend on its ancestors, so a subtree gets its types when it is
// inserted into the document.
TEST(SVGInsertedXmlElement, DetachedSubtreeIsBuiltOnInsertion) {
  SVGDocument document = ParseSVG(Source(R"(<rect id="r" width="5" height="5"/>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const SVGElement rect = document.querySelector("#r").value();
  xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  wrapper.appendChild(XmlNode(rect));
  EXPECT_THAT(rect.parentElement(), Eq(std::nullopt));

  XmlNode(document.querySelector("#to").value()).appendChild(wrapper);
  ASSERT_THAT(rect.parentElement(), Ne(std::nullopt));
  EXPECT_THAT(rect.parentElement()->type(), Eq(ElementType::G));
}

TEST(SVGInsertedXmlElement, MoveKeepsTypedValuesAndUnknownElements) {
  SVGDocument document =
      ParseSVG(Source(R"(<rect id="r" width="5" height="5"/><g xmlns="urn:x"><rect id="u"/></g>)"));
  SVGRectElement rect = document.querySelector("#r")->cast<SVGRectElement>();
  const SVGElement unknown = document.querySelector("#u").value();
  rect.setWidth(Lengthd(7));

  xml::XMLNode root = XmlNode(document.svgElement());
  root.appendChild(XmlNode(rect));
  root.appendChild(XmlNode(unknown));
  EXPECT_THAT(rect.width(), Eq(Lengthd(7)));
  EXPECT_THAT(rect.parentElement(), Optional(Eq(SVGElement(document.svgElement()))));
  EXPECT_THAT(unknown.type(), Eq(ElementType::Unknown));

  XmlNode(rect).remove();
  root.appendChild(XmlNode(rect));
  EXPECT_THAT(rect.width(), Eq(Lengthd(7)));
}

TEST(SVGInsertedXmlElement, TextChangeUpdatesEmptyRules) {
  SVGDocument document =
      ParseSVG(Source(R"(<style>wrapper:empty + rect { stroke-width: 7 }</style><rect id="r"/>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const SVGElement rect = document.querySelector("#r").value();
  xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "wrapper");
  XmlNode(rect).parentElement().value().insertBefore(wrapper, XmlNode(rect));
  xml::XMLNode text = xml::XMLNode::CreateDataNode(xmlDocument, "");
  wrapper.appendChild(text);
  (void)Render(document);
  EXPECT_THAT(rect.getComputedStyle().strokeWidth.get(), Optional(Eq(Lengthd(7))));

  text.setValue("x");
  (void)Render(document);
  EXPECT_THAT(rect.getComputedStyle().strokeWidth.get(), Optional(Eq(Lengthd(1))));
}

// A document parsed from an XML tree has no source text, so SVGElement changes the tree directly.
TEST(SVGInsertedXmlElement, InsertingATypedElementBuildsItsXmlChildren) {
  for (const bool hasSource : {false, true}) {
    SCOPED_TRACE(hasSource ? "with source" : "without source");
    const std::string source = Source(R"(<g id="moved"/>)");
    ParseWarningSink sink = ParseWarningSink::Disabled();
    SVGDocument document = hasSource ? ParseSVG(source) : [&] {
      xml::XMLDocument tree;
      xml::XMLDocument parsed = xml::XMLParser::Parse(source).result();
      tree.root().appendChild(CopyNode(tree, parsed.root().firstChild().value()));
      return parser::SVGParser::ParseXMLDocument(std::move(tree), sink).result();
    }();
    ASSERT_THAT(document.hasSourceStore(), Eq(hasSource));
    SVGElement moved = document.querySelector("#moved").value();
    moved.remove();
    xml::XMLDocument xmlDocument = document.xmlDocument();
    XmlNode(moved).appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "circle"));
    EXPECT_THAT(moved.firstChild(), Eq(std::nullopt));

    document.svgElement().appendChild(moved);
    ASSERT_THAT(moved.firstChild(), Ne(std::nullopt));
    EXPECT_THAT(moved.firstChild()->type(), Eq(ElementType::Circle));
  }
}

// Edits that return their mutations are applied from those, so a report would apply them twice.
TEST(SVGInsertedXmlElement, OnlyDirectInsertionsAreReported) {
  SVGDocument document = ParseSVG(Source(R"(<rect id="r"/>)"));
  auto& context = document.unsafeRegistry().ctx().get<donner::components::TreeMutationContext>();
  int reports = 0;
  context.directChange = [&reports, next = context.directChange](
                             const std::function<void()>& change,
                             const xml::XMLMutation& mutation) {
    ++reports;
    next(change, mutation);
  };

  const SVGElement to = document.querySelector("#to").value();
  const std::size_t start = document.source().find(R"(<rect id="r"/>)");
  const xml::ApplySourceEditResult edit = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start)},
      .replacement = "<g><circle/></g>",
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_TRUE(edit.applied);
  SVGElement(to).appendChild(document.querySelector("circle").value());
  SVGElement(to).appendChild(SVGTextElement::Create(document));
  EXPECT_THAT(reports, Eq(0));

  // Building the element does not report anything again.
  xml::XMLDocument xmlDocument = document.xmlDocument();
  const xml::XMLDocument content = xml::XMLParser::Parse("<title>A title</title>").result();
  const xml::XMLNode title = CopyNode(xmlDocument, content.root().firstChild().value());
  reports = 0;
  XmlNode(to).appendChild(title);
  EXPECT_THAT(reports, Eq(1));
  EXPECT_THAT(document.querySelector("title")->cast<SVGTitleElement>().textContent(),
              Eq("A title"));
}

TEST(SVGInsertedXmlElement, RefusedTextLeavesTheElementAndItsSiblings) {
  parser::SVGParser::Options options;
  options.maximumContentProjectionChunks = 2;
  ParseWarningSink sink = ParseWarningSink::Disabled();
  SVGDocument document = parser::SVGParser::ParseSVG(Source(""), sink, options).result();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode group = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  xml::XMLNode text = xml::XMLNode::CreateElementNode(xmlDocument, "text");
  text.setAttribute("x", "5");
  for (int i = 0; i < 3; ++i) {
    text.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, "a"));
  }
  group.appendChild(text);
  group.appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "circle"));
  XmlNode(document.querySelector("#to").value()).appendChild(group);

  const std::optional<SVGElement> inserted = document.querySelector("text");
  ASSERT_THAT(inserted, Ne(std::nullopt));
  const auto element = inserted->cast<SVGTextElement>();
  EXPECT_THAT(element.textContent(), Eq("aaa"));
  EXPECT_THAT(element.xList(), ElementsAre(Lengthd(5)));
  EXPECT_THAT(document.querySelector("text + circle"), Ne(std::nullopt));
}

TEST(SVGInsertedXmlElement, RefusedPayloadsLeaveTheElements) {
  parser::SVGParser::Options options;
  options.maximumParsedPayloadSize = 16 * 1024;
  ParseWarningSink sink = ParseWarningSink::Disabled();
  SVGDocument document = parser::SVGParser::ParseSVG(Source(""), sink, options).result();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode to = XmlNode(document.querySelector("#to").value());

  std::string rules;
  std::string points;
  for (int i = 0; i < 2000; ++i) {
    rules += "#last { fill: red }\n";
    points += "1,2 ";
  }
  xml::XMLNode style = xml::XMLNode::CreateElementNode(xmlDocument, "style");
  style.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, std::string_view(rules)));
  to.appendChild(style);
  xml::XMLNode polygon = xml::XMLNode::CreateElementNode(xmlDocument, "polygon");
  polygon.setAttribute("points", points);
  to.appendChild(polygon);

  EXPECT_THAT(document.querySelector("#last")->getComputedStyle().fill.get(),
              Optional(Eq(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 255)))))));
  const std::optional<SVGElement> inserted = document.querySelector("style + polygon");
  ASSERT_THAT(inserted, Ne(std::nullopt));
  EXPECT_THAT(inserted->cast<SVGPolygonElement>().points().size(), Eq(0u));
}

constexpr std::string_view kGreenRule = "#last { fill: rgb(0, 128, 0) }";

/// A `<style>` with \p text that is not inserted yet.
xml::XMLNode CreateStyle(SVGDocument& document, std::string_view text) {
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode style = xml::XMLNode::CreateElementNode(xmlDocument, "style");
  if (!text.empty()) {
    style.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, text));
  }
  return style;
}

/// Bytes that all stylesheets of \p document reserve.
std::size_t StylesheetBytes(SVGDocument& document) {
  return document.registry()
      .ctx()
      .get<components::ParsedPayloadResourceBudget>()
      .securityStats()
      .stylesheetBytes;
}

std::size_t RuleCount(const SVGElement& style) {
  return style.unsafeEntityHandle()
      .get<components::StylesheetComponent>()
      .stylesheet.rules()
      .size();
}

std::optional<PaintServer> FillOfLast(SVGDocument& document) {
  return document.querySelector("#last")->getComputedStyle().fill.get();
}

testing::Matcher<std::optional<PaintServer>> IsColor(css::RGBA color) {
  return Optional(Eq(PaintServer(PaintServer::Solid(css::Color(color)))));
}

TEST(SVGInsertedXmlElement, StyleKeepsOneStylesheetWhenItIsMoved) {
  SVGDocument parsed = ParseSVG(Source("<style>" + std::string(kGreenRule) + "</style>"));
  const std::size_t expectedBytes = StylesheetBytes(parsed);
  ASSERT_THAT(expectedBytes, testing::Gt(0u));

  SVGDocument document = ParseSVG(Source(""));
  xml::XMLNode to = XmlNode(document.querySelector("#to").value());
  xml::XMLNode root = XmlNode(document.svgElement());
  xml::XMLNode node = CreateStyle(document, kGreenRule);
  ASSERT_THAT(StylesheetBytes(document), Eq(0u));

  const auto expectOneStylesheet = [&](std::string_view step) {
    SCOPED_TRACE(step);
    const std::optional<SVGElement> style = document.querySelector("style");
    ASSERT_THAT(style, Ne(std::nullopt));
    EXPECT_THAT(RuleCount(*style), Eq(1u));
    EXPECT_THAT(StylesheetBytes(document), Eq(expectedBytes));
    EXPECT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 128, 0, 255)));
  };

  to.appendChild(node);
  expectOneStylesheet("inserted");
  std::optional<SVGElement> style = document.querySelector("style");
  ASSERT_THAT(style, Ne(std::nullopt));

  root.appendChild(node);
  expectOneStylesheet("moved to another parent");

  node.remove();
  EXPECT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 0, 0, 255)));
  EXPECT_THAT(StylesheetBytes(document), Eq(expectedBytes));
  to.appendChild(node);
  expectOneStylesheet("removed and inserted again");

  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode group = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  group.appendChild(node);
  root.appendChild(group);
  expectOneStylesheet("moved in a new parent");

  style->remove();
  style.reset();
  EXPECT_THAT(StylesheetBytes(document), Eq(0u));
}

TEST(SVGInsertedXmlElement, AccessorsReadTheInsertedAttributes) {
  for (const Order order : {Order::SubtreeFirst, Order::ParentFirst}) {
    SCOPED_TRACE(order == Order::SubtreeFirst ? "subtree first" : "parent first");
    SVGDocument document = InsertedDocument(
        R"(<style type="text/css" media="screen" title="Theme">rect { opacity: 0.5 }</style>)"
        R"(<a href="#last" target="_blank"><rect id="r" requiredExtensions=" urn:a  urn:b ")"
        R"( systemLanguage="en, de"/><circle requiredExtensions=""/></a>)",
        order);

    SVGStyleElement style = document.querySelector("style")->cast<SVGStyleElement>();
    EXPECT_THAT(style.stylesheetType(), Eq("text/css"));
    EXPECT_THAT(style.media(), Eq("screen"));
    EXPECT_THAT(style.title(), Eq("Theme"));
    EXPECT_THAT(style.disabled(), testing::IsFalse());

    const SVGAElement link = document.querySelector("a")->cast<SVGAElement>();
    EXPECT_THAT(link.target(), Optional(Eq("_blank")));

    const SVGElement rect = document.querySelector("#r").value();
    EXPECT_THAT(rect.cast<SVGGraphicsElement>().requiredExtensions(),
                HoldsValue(Optional(ElementsAre("urn:a", "urn:b"))));
    EXPECT_THAT(rect.cast<SVGGraphicsElement>().systemLanguage(),
                HoldsValue(Optional(ElementsAre("en", "de"))));
    const auto circle = document.querySelector("circle")->cast<SVGGraphicsElement>();
    EXPECT_THAT(circle.requiredExtensions(), HoldsValue(Optional(testing::IsEmpty())));
    EXPECT_THAT(circle.systemLanguage(), HoldsValue(Eq(std::nullopt)));

    // The stylesheet applies until it is disabled or its media does not match.
    EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(0.5));
    style.setDisabled(true);
    EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(1.0));
    style.setDisabled(false);
    EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(0.5));
    style.setMedia("print");
    EXPECT_THAT(style.media(), Eq("print"));
    EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(1.0));
  }
}

TEST(SVGInsertedXmlElement, DisabledStyleStaysDisabledUntilItsTextChanges) {
  SVGDocument document = ParseSVG(Source(""));
  xml::XMLNode node = CreateStyle(document, kGreenRule);
  XmlNode(document.querySelector("#to").value()).appendChild(node);
  SVGStyleElement style = document.querySelector("style")->cast<SVGStyleElement>();
  ASSERT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 128, 0, 255)));

  const auto expectDisabled = [&](std::string_view step) {
    SCOPED_TRACE(step);
    EXPECT_THAT(style.disabled(), testing::IsTrue());
    EXPECT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 0, 0, 255)));
  };
  style.setDisabled(true);
  expectDisabled("disabled");
  XmlNode(document.svgElement()).appendChild(node);
  expectDisabled("moved through the XML API");
  document.svgElement().appendChild(style);
  expectDisabled("written to the source");

  const std::size_t offset = document.source().find("128");
  ASSERT_THAT(offset, Ne(std::string_view::npos));
  const auto edit = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 3)},
      .replacement = "255",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_THAT(edit.applied, testing::IsTrue());
  EXPECT_THAT(style.disabled(), testing::IsFalse());
  EXPECT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 255, 0, 255)));
}

TEST(SVGInsertedXmlElement, TextAddedToAnInsertedStyleIsReadOnce) {
  for (const std::string_view text : {std::string_view(), kGreenRule}) {
    SCOPED_TRACE(text);
    SVGDocument document = ParseSVG(Source(""));
    xml::XMLDocument xmlDocument = document.xmlDocument();
    xml::XMLNode node = CreateStyle(document, text);
    XmlNode(document.querySelector("#to").value()).appendChild(node);
    const SVGElement style = document.querySelector("style").value();
    const std::size_t rules = RuleCount(style);
    const std::size_t bytes = StylesheetBytes(document);

    // Text added later does not change the element while it is only in the tree (#3429).
    constexpr std::string_view kBlueRule = "#last { fill: rgb(0, 0, 255) }";
    node.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, kBlueRule));
    EXPECT_THAT(RuleCount(style), Eq(rules));
    EXPECT_THAT(StylesheetBytes(document), Eq(bytes));

    // Writing the element to the source reads all of its text again.
    document.svgElement().appendChild(style);
    EXPECT_THAT(RuleCount(style), Eq(rules + 1));
    EXPECT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 0, 255, 255)));

    SVGDocument parsed = ParseSVG(document.source());
    EXPECT_THAT(RuleCount(parsed.querySelector("style").value()), Eq(rules + 1));
  }
}

TEST(SVGInsertedXmlElement, SourceEditOfAStyleThatWasInserted) {
  SVGDocument document = ParseSVG(Source(""));
  XmlNode(document.querySelector("#to").value()).appendChild(CreateStyle(document, kGreenRule));
  const SVGElement style = document.querySelector("style").value();
  document.svgElement().appendChild(style);
  ASSERT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 128, 0, 255)));

  const std::size_t offset = document.source().find("128");
  ASSERT_THAT(offset, Ne(std::string_view::npos));
  EXPECT_TRUE(
      document
          .applySourceEdit(xml::XMLEditIntent{
              .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 3)},
              .replacement = "255",
              .sourceVersion = document.sourceVersion(),
          })
          .applied);
  EXPECT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 255, 0, 255)));
  EXPECT_THAT(RuleCount(style), Eq(1u));

  SVGDocument parsed = ParseSVG(document.source());
  EXPECT_THAT(StylesheetBytes(document), Eq(StylesheetBytes(parsed)));
}

TEST(SVGInsertedXmlElement, RefusesTheSameStylesAsASourceEdit) {
  std::string tooLong;
  for (int i = 0; i < 10; ++i) {
    tooLong += "#last { fill: red }";
  }
  const std::string rule(kGreenRule);
  const std::pair<std::string, std::string_view> cases[] = {
      {"<style>" + tooLong + "</style>", "Stylesheet exceeds the document parsed-payload budget"},
      {"<style>" + rule + "<g/></style>", "Unexpected <style> element contents"},
      {"<style media='print' class='" + std::string(80 * 1024, 'x') + "'>" + rule + "</style>",
       "Attributes exceed the document parsed-payload budget"},
  };
  parser::SVGParser::Options options;
  options.maximumParsedPayloadSize = 64 * 1024;
  for (const auto& [markup, reason] : cases) {
    SCOPED_TRACE(reason);
    ParseWarningSink sink = ParseWarningSink::Disabled();

    SVGDocument edited = parser::SVGParser::ParseSVG(Source("<path/>"), sink, options).result();
    const std::size_t offset = edited.source().find("</g>");
    const xml::ApplySourceEditResult result = edited.applySourceEdit(xml::XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset)},
        .replacement = markup,
        .sourceVersion = edited.sourceVersion(),
    });
    ASSERT_TRUE(result.applied);
    ASSERT_THAT(result.diagnostic, Ne(std::nullopt));
    EXPECT_THAT(std::string(result.diagnostic->reason), testing::HasSubstr(reason));

    SVGDocument document = parser::SVGParser::ParseSVG(Source("<path/>"), sink, options).result();
    xml::XMLDocument contentDocument =
        xml::XMLParser::Parse(markup, xml::XMLParser::Options::ParseAll()).result();
    xml::XMLDocument xmlDocument = document.xmlDocument();
    XmlNode(document.querySelector("#to").value())
        .appendChild(CopyNode(xmlDocument, contentDocument.root().firstChild().value()));
    EXPECT_THAT(RuleCount(document.querySelector("style").value()), Eq(0u));
    EXPECT_THAT(StylesheetBytes(document), Eq(0u));
    EXPECT_THAT(FillOfLast(document), IsColor(css::RGBA(0, 0, 0, 255)));
  }
}

TEST(SVGInsertedXmlElement, ElementsBelowTheDepthLimitAreNotBuilt) {
  parser::SVGParser::Options options;
  options.maximumTreeDepth = 10;
  ParseWarningSink sink = ParseWarningSink::Disabled();
  SVGDocument document = parser::SVGParser::ParseSVG(Source(""), sink, options).result();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode outermost = xml::XMLNode::CreateElementNode(xmlDocument, "a");
  xml::XMLNode innermost = outermost;
  for (int i = 0; i < 100; ++i) {
    xml::XMLNode child = xml::XMLNode::CreateElementNode(xmlDocument, "a");
    innermost.appendChild(child);
    innermost = child;
  }
  XmlNode(document.querySelector("#to").value()).appendChild(outermost);

  // The <svg> and #to use two of the ten levels.
  EXPECT_THAT(document.querySelectorAll("a").size(), Eq(8u));
  (void)Render(document);
}

TEST(SVGInsertedXmlElement, ReplaceChildWithARelatedNode) {
  for (const char* id : {"descendant", "sibling"}) {
    SCOPED_TRACE(id);
    SVGDocument document =
        ParseSVG(Source(R"(<g id="old"><g><rect id="descendant"/></g></g><circle id="sibling"/>)"));
    xml::XMLNode to = XmlNode(document.querySelector("#to").value());
    const std::string selector = std::string("#") + id;
    to.replaceChild(XmlNode(document.querySelector(selector).value()),
                    XmlNode(document.querySelector("#old").value()));
    (void)Render(document);
    EXPECT_THAT(document.querySelector("#old"), Eq(std::nullopt));
    EXPECT_THAT(document.querySelector("#to > :first-child"),
                Optional(Eq(document.querySelector(selector).value())));
  }
}

TEST(SVGInsertedXmlElement, InsertedIntoParsedText) {
  constexpr std::string_view kText = R"(<text id="t" y="40" font-size="20">One</text>)";
  SVGDocument document = ParseSVG(Source(kText));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode span = xml::XMLNode::CreateElementNode(xmlDocument, "tspan");
  span.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, "two"));
  XmlNode(document.querySelector("#t").value()).appendChild(span);

  SVGDocument parsed =
      ParseSVG(Source(R"(<text id="t" y="40" font-size="20">One<tspan>two</tspan></text>)"));
  EXPECT_THAT(Describe(document.svgElement()),
              testing::ElementsAreArray(Describe(parsed.svgElement())));
  CompareBitmapToBitmap(Render(document), Render(parsed), "inserted_xml_tspan",
                        PixelmatchIdentityParams());
}

TEST(SVGInsertedXmlElement, EditsChangeTheTreeUntilTheElementIsInTheSource) {
  SVGDocument document = InsertedDocument(
      R"(<g id="g"><rect id="a" fill="red" width="9" height="9"/><text>a</text></g>)");
  const std::string source(document.source());
  SVGElement group = document.querySelector("#g").value();
  SVGElement rect = document.querySelector("#a").value();

  rect.setAttribute("fill", "blue");
  rect.removeAttribute("height");
  group.appendChild(SVGLineElement::Create(document));
  group.insertBefore(SVGCircleElement::Create(document), rect);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_THAT(rect.getComputedStyle().fill.get(),
              Optional(Eq(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))))));
  EXPECT_THAT(rect.getAttribute("height"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelectorAll("#g > *").size(), Eq(4u));
  EXPECT_THAT(document.source(), Eq(source));

  document.svgElement().appendChild(group);
  EXPECT_THAT(std::string(document.source()),
              testing::HasSubstr(R"(<g id="g"><circle/><rect fill="blue" id="a" width="9"/>)"
                                 R"(<text>a</text><line/></g>)"));
  SVGDocument reparsed = ParseSVG(document.source());
  EXPECT_THAT(Describe(document.svgElement()),
              testing::ElementsAreArray(Describe(reparsed.svgElement())));

  rect.setAttribute("fill", "lime");
  EXPECT_THAT(std::string(document.source()), testing::HasSubstr(R"(fill="lime")"));
}

/// Contents of `#g` in the source. They must not have another `<g>`.
std::string GroupSource(const SVGDocument& document) {
  const std::string source(document.source());
  constexpr std::string_view kStart = R"(<g id="g">)";
  const std::size_t start = source.find(kStart);
  return start == std::string::npos
             ? "not in the source"
             : source.substr(start + kStart.size(),
                             source.find("</g>", start) - start - kStart.size());
}

/// Every element with text that is inserted through the XML API writes the text once, also after
/// the element is removed and inserted again.
TEST(SVGInsertedXmlElement, TextIsWrittenWhenTheElementGoesIntoTheSource) {
  constexpr std::string_view kContent =
      "<title>name</title><style>rect{fill:red}</style>"
      R"(<text id="t">One<tspan id="s">two</tspan>three</text>)";
  SVGDocument document = InsertedDocument(R"(<g id="g">)" + std::string(kContent) + "</g>");
  SVGElement group = document.querySelector("#g").value();
  document.svgElement().appendChild(group);
  EXPECT_THAT(GroupSource(document), Eq(kContent));

  group.remove();
  document.querySelector("#to")->appendChild(group);
  EXPECT_THAT(GroupSource(document), Eq(kContent));
  SVGDocument parsed = ParseSVG(document.source());
  EXPECT_THAT(Describe(document.svgElement()),
              testing::ElementsAreArray(Describe(parsed.svgElement())));
}

/// Text that is changed or created through the DOM is written instead of the inserted text.
TEST(SVGInsertedXmlElement, TextSetThroughTheDomIsWrittenIntoTheSource) {
  SVGDocument document = InsertedDocument(
      R"(<g id="g"><text id="t">old</text><text id="u">One<tspan id="s">two</tspan></text></g>)");
  const std::string source(document.source());
  SVGElement group = document.querySelector("#g").value();
  document.querySelector("#t")->cast<SVGTextElement>().setTextContent("new");
  document.querySelector("#s")->cast<SVGTSpanElement>().setTextContent("2");
  SVGTextElement created = SVGTextElement::Create(document);
  created.appendText("created");
  group.appendChild(created);
  EXPECT_THAT(document.source(), Eq(source));

  document.svgElement().appendChild(group);

  EXPECT_THAT(GroupSource(document),
              Eq(R"(<text id="t">new</text><text id="u">One<tspan id="s">2</tspan></text>)"
                 "<text>created</text>"));
}

TEST(SVGInsertedXmlElement, CanBeRemoved) {
  SVGDocument document = InsertedDocument(R"(<g id="g"><rect id="a"/></g><rect id="b"/>)");
  const std::string source(document.source());
  document.querySelector("#a")->remove();
  const SVGElement removed[] = {document.querySelector("#g").value(),
                                document.querySelector("#b").value()};
  document.removeElements(removed);
  EXPECT_THAT(document.querySelectorAll("#to > *").size(), Eq(0u));
  EXPECT_THAT(document.source(), Eq(source));
}

TEST(SVGInsertedXmlElement, TakesAnElementOutOfTheSource) {
  SVGDocument document = InsertedDocument(R"(<g id="g"/>)");
  SVGElement group = document.querySelector("#g").value();
  const SVGElement last = document.querySelector("#last").value();
  group.appendChild(last);
  EXPECT_THAT(last.parentElement(), Optional(Eq(group)));
  EXPECT_THAT(std::string(document.source()), testing::Not(testing::HasSubstr("last")));

  document.svgElement().appendChild(group);
  EXPECT_THAT(std::string(document.source()),
              testing::HasSubstr(R"(<g id="g"><rect height="4" id="last" width="4" y="50"/></g>)"));
}

/// Parsed text that is moved out of the source is written again with the element that it moved to.
TEST(SVGInsertedXmlElement, TakesTextOutOfTheSource) {
  SVGDocument document = ParseSVG(Source(R"(<text id="t">a<tspan id="s">b</tspan>c</text>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode node = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  node.setAttribute("id", "g");
  XmlNode(document.svgElement()).appendChild(node);
  SVGElement group = document.querySelector("#g").value();

  group.appendChild(document.querySelector("#t").value());
  EXPECT_THAT(std::string(document.source()), testing::Not(testing::HasSubstr("text")));

  document.svgElement().appendChild(group);
  EXPECT_THAT(GroupSource(document), Eq(R"(<text id="t">a<tspan id="s">b</tspan>c</text>)"));
  SVGDocument parsed = ParseSVG(document.source());
  EXPECT_THAT(Describe(document.svgElement()),
              testing::ElementsAreArray(Describe(parsed.svgElement())));
}

/// An insertion that is refused. It uses the elements of \ref SVGRefusedInsertionTest.
struct RefusedInsertion {
  const char* name;
  std::function<void(SVGDocument&)> insert;

  friend std::ostream& operator<<(std::ostream& os, const RefusedInsertion& insertion) {
    return os << insertion.name;
  }
};

SVGElement Find(SVGDocument& document, std::string_view selector) {
  return document.querySelector(selector).value();
}

/// Set the limits for changes of the source.
void SetSourceEditLimits(SVGDocument& document, std::uint64_t nodes, int depth,
                         std::uint64_t attributes) {
  auto& context = document.registry().ctx().get<xml::components::XMLDocumentContext>();
  context.maximumSourceEditTreeNodes = nodes;
  context.maximumSourceEditTreeDepth = depth;
  context.maximumSourceEditTotalAttributes = attributes;
}

/// The parameter tells whether the content of `#to` is in the source, or only in the tree.
class SVGRefusedInsertionTest : public testing::TestWithParam<std::tuple<bool, RefusedInsertion>> {
};

TEST_P(SVGRefusedInsertionTest, ChangesNothing) {
  const auto& [inSource, insertion] = GetParam();
  constexpr std::string_view kContent =
      R"(<text id="text" x="4" y="40" font-size="20">a<tspan id="span" fill="red">b</tspan>c)"
      R"(</text>)"
      R"(<g id="group"><rect id="child" width="4" height="4"/></g>)";
  SVGDocument document = inSource ? ParseSVG(Source(kContent)) : InsertedDocument(kContent);
  const RendererBitmap bitmap = Render(document);
  const std::vector<std::string> elements = Describe(document.svgElement());
  const std::string source(document.source());

  insertion.insert(document);

  EXPECT_THAT(document.source(), Eq(source));
  EXPECT_THAT(Describe(document.svgElement()), testing::ElementsAreArray(elements));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, testing::IsEmpty());
  CompareBitmapToBitmap(Render(document), bitmap, "inserted_xml_refused",
                        PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    All, SVGRefusedInsertionTest,
    testing::Combine(
        testing::Bool(),
        testing::Values(
            RefusedInsertion{"AppendAtTheNodeLimit",
                             [](SVGDocument& document) {
                               SetSourceEditLimits(document, 1, 100, 100);
                               document.svgElement().appendChild(Find(document, "#span"));
                             }},
            RefusedInsertion{"AppendAtTheDepthLimit",
                             [](SVGDocument& document) {
                               SetSourceEditLimits(document, 100, 1, 100);
                               document.svgElement().appendChild(Find(document, "#span"));
                             }},
            RefusedInsertion{"AppendAtTheAttributeLimit",
                             [](SVGDocument& document) {
                               SetSourceEditLimits(document, 100, 100, 1);
                               document.svgElement().appendChild(Find(document, "#span"));
                             }},
            RefusedInsertion{"AppendALastChildAtTheAttributeLimit",
                             [](SVGDocument& document) {
                               SetSourceEditLimits(document, 100, 100, 1);
                               document.svgElement().appendChild(Find(document, "#child"));
                             }},
            RefusedInsertion{"InsertBeforeAtTheNodeLimit",
                             [](SVGDocument& document) {
                               SetSourceEditLimits(document, 1, 100, 100);
                               document.svgElement().insertBefore(Find(document, "#span"),
                                                                  Find(document, "#last"));
                             }},
            RefusedInsertion{"ReplaceChildAtTheNodeLimit",
                             [](SVGDocument& document) {
                               SetSourceEditLimits(document, 1, 100, 100);
                               document.svgElement().replaceChild(Find(document, "#span"),
                                                                  Find(document, "#last"));
                             }},
            RefusedInsertion{"InsertBeforeAChildOfAnotherParent",
                             [](SVGDocument& document) {
                               document.svgElement().insertBefore(Find(document, "#span"),
                                                                  Find(document, "#child"));
                             }},
            RefusedInsertion{"ReplaceAChildOfAnotherParent",
                             [](SVGDocument& document) {
                               document.svgElement().replaceChild(Find(document, "#span"),
                                                                  Find(document, "#child"));
                             }},
            RefusedInsertion{"InsertIntoGroupBeforeAChildOfAnotherParent",
                             [](SVGDocument& document) {
                               Find(document, "#group")
                                   .insertBefore(Find(document, "#span"), Find(document, "#last"));
                             }},
            RefusedInsertion{"InsertSourceElementIntoGroupBeforeAChildOfAnotherParent",
                             [](SVGDocument& document) {
                               Find(document, "#group")
                                   .insertBefore(Find(document, "#last"), Find(document, "#text"));
                             }},
            RefusedInsertion{"ReplaceInGroupAChildOfAnotherParent",
                             [](SVGDocument& document) {
                               Find(document, "#group")
                                   .replaceChild(Find(document, "#last"), Find(document, "#text"));
                             }},
            RefusedInsertion{"AppendToADescendant",
                             [](SVGDocument& document) {
                               Find(document, "#span").appendChild(Find(document, "#text"));
                             }},
            RefusedInsertion{"InsertBeforeInADescendant",
                             [](SVGDocument& document) {
                               Find(document, "#group")
                                   .insertBefore(Find(document, "#to"), Find(document, "#child"));
                             }},
            RefusedInsertion{"ReplaceChildOfADescendant",
                             [](SVGDocument& document) {
                               Find(document, "#group")
                                   .replaceChild(Find(document, "#to"), Find(document, "#child"));
                             }})),
    [](const testing::TestParamInfo<SVGRefusedInsertionTest::ParamType>& info) {
      return std::string(std::get<1>(info.param).name) +
             (std::get<0>(info.param) ? "InSource" : "InTree");
    });

/// Where an element is before it is inserted into another document.
enum class ForeignElement { InSource, InTree, Removed, New };

/// The parameters are whether the parent is in the source, and where the inserted element is.
class SVGForeignInsertionTest : public testing::TestWithParam<std::tuple<bool, ForeignElement>> {};

TEST_P(SVGForeignInsertionTest, ChangesNeitherDocument) {
  const auto& [parentInSource, place] = GetParam();
  constexpr std::string_view kContent = R"(<g id="g"><rect id="a"/><circle id="b"/></g>)";
  SVGDocument document = parentInSource ? ParseSVG(Source(kContent)) : InsertedDocument(kContent);
  SVGDocument other =
      place == ForeignElement::InTree ? InsertedDocument(kContent) : ParseSVG(Source(kContent));
  SVGElement element =
      place == ForeignElement::New ? SVGElement(SVGLineElement::Create(other)) : Find(other, "#a");
  if (place == ForeignElement::Removed) {
    element.remove();
  }
  const std::optional<SVGElement> elementParent = element.parentElement();
  const std::vector<std::string> elements = Describe(document.svgElement());
  const std::vector<std::string> otherElements = Describe(other.svgElement());
  const std::string source(document.source());
  const std::string otherSource(other.source());

  SVGElement parent = Find(document, "#g");
  parent.appendChild(element);
  parent.insertBefore(element, Find(document, "#b"));
  parent.replaceChild(element, Find(document, "#b"));

  EXPECT_THAT(element.parentElement(), Eq(elementParent));
  EXPECT_THAT(Describe(document.svgElement()), testing::ElementsAreArray(elements));
  EXPECT_THAT(Describe(other.svgElement()), testing::ElementsAreArray(otherElements));
  EXPECT_THAT(document.source(), Eq(source));
  EXPECT_THAT(other.source(), Eq(otherSource));
}

std::string ForeignInsertionName(
    const testing::TestParamInfo<SVGForeignInsertionTest::ParamType>& info) {
  constexpr const char* kPlaces[] = {"ElementInSource", "ElementInTree", "RemovedElement",
                                     "NewElement"};
  return std::string(kPlaces[static_cast<int>(std::get<1>(info.param))]) +
         (std::get<0>(info.param) ? "IntoSource" : "IntoTree");
}

INSTANTIATE_TEST_SUITE_P(All, SVGForeignInsertionTest,
                         testing::Combine(testing::Bool(), testing::Values(ForeignElement::InSource,
                                                                           ForeignElement::InTree,
                                                                           ForeignElement::Removed,
                                                                           ForeignElement::New)),
                         ForeignInsertionName);

TEST(SVGInsertedXmlElement, RefusesAReferenceOfAnotherDocument) {
  constexpr std::string_view kContent = R"(<g id="g"><rect id="a"/></g><circle id="b"/>)";
  SVGDocument document = InsertedDocument(kContent);
  SVGDocument other = InsertedDocument(kContent);
  const std::vector<std::string> elements = Describe(document.svgElement());
  const std::vector<std::string> otherElements = Describe(other.svgElement());
  const std::string source(document.source());

  document.svgElement().insertBefore(Find(document, "#b"), Find(other, "#last"));
  Find(document, "#g").insertBefore(Find(document, "#b"), Find(other, "#a"));
  Find(document, "#g").replaceChild(Find(document, "#b"), Find(other, "#a"));

  EXPECT_THAT(Describe(document.svgElement()), testing::ElementsAreArray(elements));
  EXPECT_THAT(Describe(other.svgElement()), testing::ElementsAreArray(otherElements));
  EXPECT_THAT(document.source(), Eq(source));
}

TEST(SVGInsertedXmlElement, RefusedMoveOutOfARemovedElement) {
  SVGDocument document = InsertedDocument(
      R"(<g id="parent"><g id="g"><text id="text" x="4" y="40">a<tspan id="span">b</tspan>c</text>)"
      R"(</g></g>)");
  const RendererBitmap bitmap = Render(document);
  SVGElement group = Find(document, "#g");
  const SVGElement text = Find(document, "#text");
  const SVGElement span = Find(document, "#span");
  group.remove();

  SetSourceEditLimits(document, 1, 100, 100);
  document.svgElement().appendChild(span);
  EXPECT_THAT(span.parentElement(), Optional(Eq(text)));
  EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, testing::SizeIs(1));

  Find(document, "#parent").appendChild(group);
  CompareBitmapToBitmap(Render(document), bitmap, "inserted_xml_refused_removed",
                        PixelmatchIdentityParams());
}

TEST(SVGInsertedXmlElement, CanBeMovedAfterARefusedMove) {
  SVGDocument document = InsertedDocument(R"(<g id="g"><rect id="a"/><circle/></g>)");
  const SVGElement rect = Find(document, "#a");
  SetSourceEditLimits(document, 1, 100, 100);
  document.svgElement().appendChild(rect);
  EXPECT_THAT(rect.parentElement(), Optional(Eq(Find(document, "#g"))));

  SetSourceEditLimits(document, 100, 100, 100);
  document.svgElement().appendChild(rect);
  EXPECT_THAT(rect.parentElement(), Optional(Eq(document.svgElement())));
  EXPECT_THAT(ChildTypes(Find(document, "#g")), ElementsAre(ElementType::Circle));
  EXPECT_THAT(std::string(document.source()), testing::HasSubstr(R"(<rect id="a"/>)"));
}

TEST(SVGInsertedXmlElement, RefusedInsertionLeavesANewElementWithoutParent) {
  SVGDocument document = InsertedDocument(R"(<g id="g"><rect id="a"/></g>)");
  const std::string source(document.source());
  const SVGElement line = SVGLineElement::Create(document);

  Find(document, "#g").insertBefore(line, Find(document, "#last"));
  EXPECT_THAT(line.parentElement(), Eq(std::nullopt));
  SetSourceEditLimits(document, 1, 100, 100);
  document.svgElement().appendChild(line);
  EXPECT_THAT(line.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(document.source(), Eq(source));
}

/// A document whose parsed `<text>` was moved into a `<g>` that is only in the tree. Moving `#s` to
/// the root was refused.
SVGDocument DocumentAfterARefusedMove() {
  SVGDocument document = ParseSVG(Source(R"(<text id="t">a<tspan id="s">b</tspan>c</text>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode node = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  node.setAttribute("id", "g");
  XmlNode(document.svgElement()).appendChild(node);
  Find(document, "#g").appendChild(Find(document, "#t"));

  // At this limit the insertion is refused after the text was written into the tree.
  SetSourceEditLimits(document, 100, 100, 1);
  document.svgElement().appendChild(Find(document, "#s"));
  EXPECT_THAT(Find(document, "#s").parentElement(), Optional(Eq(Find(document, "#t"))));
  const std::optional<xml::XMLNode> child = XmlNode(Find(document, "#s")).firstChild();
  EXPECT_THAT(child, Optional(testing::_));
  EXPECT_THAT(child ? child->value() : std::nullopt, Optional(Eq("b")));
  SetSourceEditLimits(document, 100, 100, 100);
  return document;
}

TEST(SVGInsertedXmlElement, RefusedMoveKeepsThePlaceInTheText) {
  SVGDocument document = DocumentAfterARefusedMove();
  document.svgElement().appendChild(Find(document, "#g"));
  EXPECT_THAT(GroupSource(document), Eq(R"(<text id="t">a<tspan id="s">b</tspan>c</text>)"));
}

TEST(SVGInsertedXmlElement, TextSetAfterARefusedMoveIsWritten) {
  SVGDocument document = DocumentAfterARefusedMove();
  Find(document, "#s").cast<SVGTSpanElement>().setTextContent("B");
  document.svgElement().appendChild(Find(document, "#g"));
  EXPECT_THAT(GroupSource(document), Eq(R"(<text id="t">a<tspan id="s">B</tspan>c</text>)"));
}

TEST(SVGInsertedXmlElement, SecondAttemptAfterARefusedMoveWritesTheTextOnce) {
  SVGDocument document = DocumentAfterARefusedMove();
  document.svgElement().appendChild(Find(document, "#s"));
  EXPECT_THAT(std::string(document.source()),
              testing::HasSubstr(R"(height="4"/><tspan id="s">b</tspan></svg>)"));

  document.svgElement().appendChild(Find(document, "#g"));
  EXPECT_THAT(GroupSource(document), Eq(R"(<text id="t">ac</text>)"));
}

/// A source edit changes the stored text of a parsed element, also if the element was moved
/// directly.
TEST(SVGInsertedXmlElement, SourceEditAfterARefusedInsertionIsWritten) {
  SVGDocument document = ParseSVG(Source(R"(<text id="t">old</text>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode node = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  node.setAttribute("id", "g");
  XmlNode(document.svgElement()).appendChild(node);
  node.appendChild(XmlNode(Find(document, "#t")));
  SetSourceEditLimits(document, 100, 100, 1);
  document.svgElement().appendChild(Find(document, "#g"));
  SetSourceEditLimits(document, 100, 100, 100);
  ASSERT_THAT(GroupSource(document), Eq("not in the source"));

  const std::size_t start = document.source().find("old");
  const xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + 3)},
      .replacement = "new",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  document.svgElement().appendChild(Find(document, "#g"));

  EXPECT_THAT(GroupSource(document), Eq(R"(<text id="t">new</text>)"));
}

TEST(SVGInsertedXmlElement, TextAppendedAfterARefusedInsertionIsWritten) {
  SVGDocument document = ParseSVG(Source(R"(<text id="t">a</text>)"));
  SVGElement text = Find(document, "#t");
  text.remove();
  SetSourceEditLimits(document, 100, 100, 1);
  document.svgElement().appendChild(text);
  EXPECT_THAT(text.parentElement(), Eq(std::nullopt));
  SetSourceEditLimits(document, 100, 100, 100);

  text.cast<SVGTextElement>().appendText("b");
  document.svgElement().appendChild(text);

  EXPECT_THAT(std::string(document.source()), testing::HasSubstr(R"(<text id="t">ab</text>)"));
}

/// Content with text for \ref SVGRefusedTextInsertionTest. All views refer to string literals.
struct RefusedTextCase {
  std::string_view name;
  std::string_view content;  ///< Content of `#e` in the source.
  std::string_view written;  ///< Content that the accepted insertion writes.
  /// Changes `#e` in the XML tree before the insertion, if not null.
  void (*changeTree)(xml::XMLDocument& document, xml::XMLNode element) = nullptr;
  std::string_view tag = "text";  ///< Tag name of `#e`.

  friend void PrintTo(const RefusedTextCase& testCase, std::ostream* os) { *os << testCase.name; }
};

/// The parameters are whether the element is removed or in a `<g>` that is only in the tree,
/// whether the depth or the attribute limit refuses the insertion, and the content.
class SVGRefusedTextInsertionTest
    : public testing::TestWithParam<std::tuple<bool, bool, RefusedTextCase>> {};

TEST_P(SVGRefusedTextInsertionTest, ChangesNothing) {
  const auto& [removed, atDepthLimit, testCase] = GetParam();
  const std::string tag(testCase.tag);
  SVGDocument document = ParseSVG(Source("<" + tag + R"( id="e" y="40" font-size="20">)" +
                                         std::string(testCase.content) + "</" + tag + ">"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  SVGElement element = Find(document, "#e");
  if (removed) {
    element.remove();
  } else {
    xml::XMLNode node = xml::XMLNode::CreateElementNode(xmlDocument, "g");
    XmlNode(document.svgElement()).appendChild(node);
    document.querySelector("svg > g:last-child")->appendChild(element);
  }
  if (testCase.changeTree != nullptr) {
    testCase.changeTree(xmlDocument, XmlNode(element));
  }
  const std::string source(document.source());
  const auto serialize = [&] { return xml::WriteXmlNode(XmlNode(element)).value(); };
  const std::string tree = serialize();
  const std::optional<SVGElement> parent = element.parentElement();
  const RendererBitmap bitmap = Render(document);
  const auto countNodes = [&] {
    return document.registry().view<xml::components::XMLNodeTypeComponent>().size();
  };
  const std::size_t nodes = countNodes();

  for (const std::string_view attempt : {"first", "second"}) {
    SCOPED_TRACE(attempt);
    SetSourceEditLimits(document, 100, atDepthLimit ? 1 : 100, atDepthLimit ? 100 : 1);
    document.svgElement().appendChild(element);
    EXPECT_THAT(document.source(), Eq(source));
    EXPECT_THAT(serialize(), Eq(tree));
    EXPECT_THAT(element.parentElement(), Eq(parent));
    EXPECT_THAT(countNodes(), Eq(nodes));
    CompareBitmapToBitmap(Render(document), bitmap, "inserted_xml_refused_text",
                          PixelmatchIdentityParams());
  }

  SetSourceEditLimits(document, 100, 100, 100);
  document.svgElement().appendChild(element);
  EXPECT_THAT(std::string(document.source()),
              testing::HasSubstr(">" + std::string(testCase.written) + "</" + tag + "></svg>"));
}

INSTANTIATE_TEST_SUITE_P(
    All, SVGRefusedTextInsertionTest,
    testing::Combine(
        testing::Bool(), testing::Bool(),
        testing::Values(
            RefusedTextCase{.name = "Nested",
                            .content = "a<tspan>b<tspan>c</tspan>d</tspan>e",
                            .written = "a<tspan>b<tspan>c</tspan>d</tspan>e"},
            RefusedTextCase{.name = "CData",
                            .content = "a<![CDATA[<b>]]><tspan>c</tspan>d",
                            .written = "a<![CDATA[<b>]]><tspan>c</tspan>d"},
            RefusedTextCase{.name = "Comments",
                            .content = "a<!--x-->b<tspan>c<!--y--></tspan>d",
                            .written = "a<!--x-->b<tspan>c<!--y--></tspan>d"},
            RefusedTextCase{.name = "TextInTheTree",
                            .content = "a<tspan>b</tspan>c",
                            .written = "a<tspan>b</tspan>ctree",
                            .changeTree =
                                [](xml::XMLDocument& document, xml::XMLNode element) {
                                  element.appendChild(
                                      xml::XMLNode::CreateDataNode(document, "tree"));
                                }},
            RefusedTextCase{.name = "CDataInTheTree",
                            .content = "a<tspan>b</tspan>c",
                            .written = "a<tspan>b</tspan>c<![CDATA[<tree>]]>",
                            .changeTree =
                                [](xml::XMLDocument& document, xml::XMLNode element) {
                                  element.appendChild(
                                      xml::XMLNode::CreateCDataNode(document, "<tree>"));
                                }},
            RefusedTextCase{
                .name = "CommentsInTheTree",
                .content = "a<tspan>b</tspan>c",
                .written = "<!--x-->a<tspan>b</tspan>c<!--y-->",
                .changeTree =
                    [](xml::XMLDocument& document, xml::XMLNode element) {
                      element.insertBefore(xml::XMLNode::CreateCommentNode(document, "x"),
                                           element.firstChild());
                      element.appendChild(xml::XMLNode::CreateCommentNode(document, "y"));
                    }},
            RefusedTextCase{.name = "Style",
                            .content = "#last{fill:red}",
                            .written = "#last{fill:red}",
                            .tag = "style"},
            RefusedTextCase{
                .name = "Title", .content = "name", .written = "name", .tag = "title"})),
    [](const testing::TestParamInfo<SVGRefusedTextInsertionTest::ParamType>& info) {
      return std::string(std::get<2>(info.param).name) +
             (std::get<0>(info.param) ? "Removed" : "InTree") +
             (std::get<1>(info.param) ? "AtTheDepthLimit" : "AtTheAttributeLimit");
    });

TEST(SVGInsertedXmlElement, InsertBeforeAnInsertedElement) {
  SVGDocument document = ParseSVG(Source(R"(<circle/>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  SVGElement to = document.querySelector("#to").value();
  XmlNode(to).insertBefore(xml::XMLNode::CreateElementNode(xmlDocument, "rect"),
                           XmlNode(document.querySelector("circle").value()));
  XmlNode(to).appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "path"));

  to.insertBefore(SVGLineElement::Create(document), to.firstChild());
  to.insertBefore(SVGEllipseElement::Create(document), to.lastChild());
  EXPECT_THAT(ChildTypes(to), ElementsAre(ElementType::Line, ElementType::Rect, ElementType::Circle,
                                          ElementType::Ellipse, ElementType::Path));
  EXPECT_THAT(std::string(document.source()),
              testing::HasSubstr(R"(<g id="to"><line/><circle/><ellipse/></g>)"));
}

TEST(SVGInsertedXmlElement, InvalidAttributeKeepsTheOrder) {
  SVGDocument document = ParseSVG(Source(R"(<circle/>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  SVGElement to = document.querySelector("#to").value();
  XmlNode(to).insertBefore(xml::XMLNode::CreateElementNode(xmlDocument, "path"),
                           XmlNode(document.querySelector("circle").value()));
  for (const std::string_view name : {"rect", "line"}) {
    xml::XMLNode node = xml::XMLNode::CreateElementNode(xmlDocument, name);
    node.setAttribute("fill", "no color");
    XmlNode(to).appendChild(node);
  }

  to.insertBefore(document.querySelector("rect").value(), document.querySelector("path"));
  EXPECT_THAT(ChildTypes(to), ElementsAre(ElementType::Rect, ElementType::Path, ElementType::Circle,
                                          ElementType::Line));

  to.replaceChild(document.querySelector("line").value(), document.querySelector("circle").value());
  EXPECT_THAT(ChildTypes(to), ElementsAre(ElementType::Rect, ElementType::Path, ElementType::Line));
}

TEST(SVGInsertedXmlElement, InsertionWithoutEffect) {
  SVGDocument document = ParseSVG(Source(R"(<rect id="r"/><circle id="c"/>)"));
  const std::string source(document.source());
  SVGElement to = document.querySelector("#to").value();
  const SVGElement rect = document.querySelector("#r").value();

  to.insertBefore(rect, rect);
  to.replaceChild(rect, rect);
  EXPECT_THAT(document.source(), Eq(source));

  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "wrapper");
  XmlNode(document.svgElement()).appendChild(wrapper);
  wrapper.appendChild(XmlNode(to));
  for (const SVGElement& ancestor : {to, document.querySelector("wrapper").value()}) {
    to.replaceChild(ancestor, rect);
    EXPECT_THAT(document.insertElement(to, ancestor).diagnostic, Ne(std::nullopt));
  }
  EXPECT_THAT(ChildTypes(to), ElementsAre(ElementType::Rect, ElementType::Circle));
  EXPECT_THAT(document.source(), Eq(source));

  to.remove();
  to.insertBefore(rect, rect);
  to.replaceChild(rect, rect);
  EXPECT_THAT(ChildTypes(to), ElementsAre(ElementType::Rect, ElementType::Circle));
}

TEST(SVGInsertedXmlElement, SourceEditsKeepItUntilTheyReadItsParentAgain) {
  SVGDocument document = ParseSVG(Source(R"(<path/>)"));
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode rect = xml::XMLNode::CreateElementNode(xmlDocument, "rect");
  rect.setAttribute("id", "a");
  XmlNode(document.querySelector("#to").value()).appendChild(rect);
  const auto insertInSource = [&](std::string_view before, std::string_view text) {
    const std::size_t offset = document.source().find(before);
    return document
        .applySourceEdit(xml::XMLEditIntent{
            .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset)},
            .replacement = text,
            .sourceVersion = document.sourceVersion(),
        })
        .applied;
  };
  document.querySelector("#last")->setAttribute("width", "8");
  EXPECT_TRUE(insertInSource(R"( width="8")", R"( x="3")"));
  EXPECT_THAT(document.querySelector("#a"), Ne(std::nullopt));

  EXPECT_TRUE(insertInSource("</g>", "<circle/>"));
  EXPECT_THAT(document.querySelector("#to > circle"), Ne(std::nullopt));
  EXPECT_THAT(document.querySelector("#a"), Eq(std::nullopt));
}

/// Remove \p text from the source, through the XML document instead of the SVG document.
bool RemoveThroughXml(SVGDocument& document, std::string_view text) {
  const std::size_t start = document.source().find(text);
  return document.xmlDocument()
      .applySourceEdit(xml::XMLEditIntent{
          .range = {FileOffset::Offset(start), FileOffset::Offset(start + text.size())},
          .replacement = "",
          .sourceVersion = document.sourceVersion(),
      })
      .applied;
}

/// Append `<rect id="a" width="9"/>` to `#to`, in the tree only.
xml::XMLNode AppendRect(SVGDocument& document) {
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode rect = xml::XMLNode::CreateElementNode(xmlDocument, "rect");
  rect.setAttribute("id", "a");
  rect.setAttribute("width", "9");
  XmlNode(document.querySelector("#to").value()).appendChild(rect);
  return rect;
}

// The first edit reads the contents of #to again, which removes the element that is not there. No
// SVGElement holds it then.
TEST(SVGInsertedXmlElement, InsertedAgainAfterASourceEditRemovedIt) {
  SVGDocument document = ParseSVG(Source("<path/>"));
  const xml::XMLNode rect = AppendRect(document);
  EXPECT_TRUE(RemoveThroughXml(document, "<path/>"));
  ASSERT_THAT(document.querySelector("#a"), Eq(std::nullopt));

  const xml::ApplySourceEditResult result =
      document.xmlDocument().insertNode(XmlNode(document.querySelector("#to").value()), rect);

  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_THAT(document.querySelector("#to > #a"), Ne(std::nullopt));
  EXPECT_THAT(document.querySelector("#a")->cast<SVGRectElement>().width(), Eq(Lengthd(9)));
  EXPECT_THAT(std::string(document.source()),
              testing::HasSubstr(R"(<g id="to"><rect id="a" width="9"/></g>)"));
}

TEST(SVGInsertedXmlElement, IsFreedAfterItIsRemovedOrReplacedInsideAReadAccess) {
  SVGDocument document = ParseSVG(Source("<path/><circle/>"));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);

  document.withReadAccess([&](DocumentReadAccess& access) {
    const Entity removed = AppendRect(document).entityHandle().entity();
    EXPECT_TRUE(RemoveThroughXml(document, "<path/>"));
    EXPECT_TRUE(access.registry().valid(removed));
    EXPECT_TRUE(RemoveThroughXml(document, "<circle/>"));
    EXPECT_FALSE(access.registry().valid(removed));

    const xml::XMLNode rect = AppendRect(document);
    const Entity replaced = rect.entityHandle().entity();
    xml::XMLDocument xmlDocument = document.xmlDocument();
    XmlNode(document.querySelector("#to").value())
        .replaceChild(xml::XMLNode::CreateElementNode(xmlDocument, "line"), rect);
    EXPECT_FALSE(access.registry().valid(replaced));
    EXPECT_THAT(document.handle()->detachedNodeState().detachedRoots, testing::IsEmpty());
    EXPECT_FALSE(document.handle()->currentThreadHasWriteAccess());
  });
  EXPECT_THAT(ChildTypes(document.querySelector("#to").value()), ElementsAre(ElementType::Line));
}

TEST(SVGInsertedXmlElement, DoesNotKeepTheDocumentAlive) {
  std::weak_ptr<DocumentState> state;
  {
    SVGDocument document = InsertedDocument(R"(<rect/>)");
    state = document.handle();
  }
  EXPECT_TRUE(state.expired());
}

TEST(SVGInsertedXmlElement, WorksWithConcurrentDom) {
  SVGDocument document = ParseSVG(Source(""));
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  document.withWriteAccess([&](DocumentWriteAccess&) {
    xml::XMLDocument xmlDocument = document.xmlDocument();
    XmlNode(document.querySelector("#to").value())
        .appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "circle"));
  });
  EXPECT_THAT(document.querySelectorAll("circle").size(), Eq(1u));
}

TEST(SVGInsertedXmlElement, RemovesTreeOnlyChildFromDetachedParentInParsedDocument) {
  SVGDocument document = ParseSVG(Source(""));
  SVGGElement detachedParent = SVGGElement::Create(document);
  SVGRectElement detachedChild = SVGRectElement::Create(document);
  ASSERT_TRUE(detachedParent.appendChild(detachedChild).has_value());

  const auto removeDetached = detachedParent.removeChild(detachedChild);
  ASSERT_TRUE(removeDetached.has_value());
  EXPECT_FALSE(detachedChild.parentElement().has_value());

  SVGElement inSourceParent = document.querySelector("#to").value();
  SVGRectElement inSourceChild = SVGRectElement::Create(document);
  ASSERT_TRUE(inSourceParent.appendChild(inSourceChild).has_value());

  const auto removeInSource = inSourceParent.removeChild(inSourceChild);
  ASSERT_TRUE(removeInSource.has_value());
  EXPECT_FALSE(inSourceChild.parentElement().has_value());
}

}  // namespace
}  // namespace donner::svg
