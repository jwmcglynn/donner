#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Path.h"
#include "donner/base/Vector2.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/style/SelectorContent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/core/TransformFunction.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/tests/ParserTestUtils.h"

using testing::Contains;
using testing::ElementsAre;
using testing::Eq;
using testing::HasSubstr;
using testing::Ne;
using testing::Not;
using testing::Optional;
using testing::Pair;

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;

/// Every element type, with attributes that make the parser store each kind of typed value. Add new
/// attributes here if they are stored in a component of their own.
constexpr std::string_view kAllElements = R"svg(
  <defs id="defs">
    <linearGradient id="linear" href="#radial" x1="1" y1="2" x2="3" y2="4"
        gradientUnits="userSpaceOnUse" gradientTransform="scale(2)" spreadMethod="reflect">
      <stop offset="0.25" stop-color="red" stop-opacity="0.5"/>
    </linearGradient>
    <radialGradient id="radial" cx="1" cy="2" r="3" fx="4" fy="5" fr="6"/>
    <pattern x="1" y="2" width="3" height="4" patternUnits="userSpaceOnUse" viewBox="0 0 1 2"
        preserveAspectRatio="none" patternTransform="scale(2)" href="#other"/>
    <clipPath clipPathUnits="objectBoundingBox"><path d="M 0 0 h 5 v 5 z" pathLength="9"/></clipPath>
    <mask x="1" y="2" width="3" height="4" maskUnits="userSpaceOnUse"/>
    <marker markerWidth="5" refX="1" refY="2" orient="auto" viewBox="0 0 1 1"
        markerUnits="userSpaceOnUse"/>
    <symbol id="symbol" viewBox="0 0 5 5" refX="1" refY="2" x="1" width="5"/>
    <filter x="1" y="2" width="3" height="4" filterUnits="userSpaceOnUse">
      <feBlend mode="multiply" in="SourceGraphic" in2="b" result="r"/>
      <feColorMatrix type="saturate" values="0.5"/>
      <feComponentTransfer>
        <feFuncR type="linear" slope="2"/><feFuncG type="gamma" exponent="2"/>
        <feFuncB type="table" tableValues="0 1"/><feFuncA type="identity"/>
      </feComponentTransfer>
      <feComposite operator="arithmetic" k1="1"/>
      <feConvolveMatrix order="3" kernelMatrix="1 0 0 0 1 0 0 0 1"/>
      <feDiffuseLighting surfaceScale="2"><feDistantLight azimuth="3"/></feDiffuseLighting>
      <feSpecularLighting specularExponent="2"><fePointLight x="1"/></feSpecularLighting>
      <feDiffuseLighting><feSpotLight x="1" limitingConeAngle="9"/></feDiffuseLighting>
      <feDisplacementMap scale="2"/><feDropShadow dx="3"/><feFlood flood-color="red"/>
      <feGaussianBlur stdDeviation="2 3"/><feImage href="#linear"/>
      <feMerge><feMergeNode in="a"/></feMerge><feMorphology radius="2"/>
      <feOffset dx="1" dy="2"/><feTile/><feTurbulence seed="4"/>
    </filter>
  </defs>
  <style type="text/css">rect { stroke: blue }</style>
  <title>A title</title><desc>A description</desc><metadata>Some data</metadata>
  <view viewBox="0 0 1 1" preserveAspectRatio="none"/>
  <g class="a b" style="opacity: 0.5" requiredExtensions="" systemLanguage="en">
    <a href="#defs"><circle cx="1" cy="2" r="3"/></a>
    <ellipse cx="1" cy="2" rx="3" ry="4" transform="translate(1)"/>
    <line x1="1" y1="2" x2="3" y2="4"/>
    <polygon points="0,0 1,1 2,0"/><polyline points="0,0 1,1"/>
    <rect x="1" y="2" width="3" height="4" rx="1"/>
    <image href="data:," x="1" width="2" preserveAspectRatio="none"/>
    <use href="#symbol" x="1" y="2" width="3"/>
    <foreignObject x="1" width="5"/>
    <svg x="1" width="5" viewBox="0 0 1 1"/>
    <switch><g/></switch>
  </g>
  <text x="1 2" dy="3" rotate="4" textLength="50" lengthAdjust="spacingAndGlyphs">One
    <tspan dx="1">two</tspan> three
    <textPath href="#p" startOffset="2" side="right">four</textPath>
  </text>
  <path id="p" d="M 0 0 h 5">
    <animate attributeName="d" values="M 0 0;M 1 1" dur="1s" begin="2s"/>
    <animateMotion dur="1s"><mpath href="#p"/></animateMotion>
    <animateTransform attributeName="transform" type="scale" from="1" to="2" dur="1s"/>
    <set attributeName="fill" to="red" begin="1s"/>
  </path>
  <unknown a="b"/>
)svg";

/// An element and its descendants, in document order.
std::vector<SVGElement> InclusiveDescendants(const SVGElement& root) {
  std::vector<SVGElement> result{root};
  for (auto child = root.firstChild(); child; child = child->nextSibling()) {
    for (SVGElement& descendant : InclusiveDescendants(*child)) {
      result.push_back(std::move(descendant));
    }
  }
  return result;
}

std::map<std::string, std::string> Attributes(const SVGElement& element) {
  std::map<std::string, std::string> result;
  for (const xml::XMLQualifiedNameRef& name : element.attributes()) {
    result.emplace(name.toString(), element.getAttribute(name).value().str());
  }
  return result;
}

/// Components that the XML layer uses, for example for the tree and the source position.
std::set<entt::id_type> XmlComponentIds() {
  xml::XMLDocument document = xml::XMLParser::Parse(R"(<a b="c">d<e/><![CDATA[f]]></a>)",
                                                    xml::XMLParser::Options::ParseAll())
                                  .result();
  const xml::XMLNode root = document.root().firstChild().value();
  root.firstChild()->removeForProjection();

  std::set<entt::id_type> result;
  for (const auto [id, storage] : document.registry().storage()) {
    result.insert(id);
  }
  return result;
}

