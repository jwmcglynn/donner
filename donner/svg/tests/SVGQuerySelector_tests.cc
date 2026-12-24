#include "donner/svg/SVGQuerySelector.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/css/parser/SelectorParser.h"
#include "donner/svg/AllSVGElements.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

using testing::ElementsAre;
using testing::Eq;
using testing::IsEmpty;
using testing::Optional;

namespace donner::svg {

namespace {

SVGDocument ParseSVG(std::string_view input) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  auto maybeResult = parser::SVGParser::ParseSVG(input, disabled);
  EXPECT_THAT(maybeResult, NoParseError());
  return std::move(maybeResult).result();
}

/// The ids of query results, in result order, so failures print which elements matched.
std::vector<RcString> Ids(const std::vector<SVGElement>& elements) {
  std::vector<RcString> ids;
  ids.reserve(elements.size());
  for (const SVGElement& element : elements) {
    ids.push_back(element.id());
  }
  return ids;
}

/// The id of an optional query result.
std::optional<RcString> QueriedId(const std::optional<SVGElement>& element) {
  return element ? std::optional<RcString>(element->id()) : std::nullopt;
}

constexpr std::string_view kTree = R"(
  <svg xmlns="http://www.w3.org/2000/svg" id="root" width="20" height="20">
    <g id="outer" class="layer">
      <rect id="a" class="shape"/>
      <g id="inner" class="layer">
        <rect id="b" class="shape"/>
        <circle id="c" class="shape" r="1"/>
      </g>
    </g>
    <rect id="d"/>
    <defs id="defs"><rect id="e" class="shape"/></defs>
  </svg>
)";

/// Creates a `<wrapper>` through the raw XML API, so it has no SVG element type, and inserts it
/// before \p element.
xml::XMLNode InsertWrapperBefore(SVGDocument& document, const SVGElement& element) {
  xml::XMLDocument xmlDocument = document.xmlDocument();
  xml::XMLNode node = xml::XMLNode::TryCast(element.unsafeEntityHandle()).value();
  xml::XMLNode wrapper = xml::XMLNode::CreateElementNode(xmlDocument, "wrapper");
  node.parentElement().value().insertBefore(wrapper, node);
  return wrapper;
}

constexpr std::string_view kParsedWrapper = R"(
  <svg xmlns="http://www.w3.org/2000/svg" id="root">
    <wrapper id="w"><rect id="r"/></wrapper>
    <circle id="c"/>
  </svg>
)";

/// A document and its `#r` element.
struct WrapperTree {
  SVGDocument document;
  SVGElement rect;
};

WrapperTree ParsedWrapper() {
  SVGDocument document = ParseSVG(kParsedWrapper);
  return {document, document.querySelector("#r").value()};
}

/// The tree of \ref kParsedWrapper, with a `<wrapper>` that was inserted around the rect.
WrapperTree InsertedWrapper() {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" id="root">
      <rect id="r"/>
      <circle id="c"/>
    </svg>
  )");
  const SVGElement rect = document.querySelector("#r").value();
  xml::XMLNode wrapper = InsertWrapperBefore(document, rect);
  wrapper.setAttribute("id", "w");
  wrapper.appendChild(xml::XMLNode::TryCast(rect.unsafeEntityHandle()).value());
  return {document, rect};
}

}  // namespace

TEST(SVGQuerySelector, DocumentQuerySelectorAllReturnsEveryMatchInTreeOrder) {
  SVGDocument document = ParseSVG(kTree);

  EXPECT_THAT(Ids(document.querySelectorAll("rect")), ElementsAre("a", "b", "d", "e"));
  EXPECT_THAT(Ids(document.querySelectorAll(".shape")), ElementsAre("a", "b", "c", "e"));
  EXPECT_THAT(Ids(document.querySelectorAll("g")), ElementsAre("outer", "inner"));
  // A selector list still yields each element once, in tree order rather than list order.
  EXPECT_THAT(Ids(document.querySelectorAll("circle, rect, .shape")),
              ElementsAre("a", "b", "c", "d", "e"));
  EXPECT_THAT(Ids(document.querySelectorAll("defs > rect")), ElementsAre("e"));

  // The first result is the element querySelector returns.
  EXPECT_THAT(QueriedId(document.querySelector(".shape")), Optional(Eq("a")));
}