/// SVG components on a parsed element that has not been used for anything else, except for the
/// stylesheet of the user agent. The names of the types are not available at runtime.
std::set<entt::id_type> SvgComponentIds(const SVGElement& element) {
  static const std::set<entt::id_type> xmlComponents = XmlComponentIds();
  std::set<entt::id_type> result;
  const EntityHandle handle = element.entityHandle();
  for (const auto [id, storage] : handle.registry()->storage()) {
    if (storage.contains(handle.entity()) && !xmlComponents.contains(id) &&
        id != entt::type_hash<components::DirtyFlagsComponent>::value()) {
      result.insert(id);
    }
  }
  if (element.type() == ElementType::SVG) {
    result.erase(entt::type_hash<components::StylesheetComponent>::value());
  }
  return result;
}

RendererBitmap Render(SVGDocument& document) {
  Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

TEST(SVGElementClone, DeepCopyHasTheStateOfEveryElementType) {
  auto document = instantiateSubtree(kAllElements, {}, Vector2i(64, 64));
  std::set<ElementType> seen;
  for (std::optional<SVGElement> child = document.svgElement().firstChild(); child;
       child = child->nextSibling()) {
    const std::vector<SVGElement> originals = InclusiveDescendants(*child);
    const std::vector<SVGElement> clones = InclusiveDescendants(child->cloneNode(true));
    ASSERT_THAT(clones.size(), Eq(originals.size()));
    EXPECT_THAT(SvgComponentIds(originals[0]),
                Contains(entt::type_hash<components::ElementTypeComponent>::value()));
    for (std::size_t i = 0; i < originals.size(); ++i) {
      SCOPED_TRACE(originals[i].tagName().toString());
      EXPECT_THAT(clones[i], Ne(originals[i]));
      EXPECT_THAT(clones[i].type(), Eq(originals[i].type()));
      EXPECT_THAT(clones[i].tagName(), Eq(originals[i].tagName()));
      EXPECT_THAT(Attributes(clones[i]), Eq(Attributes(originals[i])));
      // A new component that holds authored state must be added to the list that cloneNode copies.
      EXPECT_THAT(SvgComponentIds(clones[i]), Eq(SvgComponentIds(originals[i])));
      seen.insert(originals[i].type());
    }
  }

  [&]<typename... Types>(entt::type_list<Types...>) {
    ([&] { EXPECT_THAT(seen, Contains(Types::Type)) << Types::Tag; }(), ...);
  }(AllSVGElements{});
}

TEST(SVGElementClone, HasNoParentAndIsNotFoundUntilInserted) {
  auto document = instantiateSubtree(R"svg(<g id="a" class="c"><rect id="b"/></g>)svg");
  SVGElement original = document.querySelector("#a").value();
  SVGElement clone = original.cloneNode(true);

  EXPECT_THAT(clone.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(clone.nextSibling(), Eq(std::nullopt));
  EXPECT_THAT(clone.id(), Eq("a"));
  EXPECT_THAT(document.querySelector("#a"), Optional(Eq(original)));
  EXPECT_THAT(document.svgElement().querySelectorAll(".c"), ElementsAre(original));

  document.svgElement().insertBefore(clone, original);
  EXPECT_THAT(document.querySelector("#a"), Optional(Eq(clone)));
  EXPECT_THAT(document.svgElement().querySelectorAll(".c"), ElementsAre(clone, original));
}

TEST(SVGElementClone, ShallowCopyHasNoChildrenAndNoText) {
  auto document = instantiateSubtree(R"svg(
    <text id="text" x="5" textLength="7">One<tspan>two</tspan>three</text>
    <title id="title">A title</title>
    <style id="style">rect { opacity: 0.5 }</style>
    <g id="g">Not rendered</g>
  )svg");
  const SVGElement text = document.querySelector("#text")->cloneNode();
  EXPECT_THAT(text.firstChild(), Eq(std::nullopt));
  EXPECT_THAT(text.cast<SVGTextElement>().textContent(), Eq(""));
  EXPECT_THAT(text.cast<SVGTextElement>().textLength(), Optional(Eq(Lengthd(7))));
  EXPECT_THAT(text.cast<SVGTextElement>().xList(), ElementsAre(Lengthd(5)));

  EXPECT_THAT(document.querySelector("#title")->cloneNode().cast<SVGTitleElement>().textContent(),
              Eq(""));
  EXPECT_THAT(document.querySelector("#style")->cloneNode().cast<SVGStyleElement>().textContent(),
              Eq(""));
  EXPECT_TRUE(document.querySelector("#g")->cloneNode().matches(":empty"));
  EXPECT_FALSE(document.querySelector("#g")->cloneNode(true).matches(":empty"));
  EXPECT_THAT(document.querySelector("#text")->cast<SVGTextElement>().textContent(),
              Eq("Onetwothree"));
}

TEST(SVGElementClone, DeepCopyHasTheText) {
  auto document = instantiateSubtree(R"svg(
    <text id="text">One<tspan>two</tspan>three</text>
    <desc id="desc">A &lt; B</desc>
    <style id="style">rect { opacity: 0.5 }</style>
    <style id="other">rect { opacity: 0.5 }</style>
  )svg");
  // The text of a stylesheet stays when its type changes to another language.
  document.querySelector("#other")->cast<SVGStyleElement>().setType("text/plain");

  const SVGElement text = document.querySelector("#text")->cloneNode(true);
  EXPECT_THAT(text.cast<SVGTextElement>().textContent(), Eq("Onetwothree"));
  ASSERT_THAT(text.firstChild(), Ne(std::nullopt));
  EXPECT_THAT(text.firstChild()->cast<SVGTSpanElement>().textContent(), Eq("two"));
  EXPECT_THAT(document.querySelector("#desc")->cloneNode(true).cast<SVGDescElement>().textContent(),
              Eq("A < B"));
  for (const char* id : {"#style", "#other"}) {
    SCOPED_TRACE(id);
    const auto style = document.querySelector(id)->cast<SVGStyleElement>();
    auto clone = style.cloneNode(true).cast<SVGStyleElement>();
    EXPECT_THAT(clone.isCssType(), Eq(style.isCssType()));
    clone.setType("text/css");
    EXPECT_THAT(clone.textContent(), Eq("rect { opacity: 0.5 }"));
  }
}

// Most typed setters do not update the attribute, so the copy must not rely on the attributes.
TEST(SVGElementClone, CopiesValuesFromTypedSetters) {
  auto document = instantiateSubtree(R"svg(<rect id="rect" width="1" height="2"/>)svg");
  auto rect = document.querySelector("#rect")->cast<SVGRectElement>();
  rect.setWidth(Lengthd(7));
  rect.setRx(Lengthd(3));
  const auto rectClone = rect.cloneNode().cast<SVGRectElement>();
  EXPECT_THAT(rectClone.width(), Eq(Lengthd(7)));
  EXPECT_THAT(rectClone.height(), Eq(Lengthd(2)));
  EXPECT_THAT(rectClone.rx(), Optional(Eq(Lengthd(3))));
  EXPECT_THAT(rectClone.getAttribute("width"), Eq(rect.getAttribute("width")));
  EXPECT_THAT(rectClone.getAttribute("rx"), Eq(rect.getAttribute("rx")));
  document.svgElement().appendChild(rectClone);
  EXPECT_THAT(rectClone.width(), Eq(Lengthd(7)));
  EXPECT_THAT(rectClone.rx(), Optional(Eq(Lengthd(3))));

  auto path = SVGPathElement::Create(document);
  path.setSpline(PathBuilder().moveTo(Vector2d(0, 0)).lineTo(Vector2d(3, 4)).build());
  EXPECT_THAT(path.cloneNode().cast<SVGPathElement>().computedSpline(), Ne(std::nullopt));
}

TEST(SVGElementClone, CopiesTransformLists) {
  auto document = instantiateSubtree(R"svg(
    <rect id="rect" transform="translate(5,6) rotate(30 10 10)"/>
    <clipPath id="clip" transform="skewX(5)"/>
    <linearGradient id="gradient" gradientTransform="scale(2 3)"/>
    <pattern id="pattern" patternTransform="skewY(7)"/>)svg");
  auto rect = document.querySelector("#rect")->cast<SVGRectElement>();
  auto clone = rect.cloneNode().cast<SVGRectElement>();
  EXPECT_THAT(clone.transformList(), ElementsAre(TransformFunction::Translate({5, 6}),
                                                 TransformFunction::Rotate(30, {10, 10})));
  EXPECT_THAT(
      document.querySelector("#clip")->cloneNode().cast<SVGClipPathElement>().transformList(),
      ElementsAre(TransformFunction::SkewX(5)));
  EXPECT_THAT(document.querySelector("#gradient")
                  ->cloneNode()
                  .cast<SVGLinearGradientElement>()
                  .gradientTransformList(),
              ElementsAre(TransformFunction::Scale({2, 3})));
  EXPECT_THAT(document.querySelector("#pattern")
                  ->cloneNode()
                  .cast<SVGPatternElement>()
                  .patternTransformList(),
              ElementsAre(TransformFunction::SkewY(7)));

  // Changing the list of the copy does not change the original.
  ASSERT_TRUE(clone.setTransformList({TransformFunction::Rotate(45)}));
  EXPECT_THAT(clone.cloneNode().cast<SVGRectElement>().transformList(),
              ElementsAre(TransformFunction::Rotate(45)));
  EXPECT_THAT(rect.transformList(), ElementsAre(TransformFunction::Translate({5, 6}),
                                                TransformFunction::Rotate(30, {10, 10})));

  // A matrix from the typed setter serializes through setAttribute and matches in the copy too.
  const Transform2d matrix = Transform2d::Translate(3, 4);
  rect.setTransform(matrix);
  const auto cloned = rect.cloneNode().cast<SVGRectElement>();
  EXPECT_THAT(cloned.transformList(), ElementsAre(TransformFunction::Translate({3, 4})));
  EXPECT_THAT(cloned.transform(), Eq(matrix));
}

TEST(SVGElementClone, UseKeepsItsReference) {
  SVGDocument document;
  document.setCanvasSize(16, 16);
  auto defs = SVGDefsElement::Create(document);
  auto rect = SVGRectElement::Create(document);
  rect.setId("r");
  rect.setWidth(Lengthd(8));
  rect.setHeight(Lengthd(8));
  defs.appendChild(rect);
  document.svgElement().appendChild(defs);
  auto use = SVGUseElement::Create(document);
  use.setHref("#r");
  document.svgElement().appendChild(use);
  const RendererBitmap expected = Render(document);

  const auto clone = use.cloneNode().cast<SVGUseElement>();
  EXPECT_THAT(clone.href(), Eq("#r"));
  document.svgElement().replaceChild(clone, use);
  CompareBitmapToBitmap(Render(document), expected, "use_clone", PixelmatchIdentityParams());
}

TEST(SVGElementClone, IsIndependentOfTheOriginal) {
  auto document = instantiateSubtree(R"svg(<g id="g" class="a"><rect width="1"/></g>)svg");
  SVGElement original = document.querySelector("#g").value();
  SVGElement clone = original.cloneNode(true);
  EXPECT_THAT(clone.addClass("b"), Succeeds());
  clone.setAttribute("opacity", "0.5");
  clone.firstChild()->setAttribute("width", "9");
  EXPECT_THAT(original.getAttribute("class"), Optional(Eq("a")));
  EXPECT_THAT(original.getAttribute("opacity"), Eq(std::nullopt));
  EXPECT_THAT(original.firstChild()->cast<SVGRectElement>().width(), Eq(Lengthd(1)));

  original.firstChild()->remove();
  ASSERT_THAT(clone.firstChild(), Ne(std::nullopt));
  EXPECT_THAT(clone.firstChild()->cast<SVGRectElement>().width(), Eq(Lengthd(9)));
}

TEST(SVGElementClone, KeepsUnknownForeignAndPrefixedNames) {
  auto document = instantiateSubtree(R"svg(
    <g id="g" xmlns:s="http://www.w3.org/2000/svg" xmlns:f="http://example.test/">
      <unknown/><f:rect/><s:rect/>
    </g>)svg");
  const SVGElement clone = document.querySelector("#g")->cloneNode(true);
  std::vector<std::pair<std::string, ElementType>> children;
  for (auto child = clone.firstChild(); child; child = child->nextSibling()) {
    children.emplace_back(child->tagName().toString(), child->type());
  }
  EXPECT_THAT(children,
              ElementsAre(Pair("unknown", ElementType::Unknown),
                          Pair("f:rect", ElementType::Unknown), Pair("s:rect", ElementType::Rect)));
}

TEST(SVGElementClone, InsertsIntoAParsedDocument) {
  auto document = instantiateSubtree(
      R"svg(<g id="from"><rect x="1" fill="red"/><path d="M 0 0 h 2"/></g><g id="to"/>)svg");
  document.querySelector("#to")->appendChild(document.querySelector("#from")->cloneNode(true));
  EXPECT_THAT(document.querySelector("#to rect")->cast<SVGRectElement>().x(), Eq(Lengthd(1)));
  EXPECT_THAT(document.source(), HasSubstr(R"(<g id="to"><g id="from">)"));
  EXPECT_THAT(document.svgElement().querySelectorAll("path").size(), Eq(2u));
}

TEST(SVGElementClone, KeepsItsTextWhenInsertedIntoAParsedDocument) {
  auto document = instantiateSubtree(R"svg(
    <g id="from">
      <text>One<tspan>two</tspan>three</text>
      <title>A &lt; B</title>
      <style>rect { opacity: 0.5 }</style>
      <style class="other">rect { opacity: 0.25 }</style>
    </g>
    <g id="to"/>
  )svg");
  // An element keeps its text when its type changes to another language.
  document.querySelector(".other")->cast<SVGStyleElement>().setType("text/plain");
  document.querySelector("#to")->appendChild(document.querySelector("#from")->cloneNode(true));

  const std::string source(document.source());
  const std::string copy = source.substr(source.find(R"(<g id="to">)"));
  EXPECT_THAT(copy, HasSubstr("One<tspan>two</tspan>three"));
  EXPECT_THAT(copy, HasSubstr("A &lt; B"));
  EXPECT_THAT(copy, HasSubstr("rect { opacity: 0.5 }"));
  EXPECT_THAT(copy, HasSubstr("rect { opacity: 0.25 }"));
  EXPECT_THAT(document.querySelector("#to text")->cast<SVGTextElement>().textContent(),
              Eq("Onetwothree"));
  EXPECT_THAT(document.querySelector("#to tspan")->cast<SVGTSpanElement>().textContent(),
              Eq("two"));
  EXPECT_THAT(document.querySelector("#to title")->cast<SVGTitleElement>().textContent(),
              Eq("A < B"));
  EXPECT_THAT(document.querySelector("#to style")->cast<SVGStyleElement>().textContent(),
              Eq("rect { opacity: 0.5 }"));
}

/// Replace the only occurrence of \p before in the source of \p document, as an editor does.
void EditSource(SVGDocument& document, std::string_view before, std::string_view after) {
  const std::string source(document.source());
  const std::size_t start = source.find(before);
  ASSERT_THAT(start, Ne(std::string::npos));
  ASSERT_THAT(source.find(before, start + 1), Eq(std::string::npos));
  const xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + before.size())},
      .replacement = after,
      .sourceVersion = document.sourceVersion()});
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
}

/// Insert a deep copy of \p selector at the end of \p document and return its source.
std::string SourceOfInsertedClone(SVGDocument& document, std::string_view selector) {
  document.svgElement().appendChild(document.querySelector(selector)->cloneNode(true));
  const std::string source(document.source());
  const std::string openingTag = "<" + document.querySelector(selector)->tagName().toString();
  const std::size_t start = source.rfind(openingTag);
  return source.substr(start, source.rfind("</svg>") - start);
}

TEST(SVGElementClone, InsertsTextThatIsNeverDrawnButNoComments) {
  auto document = instantiateSubtree(
      R"svg(<g id="g">one<!-- comment --> &amp; two<rect/><![CDATA[<three>]]><?target data?></g>)svg");
  EXPECT_THAT(SourceOfInsertedClone(document, "#g"),
              testing::StartsWith(R"(<g id="g">one &amp; two<rect/><![CDATA[<three>]]></g>)"));
}

TEST(SVGElementClone, CopyOfACopyHasTheText) {
  constexpr std::string_view kContents[] = {
      R"(<g id="a">one<rect/>two</g>)",
      R"(<wrapper id="a">one<g>two</g></wrapper>)",
      R"(<text id="a">one<![CDATA[<two>]]><tspan>three</tspan></text>)",
      R"(<style id="a" type="text/less">x</style>)",
  };
  for (const std::string_view content : kContents) {
    SCOPED_TRACE(content);
    auto document = instantiateSubtree(content);
    const SVGElement copy = document.querySelector("#a")->cloneNode(true);
    document.svgElement().appendChild(copy.cloneNode(true));
    const std::string_view source = document.source();
    EXPECT_THAT(source.substr(source.find(content) + content.size()), HasSubstr(content));
  }
}