TEST(SVGQuerySelector, DocumentQuerySelectorAllSearchesDescendantsOfTheRootLikeQuerySelector) {
  SVGDocument document = ParseSVG(kTree);

  EXPECT_THAT(QueriedId(document.querySelector("svg")), Eq(std::nullopt));
  EXPECT_THAT(Ids(document.querySelectorAll("svg")), IsEmpty());
  EXPECT_THAT(Ids(document.querySelectorAll("svg > *")), ElementsAre("outer", "d", "defs"));
}

TEST(SVGQuerySelector, ElementQuerySelectorAllSearchesOnlyDescendants) {
  SVGDocument document = ParseSVG(kTree);
  SVGElement outer = document.querySelector("#outer").value();
  SVGElement inner = document.querySelector("#inner").value();

  EXPECT_THAT(Ids(outer.querySelectorAll("rect")), ElementsAre("a", "b"));
  // The element itself is not a candidate, even when it matches.
  EXPECT_THAT(Ids(outer.querySelectorAll(".layer")), ElementsAre("inner"));
  EXPECT_THAT(Ids(inner.querySelectorAll("*")), ElementsAre("b", "c"));
  // Selectors match against the whole document: ancestors outside the subtree still count.
  EXPECT_THAT(Ids(inner.querySelectorAll("#outer rect")), ElementsAre("b"));
  EXPECT_THAT(Ids(inner.querySelectorAll("svg > g .shape")), ElementsAre("b", "c"));
}

TEST(SVGQuerySelector, ScopePseudoClassRefersToTheQueriedElement) {
  SVGDocument document = ParseSVG(kTree);
  SVGElement outer = document.querySelector("#outer").value();
  SVGElement inner = document.querySelector("#inner").value();

  EXPECT_THAT(Ids(outer.querySelectorAll(":scope > rect")), ElementsAre("a"));
  EXPECT_THAT(Ids(outer.querySelectorAll(":scope > *")), ElementsAre("a", "inner"));
  EXPECT_THAT(Ids(outer.querySelectorAll(":scope .shape")), ElementsAre("a", "b", "c"));
  EXPECT_THAT(Ids(inner.querySelectorAll(":scope > rect")), ElementsAre("b"));
  EXPECT_THAT(Ids(outer.querySelectorAll(":scope")), IsEmpty());
}

TEST(SVGQuerySelector, NoMatchAndInvalidSelectorsReturnEmptyResults) {
  SVGDocument document = ParseSVG(kTree);
  SVGElement outer = document.querySelector("#outer").value();
  SVGElement b = document.querySelector("#b").value();

  EXPECT_THAT(Ids(document.querySelectorAll("ellipse")), IsEmpty());
  EXPECT_THAT(Ids(outer.querySelectorAll("#d")), IsEmpty());
  EXPECT_FALSE(b.matches("circle"));
  EXPECT_THAT(QueriedId(b.closest("ellipse")), Eq(std::nullopt));

  for (std::string_view invalid : {"[", "", "rect >", "#"}) {
    SCOPED_TRACE(testing::Message() << "selector: '" << invalid << "'");
    EXPECT_THAT(Ids(document.querySelectorAll(invalid)), IsEmpty());
    EXPECT_THAT(Ids(outer.querySelectorAll(invalid)), IsEmpty());
    EXPECT_FALSE(b.matches(invalid));
    EXPECT_THAT(QueriedId(b.closest(invalid)), Eq(std::nullopt));
  }
}

TEST(SVGQuerySelector, MatchesTestsTheElementItself) {
  SVGDocument document = ParseSVG(kTree);
  SVGElement b = document.querySelector("#b").value();
  SVGElement root = document.svgElement();

  EXPECT_TRUE(b.matches("rect"));
  EXPECT_TRUE(b.matches("#b"));
  EXPECT_TRUE(b.matches(".shape"));
  EXPECT_TRUE(b.matches("#outer rect"));
  EXPECT_TRUE(b.matches("g.layer > rect:first-child"));
  EXPECT_TRUE(b.matches("circle, rect"));
  EXPECT_TRUE(b.matches(":scope"));
  EXPECT_TRUE(b.matches("rect:scope"));
  EXPECT_FALSE(b.matches("circle:scope"));
  EXPECT_FALSE(b.matches(":scope > rect"));
  EXPECT_FALSE(b.matches("#outer > rect"));
  EXPECT_FALSE(b.matches("rect:last-child"));

  EXPECT_TRUE(root.matches("svg"));
  EXPECT_TRUE(root.matches(":root"));
  EXPECT_FALSE(b.matches(":root"));
}