TEST(SVGElementClone, CopyThatIsNotInsertedIsDestroyedWithItsLastHandle) {
  auto document = instantiateSubtree(
      R"svg(<g id="g">a<text>b<tspan>c</tspan></text><style>rect { x: 1px }</style></g>)svg");
  const auto styleCount = [&document] {
    return document.registry().view<components::StylesheetComponent>().size();
  };
  const std::uint64_t nodeBudget = document.xmlDocument().remainingSourceEditTreeNodeBudget();
  const std::size_t styles = styleCount();
  {
    std::optional<SVGElement> copy = document.querySelector("#g")->cloneNode(true);
    const SVGElement child = copy->firstChild().value();
    copy.reset();
    EXPECT_THAT(child.parentElement(), Ne(std::nullopt));
    EXPECT_THAT(styleCount(), Eq(styles + 1));
  }
  EXPECT_THAT(styleCount(), Eq(styles));
  EXPECT_THAT(document.xmlDocument().remainingSourceEditTreeNodeBudget(), Eq(nodeBudget));

  // An inserted copy stays.
  document.svgElement().appendChild(document.querySelector("#g")->cloneNode(true));
  document.querySelector("#g")->remove();
  EXPECT_THAT(document.querySelector("#g tspan"), Ne(std::nullopt));
}

TEST(SVGElementClone, StyleKeepsItsMediaCondition) {
  SVGDocument document;
  auto rect = SVGRectElement::Create(document);
  document.svgElement().appendChild(rect);
  auto style = SVGStyleElement::Create(document);
  style.setAttribute("media", "print");
  style.setContents("rect { opacity: 0.5 }");
  document.svgElement().appendChild(style);
  document.svgElement().appendChild(style.cloneNode(true));
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(1.0));

  // The copied rules apply once the condition is gone.
  style.remove();
  document.svgElement().lastChild()->removeAttribute("media");
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(0.5));
}