TEST(SVGQuerySelector, ClosestSearchesInclusiveAncestors) {
  SVGDocument document = ParseSVG(kTree);
  SVGElement b = document.querySelector("#b").value();
  SVGElement e = document.querySelector("#e").value();

  EXPECT_THAT(QueriedId(b.closest("rect")), Optional(Eq("b")));
  EXPECT_THAT(QueriedId(b.closest(".shape")), Optional(Eq("b")));
  EXPECT_THAT(QueriedId(b.closest(":scope")), Optional(Eq("b")));
  EXPECT_THAT(QueriedId(b.closest("g:scope")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(b.closest("g")), Optional(Eq("inner")));
  EXPECT_THAT(QueriedId(b.closest(".layer")), Optional(Eq("inner")));
  EXPECT_THAT(QueriedId(b.closest("svg > g")), Optional(Eq("outer")));
  EXPECT_THAT(QueriedId(b.closest("svg")), Optional(Eq("root")));
  EXPECT_THAT(QueriedId(b.closest("defs")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(e.closest("defs")), Optional(Eq("defs")));
  // `:scope` is the element closest was called on, so an ancestor never matches it.
  EXPECT_THAT(QueriedId(b.closest("g:has(> :scope)")), Optional(Eq("inner")));
}

TEST(SVGQuerySelector, LightTreeQueriesDoNotMatchUseShadowContent) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">
      <defs>
        <g id="template"><rect id="shape" class="s" width="4" height="4"/></g>
      </defs>
      <use id="host" href="#template"><title id="label">Label</title></use>
      <use id="second" href="#shape" x="10"/>
    </svg>
  )");
  SVGElement host = document.querySelector("#host").value();

  const auto expectLightTreeOnly = [&] {
    EXPECT_THAT(Ids(document.querySelectorAll("rect")), ElementsAre("shape"));
    EXPECT_THAT(Ids(document.querySelectorAll(".s")), ElementsAre("shape"));
    EXPECT_THAT(Ids(document.querySelectorAll("g")), ElementsAre("template"));
    EXPECT_THAT(Ids(document.querySelectorAll("use *")), ElementsAre("label"));
    EXPECT_THAT(Ids(host.querySelectorAll("*")), ElementsAre("label"));
    EXPECT_THAT(Ids(document.querySelectorAll("use rect")), IsEmpty());

    const std::optional<SVGElement> byId = document.getElementById("shape");
    ASSERT_THAT(QueriedId(byId), Optional(Eq("shape")));
    EXPECT_THAT(QueriedId(byId->closest("defs > g")), Optional(Eq("template")));
    EXPECT_THAT(QueriedId(byId->closest("use")), Eq(std::nullopt));
  };

  {
    SCOPED_TRACE("before rendering");
    expectLightTreeOnly();
  }

  Renderer renderer;
  renderer.draw(document);

  {
    SCOPED_TRACE("after rendering instantiates the shadow trees");
    expectLightTreeOnly();
  }
}

TEST(SVGQuerySelector, GetElementByIdReturnsTheFirstElementInTreeOrder) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" id="root">
      <g id="first-dup" class="one"/>
      <defs><rect id="in-defs"/></defs>
      <rect id="dup" class="early"/>
      <g><rect id="dup" class="late"/></g>
      <rect id="a.b"/>
    </svg>
  )");

  EXPECT_THAT(QueriedId(document.getElementById("root")), Optional(Eq("root")));
  EXPECT_THAT(QueriedId(document.getElementById("in-defs")), Optional(Eq("in-defs")));
  EXPECT_THAT(QueriedId(document.getElementById("a.b")), Optional(Eq("a.b")));
  EXPECT_THAT(QueriedId(document.getElementById("missing")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(document.getElementById("")), Eq(std::nullopt));

  std::optional<SVGElement> dup = document.getElementById("dup");
  ASSERT_THAT(QueriedId(dup), Optional(Eq("dup")));
  EXPECT_THAT(dup->className(), Eq("early"));

  // An element inserted earlier in the tree becomes the first match.
  SVGRectElement inserted = SVGRectElement::Create(document);
  inserted.setId("dup");
  inserted.setClassName("inserted");
  document.svgElement().insertBefore(inserted, document.getElementById("first-dup"));
  dup = document.getElementById("dup");
  ASSERT_THAT(QueriedId(dup), Optional(Eq("dup")));
  EXPECT_THAT(dup->className(), Eq("inserted"));
  std::vector<RcString> dupClasses;
  for (const SVGElement& element : document.querySelectorAll("#dup")) {
    dupClasses.push_back(element.className());
  }
  EXPECT_THAT(dupClasses, ElementsAre("inserted", "early", "late"));

  // Removing the first match exposes the next one in tree order.
  inserted.remove();
  document.querySelector(".early")->remove();
  dup = document.getElementById("dup");
  ASSERT_THAT(QueriedId(dup), Optional(Eq("dup")));
  EXPECT_THAT(dup->className(), Eq("late"));

  EXPECT_THAT(Ids(document.querySelectorAll("#dup")), ElementsAre("dup"));
}