TEST(SVGElementClone, StyleOfAnotherTypeHasItsChangedText) {
  auto document = instantiateSubtree(R"(<style id="s">old</style>)");
  auto style = document.querySelector("#s")->cast<SVGStyleElement>();
  style.setContents("new");
  style.setType("text/plain");
  EXPECT_THAT(SourceOfInsertedClone(document, "#s"), HasSubstr(">new</style>"));
}

// The copy must have the text from when it was made, not the text from the parse.
TEST(SVGElementClone, HasTextChangedSinceTheParse) {
  constexpr std::string_view kSource = R"svg(<rect/><g id="g">old<circle/>tail</g>
    <text id="t">old text<tspan>span</tspan>end</text><title id="title">old title</title>)svg";
  const auto check = [](SVGDocument& document) {
    EXPECT_THAT(SourceOfInsertedClone(document, "#g"),
                testing::StartsWith(R"(<g id="g">new<circle/>tail</g>)"));
    EXPECT_THAT(SourceOfInsertedClone(document, "#t"),
                testing::StartsWith(R"(<text id="t">new text<tspan>span</tspan>end</text>)"));
    EXPECT_THAT(SourceOfInsertedClone(document, "#title"),
                testing::StartsWith(R"(<title id="title">new title</title>)"));
  };
  {
    SCOPED_TRACE("source edits");
    auto document = instantiateSubtree(kSource);
    // Text behind an edit moves in the source.
    ASSERT_NO_FATAL_FAILURE(EditSource(document, "<rect/>", R"(<rect width="100"/>)"));
    ASSERT_NO_FATAL_FAILURE(EditSource(document, ">old<", ">new<"));
    ASSERT_NO_FATAL_FAILURE(EditSource(document, "old text", "new text"));
    ASSERT_NO_FATAL_FAILURE(EditSource(document, "old title", "new title"));
    check(document);
  }
  {
    SCOPED_TRACE("inserted child");
    auto document = instantiateSubtree(R"svg(<g id="g">a<rect/>b</g>)svg");
    SVGElement group = document.querySelector("#g").value();
    group.insertBefore(SVGCircleElement::Create(document), group.firstChild());
    group.firstChild()->nextSibling()->remove();
    EXPECT_THAT(SourceOfInsertedClone(document, "#g"),
                testing::StartsWith(R"(<g id="g">a<circle/>b</g>)"));
  }
  {
    SCOPED_TRACE("typed setters");
    auto document = instantiateSubtree(R"svg(<title id="title">old title</title>)svg");
    document.querySelector("#title")->cast<SVGTitleElement>().setTextContent("new title");
    EXPECT_THAT(SourceOfInsertedClone(document, "#title"),
                testing::StartsWith(R"(<title id="title">new title</title>)"));
  }
}

TEST(SVGElementClone, HasTheContentThatSetTextContentLeaves) {
  for (const bool removed : {false, true}) {
    SCOPED_TRACE(removed ? "removed" : "in the source");
    auto document = instantiateSubtree(
        R"svg(<text id="text">a<tspan>b</tspan>c</text><g id="g">a<rect/>b</g><g id="to"/>)svg");
    SVGElement text = document.querySelector("#text").value();
    SVGElement group = document.querySelector("#g").value();
    if (removed) {
      text.remove();
      group.remove();
    }
    EXPECT_THAT(text.setTextContent("new").has_value(), Eq(true));
    EXPECT_THAT(group.setTextContent("").has_value(), Eq(true));

    SVGElement target = document.querySelector("#to").value();
    target.appendChild(text.cloneNode(true));
    target.appendChild(group.cloneNode(true));

    const std::string source(document.source());
    const std::string copies = source.substr(source.find(R"(<g id="to">)"));
    EXPECT_THAT(copies, HasSubstr(R"(<text id="text">new</text>)"));
    EXPECT_THAT(copies, testing::Not(HasSubstr("<rect")));
    EXPECT_THAT(copies, testing::ContainsRegex("<g id=\"g\"(/>|></g>)"));
  }
}

TEST(SVGElementClone, WritesTextAppendedToTheCopy) {
  struct Case {
    std::string_view name;
    void (*change)(SVGDocument&);
  };
  constexpr Case kCases[] = {
      {"parsed", [](SVGDocument&) {}},
      {"edited in the source",
       [](SVGDocument& document) { EditSource(document, ">old<", ">new<"); }},
      {"inserted again",
       [](SVGDocument& document) {
         SVGElement text = document.querySelector("#text").value();
         text.remove();
         document.svgElement().appendChild(text);
       }},
  };
  for (const Case& test : kCases) {
    SCOPED_TRACE(test.name);
    auto document = instantiateSubtree(R"svg(
      <text id="text">old<tspan>b</tspan>c</text><g id="to"/>)svg");
    ASSERT_NO_FATAL_FAILURE(test.change(document));
    const std::string before =
        document.querySelector("#text")->cast<SVGTextElement>().textContent().str();
    auto copy = document.querySelector("#text")->cloneNode(true).cast<SVGTextElement>();
    copy.appendText("!");

    document.querySelector("#to")->appendChild(copy);

    EXPECT_THAT(copy.textContent(), Eq(before + "!"));
    const std::string source(document.source());
    EXPECT_THAT(source.substr(source.find(R"(<g id="to">)")),
                HasSubstr("<tspan>b</tspan>c!</text>"));
  }
}

// The element stores its text as one string, which does not say where the child was.
TEST(SVGElementClone, KeepsTextAroundAChildOfATitle) {
  auto document = instantiateSubtree(R"svg(<title id="title">a<text>b</text>c</title>)svg");
  EXPECT_THAT(SourceOfInsertedClone(document, "#title"),
              testing::StartsWith(R"(<title id="title">a<text>b</text>c</title>)"));
}

TEST(SVGElementClone, RefusesTextThatXmlCannotRepresent) {
  auto document = instantiateSubtree(R"svg(<g id="to"/>)svg");
  auto group = SVGGElement::Create(document);
  auto text = SVGTextElement::Create(document);
  text.setTextContent("a\x01");
  group.appendChild(text);
  group.appendChild(SVGRectElement::Create(document));
  SVGElement target = document.querySelector("#to").value();
  const std::string sourceBefore(document.source());

  const auto textResult = target.appendChild(text.cloneNode(true));
  const auto groupResult = target.appendChild(group.cloneNode(true));

  EXPECT_FALSE(textResult.has_value());
  EXPECT_EQ(textResult.error().type, DomErrorType::OperationError);
  EXPECT_FALSE(groupResult.has_value());
  EXPECT_EQ(groupResult.error().type, DomErrorType::OperationError);
  EXPECT_EQ(document.source(), sourceBefore);
}