TEST(SVGQuerySelector, SvgElementGetElementByIdSearchesOnlyItsDescendants) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" id="root">
      <rect id="before"/>
      <rect id="dup" class="outside"/>
      <svg id="nested">
        <g id="group"><rect id="dup" class="first"/></g>
        <rect id="dup" class="second"/>
        <svg id="inner"><rect id="a.b"/></svg>
      </svg>
      <rect id="after"/>
    </svg>
  )");
  const SVGSVGElement root = document.svgElement();
  const std::optional<SVGElement> nestedElement = document.querySelector("#nested");
  ASSERT_THAT(QueriedId(nestedElement), Optional(Eq("nested")));
  const SVGSVGElement nested = nestedElement->cast<SVGSVGElement>();

  EXPECT_THAT(QueriedId(nested.getElementById("group")), Optional(Eq("group")));
  EXPECT_THAT(QueriedId(nested.getElementById("inner")), Optional(Eq("inner")));
  EXPECT_THAT(QueriedId(nested.getElementById("a.b")), Optional(Eq("a.b")));

  // Siblings and ancestors are outside the subtree.
  EXPECT_THAT(QueriedId(nested.getElementById("before")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(nested.getElementById("after")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(nested.getElementById("root")), Eq(std::nullopt));

  // The element is not its own descendant, but a nested <svg> is a descendant of the root.
  EXPECT_THAT(QueriedId(nested.getElementById("nested")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(root.getElementById("root")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(root.getElementById("nested")), Optional(Eq("nested")));

  EXPECT_THAT(QueriedId(nested.getElementById("missing")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(nested.getElementById("")), Eq(std::nullopt));

  // Among duplicate ids, the first descendant in tree order wins, whatever its depth.
  const std::optional<SVGElement> nestedDup = nested.getElementById("dup");
  ASSERT_THAT(QueriedId(nestedDup), Optional(Eq("dup")));
  EXPECT_THAT(nestedDup->className(), Eq("first"));
  const std::optional<SVGElement> rootDup = root.getElementById("dup");
  ASSERT_THAT(QueriedId(rootDup), Optional(Eq("dup")));
  EXPECT_THAT(rootDup->className(), Eq("outside"));
}

TEST(SVGQuerySelector, SvgElementGetElementByIdSkipsItselfWhenADescendantSharesItsId) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" id="same" class="self">
      <g id="same" class="child"/>
    </svg>
  )");

  const std::optional<SVGElement> found = document.svgElement().getElementById("same");
  ASSERT_THAT(QueriedId(found), Optional(Eq("same")));
  EXPECT_THAT(found->className(), Eq("child"));
}

TEST(SVGQuerySelector, SvgElementGetElementByIdFollowsTreeChangesAndDetachedTrees) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <svg id="nested"><rect id="target"/></svg>
      <g id="sibling"/>
    </svg>
  )");
  const std::optional<SVGElement> nestedElement = document.querySelector("#nested");
  std::optional<SVGElement> sibling = document.querySelector("#sibling");
  const std::optional<SVGElement> target = document.querySelector("#target");
  ASSERT_THAT(QueriedId(nestedElement), Optional(Eq("nested")));
  ASSERT_THAT(QueriedId(sibling), Optional(Eq("sibling")));
  ASSERT_THAT(QueriedId(target), Optional(Eq("target")));
  SVGSVGElement nested = nestedElement->cast<SVGSVGElement>();

  sibling->appendChild(*target);
  EXPECT_THAT(QueriedId(nested.getElementById("target")), Eq(std::nullopt));

  nested.appendChild(*target);
  EXPECT_THAT(QueriedId(nested.getElementById("target")), Optional(Eq("target")));

  // A detached <svg> still finds its own descendants, which the document no longer sees.
  nested.remove();
  EXPECT_THAT(QueriedId(document.getElementById("target")), Eq(std::nullopt));
  EXPECT_THAT(QueriedId(nested.getElementById("target")), Optional(Eq("target")));
}

TEST(SVGQuerySelector, SvgElementGetElementByIdIgnoresUseShadowTrees) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="20" height="20">
      <defs><g id="template"><rect id="shape" width="5" height="5"/></g></defs>
      <svg id="nested"><use id="instance" href="#template"/></svg>
    </svg>
  )");
  Renderer renderer;
  renderer.draw(document);

  const std::optional<SVGElement> nestedElement = document.querySelector("#nested");
  ASSERT_THAT(QueriedId(nestedElement), Optional(Eq("nested")));
  const SVGSVGElement nested = nestedElement->cast<SVGSVGElement>();
  EXPECT_THAT(QueriedId(nested.getElementById("instance")), Optional(Eq("instance")));
  EXPECT_THAT(QueriedId(nested.getElementById("shape")), Eq(std::nullopt));
}

TEST(SVGQuerySelector, QuerySelectorAllSharesOneTraversalBudget) {
  SVGDocument document =
      ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect/><circle/></svg>)");
  auto maybeSelector = css::parser::SelectorParser::Parse("*");
  ASSERT_THAT(maybeSelector, NoParseError());

  css::SelectorTraversalBudget budget(1);
  EXPECT_THAT(Ids(details::QuerySelectorAllSearch(maybeSelector.result(),
                                                  document.svgElement().entityHandle(), budget)),
              IsEmpty());
  EXPECT_TRUE(budget.rejected());

  css::SelectorTraversalBudget enough(1024);
  EXPECT_THAT(Ids(details::QuerySelectorAllSearch(maybeSelector.result(),
                                                  document.svgElement().entityHandle(), enough)),
              testing::SizeIs(2));
  EXPECT_FALSE(enough.rejected());
}

TEST(SVGQuerySelector, QuerySelectorAllDropsMatchesFoundBeforeTheBudgetRunsOut) {
  SVGDocument document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="first"/>
      <g><circle/><circle/><circle/><circle/><circle/><circle/><circle/><circle/></g>
    </svg>
  )");
  auto maybeSelector = css::parser::SelectorParser::Parse("rect");
  ASSERT_THAT(maybeSelector, NoParseError());
  const EntityHandle root = document.svgElement().entityHandle();
  constexpr std::size_t kBudget = 8;

  // The same budget is enough to reach the first match...
  css::SelectorTraversalBudget firstBudget(kBudget);
  EXPECT_THAT(QueriedId(details::QuerySelectorSearch(maybeSelector.result(), root, firstBudget)),
              Optional(Eq("first")));

  // ...but not to finish the search, so the partial list is not returned.
  css::SelectorTraversalBudget allBudget(kBudget);
  EXPECT_THAT(Ids(details::QuerySelectorAllSearch(maybeSelector.result(), root, allBudget)),
              IsEmpty());
  EXPECT_TRUE(allBudget.rejected());
}

TEST(SVGQuerySelector, MatchesAndClosestFailClosedWhenTheBudgetRunsOut) {
  SVGDocument document = ParseSVG(kTree);
  const EntityHandle b = document.querySelector("#b").value().entityHandle();
  auto descendant = css::parser::SelectorParser::Parse("#outer rect");
  ASSERT_THAT(descendant, NoParseError());
  auto root = css::parser::SelectorParser::Parse("svg");
  ASSERT_THAT(root, NoParseError());

  css::SelectorTraversalBudget matchBudget(1);
  EXPECT_FALSE(details::MatchesSelector(descendant.result(), b, matchBudget));
  EXPECT_TRUE(matchBudget.rejected());
  css::SelectorTraversalBudget matchEnough(1024);
  EXPECT_TRUE(details::MatchesSelector(descendant.result(), b, matchEnough));

  css::SelectorTraversalBudget closestBudget(2);
  EXPECT_THAT(QueriedId(details::ClosestSearch(root.result(), b, closestBudget)), Eq(std::nullopt));
  EXPECT_TRUE(closestBudget.rejected());
  css::SelectorTraversalBudget closestEnough(1024);
  EXPECT_THAT(QueriedId(details::ClosestSearch(root.result(), b, closestEnough)),
              Optional(Eq("root")));
}