TEST(SVGElementClone, DoesNotWriteCopiedTextThatWasReplaced) {
  auto document = instantiateSubtree(R"svg(<title id="title">old</title><g id="to"/>)svg");
  auto clone = document.querySelector("#title")->cloneNode(true).cast<SVGTitleElement>();
  clone.setTextContent("new");
  EXPECT_THAT(clone.textContent(), Eq("new"));
  document.querySelector("#to")->appendChild(clone);
  EXPECT_THAT(document.source(), HasSubstr(R"(<title id="title">new</title></g>)"));
}

// In a document with entities, the element still stores text that was deleted in the source.
TEST(SVGElementClone, HasNoTextAfterItsDeletionInTheSource) {
  for (const std::string_view doctype : {"", "<!DOCTYPE svg [<!ENTITY a 'b'>]>"}) {
    for (const std::string_view tag : {"text", "title", "desc", "metadata", "style"}) {
      SCOPED_TRACE(testing::Message() << doctype << tag);
      const std::string start = "<" + std::string(tag) + " id=\"e\"";
      ParseWarningSink disabled = ParseWarningSink::Disabled();
      auto parsed = parser::SVGParser::ParseSVG(
          std::string(doctype) + "<svg xmlns='http://www.w3.org/2000/svg'>" + start + ">old</" +
              std::string(tag) + "><g id='to'/></svg>",
          disabled);
      ASSERT_THAT(parsed, NoParseError());
      SVGDocument document = std::move(parsed).result();
      const std::size_t offset = document.source().find("old");
      const xml::ApplySourceEditResult result = document.applySourceEdit(xml::XMLEditIntent{
          .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 3)},
          .replacement = "",
          .sourceVersion = document.sourceVersion()});
      ASSERT_THAT(result.applied, Eq(true));

      document.querySelector("#to")->appendChild(document.querySelector("#e")->cloneNode(true));

      EXPECT_THAT(document.source(), HasSubstr(start + "/></g>"));
    }
  }
}

TEST(SVGElementClone, KeepsTextOfAnElementThatIsNotInTheSource) {
  auto document = instantiateSubtree(R"svg(<g id="to"/>)svg");
  auto text = SVGTextElement::Create(document);
  text.setTextContent("a < b");
  document.querySelector("#to")->appendChild(text.cloneNode(true));
  EXPECT_THAT(document.source(), HasSubstr("<text>a &lt; b</text>"));
}

// A copy that is not in the tree must not restyle the document, even if its rules would then apply
// after the ones they are copied from.
TEST(SVGElementClone, DetachedStyleDoesNotApply) {
  auto document = instantiateSubtree(R"svg(
    <style id="first">rect { opacity: 0.25 }</style>
    <style>rect { opacity: 0.5 }</style>
    <rect id="rect"/>)svg");
  const SVGElement rect = document.querySelector("#rect").value();
  const SVGElement clone = document.querySelector("#first")->cloneNode(true);
  EXPECT_THAT(rect.getComputedStyle().opacity.get(), Optional(0.5));
  EXPECT_THAT(clone.cast<SVGStyleElement>().textContent(), Eq("rect { opacity: 0.25 }"));
}

/// The text before the first child element, between each two of them and after the last one.
std::vector<std::string> TextAroundChildren(const SVGElement& element) {
  const auto& text = element.entityHandle().get<components::TextComponent>();
  std::vector<std::string> result;
  std::size_t begin = 0;
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    const std::size_t end = components::FirstChunkAfterChild(text, child->entityHandle(), begin);
    result.push_back(components::JoinTextChunks(text, begin, end).str());
    begin = end;
  }
  result.push_back(components::JoinTextChunks(text, begin, text.textChunks.size()).str());
  return result;
}

TEST(SVGElementClone, KeepsParsedTextAroundChildren) {
  auto document = instantiateSubtree(R"svg(
    <text id="text" xmlns:x="urn:x">a<!-- - -->b<x:y/>c<tspan>d</tspan><![CDATA[e]]>f</text>
  )svg");
  const SVGElement text = document.querySelector("#text").value();
  ASSERT_THAT(TextAroundChildren(text), ElementsAre("ab", "c", "ef"));
  EXPECT_THAT(TextAroundChildren(text.cloneNode(true)), ElementsAre("ab", "c", "ef"));
}

TEST(SVGElementClone, DrawsTextAroundAnInsertedChildInOrder) {
  SVGDocument document;
  document.setCanvasSize(128, 64);
  auto text = SVGTextElement::Create(document);
  text.setAttribute("x", "4");
  text.setAttribute("y", "40");
  const auto createSpan = [&document](std::string_view content) {
    auto span = SVGTSpanElement::Create(document);
    span.setTextContent(content);
    return span;
  };
  text.appendText("a");
  const SVGElement last = createSpan("lll");
  text.appendChild(last);
  text.appendText("W");
  text.insertBefore(createSpan("i"), last);
  document.svgElement().appendChild(text);
  ASSERT_THAT(TextAroundChildren(text), ElementsAre("a", "", "W"));
  const RendererBitmap expected = Render(document);

  const SVGElement clone = text.cloneNode(true);
  EXPECT_THAT(TextAroundChildren(clone), ElementsAre("a", "", "W"));
  document.svgElement().replaceChild(clone, text);
  CompareBitmapToBitmap(Render(document), expected, "clone_text_order", PixelmatchIdentityParams());
}

/// Build a document through \c Create, which has no source text, and draw a clone of its content.
TEST(SVGElementClone, DrawsLikeTheOriginal) {
  SVGDocument document;
  document.setCanvasSize(64, 64);
  auto group = SVGGElement::Create(document);
  group.setStyle("fill: green");
  auto rect = SVGRectElement::Create(document);
  rect.setX(Lengthd(4));
  rect.setWidth(Lengthd(20));
  rect.setHeight(Lengthd(20));
  auto text = SVGTextElement::Create(document);
  text.setAttribute("x", "4");
  text.setAttribute("y", "40");
  text.setTextContent("ab");
  auto tspan = SVGTSpanElement::Create(document);
  tspan.setTextContent("cd");
  text.appendChild(tspan);
  group.appendChild(rect);
  group.appendChild(text);
  document.svgElement().appendChild(group);
  const RendererBitmap expected = Render(document);

  const SVGElement clone = group.cloneNode(true);
  document.svgElement().replaceChild(clone, group);
  CompareBitmapToBitmap(Render(document), expected, "clone_drawn", PixelmatchIdentityParams());

  document.svgElement().removeChild(clone);
  int differentPixels = 0;
  auto anyDifference = PixelmatchIdentityParams();
  anyDifference.maxMismatchedPixels = 64 * 64;
  CompareBitmapToBitmap(Render(document), expected, "clone_removed", anyDifference,
                        &differentPixels);
  EXPECT_THAT(differentPixels, testing::Gt(200));
}

TEST(SVGElementClone, CopiesValuesFromBeforeAnAnimation) {
  auto document = instantiateSubtree(R"svg(
    <rect id="rect" width="8" height="8" fill="red" transform="translate(1)">
      <animateTransform attributeName="transform" type="translate" from="8" to="8" dur="10s"/>
      <set attributeName="fill" to="blue"/>
      <set attributeName="width" to="4"/>
    </rect>)svg");
  document.setTime(1);
  const RendererBitmap before = Render(document);
  const auto clone = document.querySelector("#rect")->cloneNode().cast<SVGRectElement>();
  EXPECT_THAT(clone.transform(), TransformEq(Transform2d::Translate(1, 0)));
  EXPECT_THAT(clone.transformList(), ElementsAre(TransformFunction::Translate({1, 0})));
  EXPECT_THAT(clone.width(), Eq(Lengthd(8)));

  // Copying does not disturb the animation of the original.
  CompareBitmapToBitmap(Render(document), before, "animation_after_clone",
                        PixelmatchIdentityParams());
}

TEST(SVGElementClone, KeepsAnimatedGeometryOfTheOriginal) {
  auto document = instantiateSubtree(R"svg(
    <path id="p"><animate attributeName="d" values="M0 0h8v8z;M0 0h8v8z" dur="9s"/></path>)svg");
  document.setTime(1);
  const RendererBitmap before = Render(document);
  EXPECT_THAT(document.querySelector("#p")->cloneNode().cast<SVGPathElement>().d(), Eq(""));
  CompareBitmapToBitmap(Render(document), before, "animated_geometry_after_clone",
                        PixelmatchIdentityParams());
}

TEST(SVGElementClone, AnimatedUseKeepsBothReferences) {
  auto document = instantiateSubtree(R"svg(
    <defs>
      <rect id="a" width="4" height="4"/><rect id="b" width="8" height="8"/>
    </defs>
    <use id="use" href="#a"><set attributeName="href" to="#b"/></use>)svg");
  auto expected = instantiateSubtree(R"svg(
    <defs>
      <rect id="a" width="4" height="4"/><rect id="b" width="8" height="8"/>
    </defs>
    <use href="#b"/>)svg");
  document.setTime(1);
  const RendererBitmap before = Render(document);
  CompareBitmapToBitmap(before, Render(expected), "animated_use_before_clone",
                        PixelmatchIdentityParams());
  const auto clone = document.querySelector("#use")->cloneNode().cast<SVGUseElement>();
  EXPECT_THAT(clone.href(), Eq("#a"));
  CompareBitmapToBitmap(Render(document), before, "animated_use_after_clone",
                        PixelmatchIdentityParams());
}

TEST(SVGElementClone, AnimationKeepsItsAttributesButNotItsBeginCalls) {
  auto document = instantiateSubtree(R"svg(
    <rect id="rect">
      <set id="set" attributeName="fill" to="red" begin="indefinite" dur="2s"/>
    </rect>)svg");
  document.setTime(1);
  const SVGElement rect = document.querySelector("#rect").value();
  auto original = document.querySelector("#set")->cast<SVGAnimationElement>();
  ASSERT_TRUE(original.beginElement());
  ASSERT_THAT(original.getStartTime(), Optional(1.0));

  auto clone = original.cloneNode(true).cast<SVGAnimationElement>();
  EXPECT_THAT(clone.targetElement(), Eq(std::nullopt));
  EXPECT_THAT(clone.getSimpleDuration(), Optional(2.0));

  document.querySelector("#rect")->appendChild(clone);
  EXPECT_THAT(clone.targetElement(), Optional(rect));
  EXPECT_THAT(clone.getStartTime(), IsDomError(DomErrorType::InvalidStateError));
  EXPECT_THAT(original.getStartTime(), Optional(1.0));

  document.setTime(1.5);
  EXPECT_TRUE(clone.beginElement());
  EXPECT_THAT(clone.getStartTime(), Optional(1.5));
}

TEST(SVGElementClone, DeepTree) {
  SVGDocument document;
  const SVGElement root = SVGGElement::Create(document);
  SVGElement parent = root;
  constexpr int kDepth = 200;
  for (int i = 0; i < kDepth; ++i) {
    SVGElement child = SVGGElement::Create(document);
    parent.appendChild(child);
    parent = child;
  }
  int depth = 0;
  for (auto child = root.cloneNode(true).firstChild(); child; child = child->firstChild()) {
    ++depth;
  }
  EXPECT_THAT(depth, Eq(kDepth));
}

TEST(SVGElementClone, CopyAddsOneRevisionAndItsInsertionAddsMore) {
  SVGDocument document = instantiateSubtree(
      R"(<g id="g"><text>a<tspan>b</tspan>c</text><style>rect{}</style><title>t</title></g>)");
  SVGElement source = document.querySelector("#g").value();
  const std::uint64_t revision = document.handle()->revision();

  SVGElement copy = source.cloneNode(true);
  EXPECT_THAT(document.handle()->revision(), Eq(revision + 1));

  document.svgElement().appendChild(copy);
  EXPECT_THAT(document.handle()->revision(), testing::Gt(revision + 1));
}