TEST(SVGQuerySelector, QueriesFindElementsInsideAnInsertedXmlElement) {
  for (const bool inserted : {false, true}) {
    SCOPED_TRACE(inserted ? "inserted" : "parsed");
    SVGDocument document = (inserted ? InsertedWrapper() : ParsedWrapper()).document;
    SVGSVGElement svg = document.svgElement();
    for (const std::string_view selector :
         {"#r", "rect", "svg rect", "wrapper > rect", ":scope > wrapper > rect", "[id=w] > rect",
          "svg:has(> wrapper) rect", "rect:nth-child(1)", "rect:only-child"}) {
      SCOPED_TRACE(selector);
      EXPECT_THAT(QueriedId(svg.querySelector(selector)), Optional(Eq("r")));
      EXPECT_THAT(Ids(svg.querySelectorAll(selector)), ElementsAre("r"));
    }
    EXPECT_THAT(QueriedId(svg.querySelector("svg > rect")), Eq(std::nullopt));
    EXPECT_THAT(QueriedId(svg.querySelector("rect:root")), Eq(std::nullopt));
    EXPECT_THAT(QueriedId(document.getElementById("r")), Optional(Eq("r")));
    EXPECT_THAT(QueriedId(svg.getElementById("r")), Optional(Eq("r")));
  }
}

TEST(SVGQuerySelector, MatchesAndClosestSeeAnInsertedXmlParent) {
  for (const bool inserted : {false, true}) {
    SCOPED_TRACE(inserted ? "inserted" : "parsed");
    const WrapperTree tree = inserted ? InsertedWrapper() : ParsedWrapper();
    for (const std::string_view selector :
         {"svg rect", "wrapper > rect", ":nth-child(1)", "svg > * > rect"}) {
      SCOPED_TRACE(selector);
      EXPECT_TRUE(tree.rect.matches(selector));
    }
    for (const std::string_view selector : {":root", "svg > rect", ":nth-child(2)"}) {
      SCOPED_TRACE(selector);
      EXPECT_FALSE(tree.rect.matches(selector));
    }
    EXPECT_THAT(QueriedId(tree.rect.closest("svg")), Optional(Eq("root")));
    EXPECT_THAT(QueriedId(tree.rect.closest(":root")), Optional(Eq("root")));
  }
}

TEST(SVGQuerySelector, InsertedXmlElementsCountAsSiblings) {
  for (const bool inserted : {false, true}) {
    SCOPED_TRACE(inserted ? "inserted" : "parsed");
    SVGDocument document =
        ParseSVG(std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/>)") +
                 (inserted ? "" : "<wrapper/>") + R"(<circle id="c"/></svg>)");
    const SVGElement circle = document.querySelector("#c").value();
    if (inserted) {
      InsertWrapperBefore(document, circle);
    }

    EXPECT_TRUE(circle.matches(":nth-child(3)"));
    EXPECT_TRUE(circle.matches("wrapper + circle"));
    EXPECT_TRUE(circle.matches("rect ~ circle"));
    EXPECT_FALSE(circle.matches("rect + circle"));
    EXPECT_THAT(QueriedId(document.querySelector("rect:has(+ wrapper)")), Optional(Eq("r")));
  }
}

// TODO(#3422): An element inserted through the XML API cannot be an SVGElement yet, so queries do
// not return it, `#w` does not match it, and parentElement() is empty for its children. When that
// is fixed, both trees should give the parsed results.
TEST(SVGQuerySelector, InsertedXmlElementsAreNotReturned) {
  WrapperTree parsed = ParsedWrapper();
  EXPECT_THAT(QueriedId(parsed.document.querySelector("wrapper")), Optional(Eq("w")));
  EXPECT_THAT(QueriedId(parsed.rect.closest(":not(rect)")), Optional(Eq("w")));
  EXPECT_THAT(QueriedId(parsed.rect.parentElement()), Optional(Eq("w")));
  EXPECT_TRUE(parsed.rect.matches("#w > rect"));

  WrapperTree inserted = InsertedWrapper();
  EXPECT_THAT(QueriedId(inserted.document.querySelector("wrapper")), Eq(std::nullopt));
  EXPECT_THAT(Ids(inserted.document.querySelectorAll("*")), ElementsAre("r", "c"));
  EXPECT_THAT(QueriedId(inserted.rect.closest(":not(rect)")), Optional(Eq("root")));
  EXPECT_THAT(QueriedId(inserted.rect.parentElement()), Eq(std::nullopt));
  EXPECT_FALSE(inserted.rect.matches("#w > rect"));
}

}  // namespace donner::svg