TEST(SVGElementClone, DocumentElement) {
  auto document = instantiateSubtree(R"svg(<rect id="rect"/>)svg");
  const SVGElement original = document.svgElement();
  const SVGElement clone = original.cloneNode(true);
  EXPECT_THAT(clone.type(), Eq(ElementType::SVG));
  EXPECT_THAT(clone, Ne(original));
  EXPECT_THAT(clone.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(Attributes(clone), Eq(Attributes(original)));
  ASSERT_THAT(clone.firstChild(), Ne(std::nullopt));
  EXPECT_THAT(document.querySelector("#rect"), Not(Optional(Eq(*clone.firstChild()))));
}

xml::XMLNode XmlNode(const SVGElement& element) {
  return xml::XMLNode::TryCast(element.entityHandle()).value();
}

/// Append `<g id="added"><rect width="9"/><text>a &lt; b</text></g>` to \p parent, in the tree
/// only.
SVGElement AddOutsideSource(SVGDocument& document, const SVGElement& parent) {
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode group = xml::XMLNode::CreateElementNode(xmlDocument, "g");
  group.setAttribute("id", "added");
  xml::XMLNode rect = xml::XMLNode::CreateElementNode(xmlDocument, "rect");
  rect.setAttribute("width", "9");
  group.appendChild(rect);
  xml::XMLNode text = xml::XMLNode::CreateElementNode(xmlDocument, "text");
  text.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, "a < b"));
  group.appendChild(text);
  XmlNode(parent).appendChild(group);
  return document.querySelector("#added").value();
}

TEST(SVGElementClone, CopiesAnElementThatIsOnlyInTheTree) {
  auto document = instantiateSubtree(R"svg(<g id="from"/><g id="to"/>)svg");
  const std::string source(document.source());
  const SVGElement added = AddOutsideSource(document, document.querySelector("#from").value());

  const SVGElement copy = added.cloneNode(true);
  EXPECT_THAT(copy.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(copy.firstChild()->cast<SVGRectElement>().width(), Eq(Lengthd(9)));
  EXPECT_THAT(copy.lastChild()->cast<SVGTextElement>().textContent(), Eq("a < b"));
  EXPECT_THAT(document.source(), Eq(source));

  document.querySelector("#to")->appendChild(copy);
  EXPECT_THAT(
      document.source(),
      HasSubstr(R"(<g id="to"><g id="added"><rect width="9"/><text>a &lt; b</text></g></g>)"));
  EXPECT_THAT(document.source(), HasSubstr(R"(<g id="from"/>)"));
  EXPECT_THAT(document.querySelector("#from > #added"), Optional(Eq(added)));
}

TEST(SVGElementClone, InsertsBelowAnElementThatIsOnlyInTheTree) {
  auto document = instantiateSubtree(R"svg(<title id="title">One</title><g id="to"/>)svg");
  const std::string source(document.source());
  SVGElement added = AddOutsideSource(document, document.querySelector("#to").value());

  const SVGElement copy = document.querySelector("#title")->cloneNode(true);
  added.insertBefore(copy, added.firstChild());
  EXPECT_THAT(added.firstChild(), Optional(Eq(copy)));
  EXPECT_THAT(document.querySelector("#added > title"), Optional(Eq(copy)));
  EXPECT_THAT(document.source(), Eq(source));

  document.svgElement().appendChild(added);
  EXPECT_THAT(document.source(), HasSubstr(R"(<g id="added"><title id="title">One</title><rect )"));
}

/// Add `<rect/>` before the last child element of \p element and at the end, through the XML API.
/// These have no SVG element while \p element is outside the document.
void AddXmlRects(SVGDocument& document, const SVGElement& element) {
  xml::XMLDocument xmlDocument = document.xmlDocument();
  XmlNode(element).insertBefore(xml::XMLNode::CreateElementNode(xmlDocument, "rect"),
                                XmlNode(element.lastChild().value()));
  XmlNode(element).appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "rect"));
}

TEST(SVGElementClone, KeepsStoredTextAroundAChildThatIsNotCopied) {
  auto document =
      instantiateSubtree(R"svg(<text id="from">one<a/>two<a/>three</text><g id="to"/>)svg");
  SVGElement from = document.querySelector("#from").value();
  from.remove();
  AddXmlRects(document, from);

  document.querySelector("#to")->appendChild(from.cloneNode(true));
  EXPECT_THAT(document.source(), HasSubstr(R"(<text id="from">one<a/>two<a/>three</text>)"));
}

TEST(SVGElementClone, KeepsTextNodesAroundAChildThatIsNotCopied) {
  auto document = instantiateSubtree(R"svg(<g id="from"><a/><a/></g><g id="to"/>)svg");
  SVGElement from = document.querySelector("#from").value();
  from.remove();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode node = XmlNode(from);
  node.insertBefore(xml::XMLNode::CreateDataNode(xmlDocument, "one"),
                    XmlNode(from.firstChild().value()));
  node.insertBefore(xml::XMLNode::CreateDataNode(xmlDocument, "two"),
                    XmlNode(from.lastChild().value()));
  node.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, "three"));
  AddXmlRects(document, from);

  document.querySelector("#to")->appendChild(from.cloneNode(true));
  EXPECT_THAT(document.source(), HasSubstr(R"(<g id="from">one<a/>two<a/>three</g>)"));
}

TEST(SVGElementClone, KeepsTextInOrderNextToAChildThatIsOnlyInTheTree) {
  auto document = instantiateSubtree(R"svg(<g id="from">one<rect/>two</g><g id="to"/>)svg");
  const SVGElement from = document.querySelector("#from").value();
  xml::XMLDocument xmlDocument = document.xmlDocument();
  XmlNode(from).insertBefore(xml::XMLNode::CreateElementNode(xmlDocument, "path"),
                             XmlNode(from.firstChild().value()));
  XmlNode(from).appendChild(xml::XMLNode::CreateElementNode(xmlDocument, "line"));

  document.querySelector("#to")->appendChild(from.cloneNode(true));
  EXPECT_THAT(document.source(),
              HasSubstr(R"(<g id="to"><g id="from">one<path/><rect/>two<line/></g></g>)"));
}

TEST(SVGElementClone, WorksWithConcurrentDom) {
  auto document = instantiateSubtree(R"svg(<g id="g"><rect class="a"/></g>)svg");
  const SVGElement group = document.querySelector("#g").value();
  document.setThreadingMode(ThreadingMode::ConcurrentDom);
  const std::optional<SVGElement> child = group.cloneNode(true).firstChild();
  ASSERT_THAT(child, Ne(std::nullopt));
  EXPECT_THAT(child->getAttribute("class"), Optional(Eq("a")));
}

}  // namespace
}  // namespace donner::svg
