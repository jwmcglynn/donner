#include "donner/svg/SVGElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <deque>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/css/parser/SelectorParser.h"
#include "donner/svg/SVGDescElement.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGMetadataElement.h"
#include "donner/svg/SVGPatternElement.h"
#include "donner/svg/SVGQuerySelector.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGTitleElement.h"
#include "donner/svg/SVGUnknownElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"

using testing::ElementsAre;
using testing::ElementsAreArray;
using testing::Optional;

namespace donner::svg {

namespace {

/// The id of a query result, so a presence assertion prints which element matched.
std::optional<RcString> QueriedId(const std::optional<SVGElement>& element) {
  return element ? std::optional<RcString>(element->id()) : std::nullopt;
}

class SVGElementTests : public testing::Test {
protected:
  SVGElementTests() { document_.setCanvasSize(800, 600); }

  /// Creates a \ref SVGUnknownElement element with typeString "unknown"
  SVGGraphicsElement create() { return SVGUnknownElement::Create(document_, "unknown"); }

  /// Create an element with the given ID.
  SVGGraphicsElement createWithId(std::string_view id) {
    SVGGraphicsElement result = create();
    result.setId(id);
    return result;
  }

  /// Create an SVGRectElement.
  SVGRectElement createRect() { return SVGRectElement::Create(document_); }

  std::vector<SVGElement> children(const SVGElement& element) {
    std::vector<SVGElement> result;
    for (auto cur = element.firstChild(); cur; cur = cur->nextSibling()) {
      result.push_back(cur.value());
    }

    // Iterate in reverse order and verify.
    if (result.empty()) {
      EXPECT_FALSE(element.lastChild().has_value());
    } else {
      std::deque<SVGElement> resultReverse;
      for (auto cur = element.lastChild(); cur; cur = cur->previousSibling()) {
        resultReverse.push_front(cur.value());
      }

      EXPECT_THAT(resultReverse, ElementsAreArray(result));
    }

    return result;
  }

  SVGDocument parseSVG(std::string_view input) {
    parser::SVGParser::Options options;
    options.parseAsInlineSVG = true;

    ParseWarningSink disabled = ParseWarningSink::Disabled();
    auto maybeResult = parser::SVGParser::ParseSVG(input, disabled, options);
    EXPECT_THAT(maybeResult, NoParseError());
    return std::move(maybeResult).result();
  }

  SVGDocument document_;
};

TEST_F(SVGElementTests, EmptySelectorIncludesTextAndCDataContent) {
  auto doc = parseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <text id="word">hello</text>
    <text id="cdata"><![CDATA[hello]]></text>
    <text id="entity">&amp;</text>
    <text id="nbsp">&#xA0;</text>
    <text id="spaces">&#x20;&#x9;&#xA;</text>
    <g id="comment"><!-- content does not affect emptiness --></g>
    <g id="child"><rect/></g>
  </svg>)svg");
  for (const char* id : {"word", "cdata", "entity", "nbsp", "child"}) {
    SCOPED_TRACE(id);
    EXPECT_THAT(QueriedId(doc.querySelector(std::string("#") + id + ":empty")),
                testing::Eq(std::nullopt));
  }
  EXPECT_THAT(QueriedId(doc.querySelector("#spaces:empty")), Optional(testing::_));
  EXPECT_THAT(QueriedId(doc.querySelector("#comment:empty")), Optional(testing::_));
}

TEST_F(SVGElementTests, EmptySelectorRetainsGenericAndDescriptiveText) {
  auto doc = parseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="mixed">word<!-- comment --> </g>
    <g id="cdata"><![CDATA[word]]></g>
    <title id="title">word</title><desc id="desc">word</desc>
    <metadata id="metadata">word</metadata>
    <style id="style">g { opacity: .2 }</style>
  </svg>)svg");
  for (const char* id : {"mixed", "cdata", "title", "desc", "metadata", "style"}) {
    SCOPED_TRACE(id);
    EXPECT_THAT(QueriedId(doc.querySelector(std::string("#") + id + ":empty")),
                testing::Eq(std::nullopt));
  }
  doc.querySelector("#mixed")->setAttribute("class", "changed");
  EXPECT_THAT(QueriedId(doc.querySelector("#mixed:empty")), testing::Eq(std::nullopt));
  doc.querySelector("#title")->cast<SVGTitleElement>().setTextContent("");
  doc.querySelector("#desc")->cast<SVGDescElement>().setTextContent("");
  doc.querySelector("#metadata")->cast<SVGMetadataElement>().setTextContent("");
  doc.querySelector("#style")->cast<SVGStyleElement>().setContents("");
  for (const char* id : {"title", "desc", "metadata", "style"}) {
    EXPECT_THAT(QueriedId(doc.querySelector(std::string("#") + id + ":empty")),
                Optional(testing::_));
  }
}

TEST_F(SVGElementTests, EmptySelectorDoesNotCountTheUserAgentStylesheet) {
  auto doc = parseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  EXPECT_TRUE(doc.svgElement().isEmptyForSelector(nullptr));
}

TEST_F(SVGElementTests, EmptySelectorTextChangesInvalidateNonlocalStyles) {
  auto doc = parseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>
      text { opacity: .2 } text:empty { opacity: .8 }
      #parent { opacity: .4 } #parent:has(> text:empty) { opacity: .6 }
    </style>
    <g id="parent"><text id="text">word</text></g>
  </svg>)svg");
  auto text = doc.querySelector("#text")->cast<SVGTextElement>();
  auto parent = doc.querySelector("#parent").value();
  EXPECT_THAT(text.getComputedStyle().opacity.get(), Optional(.2));
  EXPECT_THAT(parent.getComputedStyle().opacity.get(), Optional(.4));
  text.setTextContent("");
  EXPECT_THAT(QueriedId(doc.querySelector("#text:empty")), Optional(testing::_));
  EXPECT_THAT(text.getComputedStyle().opacity.get(), Optional(.8));
  EXPECT_THAT(parent.getComputedStyle().opacity.get(), Optional(.6));
  text.appendText("new");
  EXPECT_THAT(QueriedId(doc.querySelector("#text:empty")), testing::Eq(std::nullopt));
  EXPECT_THAT(text.getComputedStyle().opacity.get(), Optional(.2));
  EXPECT_THAT(parent.getComputedStyle().opacity.get(), Optional(.4));
}

TEST_F(SVGElementTests, EmptySelectorTracksRawTextValueChanges) {
  auto doc = parseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>g { opacity: .2 } g:empty { opacity: .8 }</style><g id="target"/>
  </svg>)svg");
  auto target = doc.querySelector("#target").value();
  EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.8));
  auto xmlDocument = doc.xmlDocument();
  auto text = xml::XMLNode::CreateDataNode(xmlDocument, "word");
  auto node = xml::XMLNode::TryCast(target.unsafeEntityHandle()).value();
  node.appendChild(text);
  EXPECT_THAT(QueriedId(doc.querySelector("#target:empty")), testing::Eq(std::nullopt));
  EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.2));
  text.setValue(" ");
  EXPECT_THAT(QueriedId(doc.querySelector("#target:empty")), Optional(testing::_));
  EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.8));
  text.setValue("new");
  EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.2));
  node.removeChild(text);
  EXPECT_THAT(QueriedId(doc.querySelector("#target:empty")), Optional(testing::_));
}

TEST_F(SVGElementTests, EmptySelectorTracksRawTextUnderTypedElements) {
  auto doc = parseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>text:empty, title:empty { opacity: .8 } text, title { opacity: .2 }</style>
    <text id="text"/><title id="title"/>
  </svg>)svg");
  for (const char* id : {"text", "title"}) {
    SCOPED_TRACE(id);
    auto target = doc.querySelector(std::string("#") + id).value();
    auto node = xml::XMLNode::TryCast(target.unsafeEntityHandle()).value();
    auto xmlDocument = doc.xmlDocument();
    auto text = xml::XMLNode::CreateDataNode(xmlDocument, "word");
    EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.8));
    node.appendChild(text);
    EXPECT_FALSE(target.isEmptyForSelector(nullptr));
    EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.2));
    text.setValue(" ");
    EXPECT_TRUE(target.isEmptyForSelector(nullptr));
    EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.8));
    text.setValue("again");
    EXPECT_FALSE(target.isEmptyForSelector(nullptr));
    node.removeChild(text);
    EXPECT_TRUE(target.isEmptyForSelector(nullptr));
    EXPECT_THAT(target.getComputedStyle().opacity.get(), Optional(.8));
  }
}

TEST_F(SVGElementTests, EmptySelectorChargesTextInspectionToTheSharedBudget) {
  auto doc = parseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="text"/></svg>)");
  auto text = doc.querySelector("#text")->cast<SVGTextElement>();
  text.setTextContent(std::string(130, ' '));
  css::SelectorTraversalBudget budget(1);
  EXPECT_FALSE(text.isEmptyForSelector(&budget));
  EXPECT_TRUE(budget.rejected());
  EXPECT_EQ(budget.steps(), 1u);
}

TEST_F(SVGElementTests, SelectorTraversalChargesSkippedRawNodes) {
  auto doc = parseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="g"/></svg>)");
  auto g = doc.querySelector("#g").value();
  auto xmlDocument = doc.xmlDocument();
  auto node = xml::XMLNode::TryCast(g.unsafeEntityHandle()).value();
  for (int i = 0; i < 64; ++i) {
    node.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, " "));
  }
  auto rect = SVGRectElement::Create(doc);
  g.appendChild(rect);
  for (const char* query : {"g:has(> rect)", "rect:nth-child(1)", "rect:first-child"}) {
    SCOPED_TRACE(query);
    auto parsed = css::parser::SelectorParser::Parse(query);
    ASSERT_THAT(parsed, NoParseError());
    css::SelectorTraversalBudget budget(3);
    css::SelectorMatchOptions<SVGElement> options;
    options.traversalBudget = &budget;
    const SVGElement& target = std::string_view(query).starts_with("g") ? g : rect;
    EXPECT_FALSE(parsed.result().matches(target, options).matched);
    EXPECT_TRUE(budget.rejected());
    css::SelectorTraversalBudget enough(1024);
    options.traversalBudget = &enough;
    EXPECT_TRUE(parsed.result().matches(target, options).matched);
  }
}

TEST_F(SVGElementTests, QuerySelectorSharesTraversalBudgetAcrossCandidates) {
  SVGDocument document = parseSVG(R"(<svg><rect/><circle/></svg>)");
  auto maybeSelector = css::parser::SelectorParser::Parse("*");
  ASSERT_THAT(maybeSelector, NoParseError());
  css::SelectorTraversalBudget budget(1);

  EXPECT_FALSE(details::QuerySelectorSearch(maybeSelector.result(),
                                            document.svgElement().entityHandle(), budget));
  EXPECT_TRUE(budget.rejected());
}

MATCHER_P(ElementIdEq, id, "") {
  return arg.id() == id;
}

void AssignAnchorToSelf(ElementAnchor& anchor) {
  ElementAnchor& same = anchor;
  anchor = same;
}

void MoveAssignAnchorToSelf(ElementAnchor& anchor) {
  ElementAnchor& same = anchor;
  anchor = std::move(same);
}

}  // namespace

TEST_F(SVGElementTests, Equality) {
  SVGElement element1 = create();
  SVGElement element2 = create();
  EXPECT_EQ(element1, element1);
  EXPECT_EQ(element2, element2);
  EXPECT_NE(element1, element2);
}

TEST_F(SVGElementTests, Assign) {
  SVGElement element1 = create();
  SVGElement element2 = create();
  SVGElement element3 = create();
  EXPECT_NE(element1, element2);
  EXPECT_NE(element1, element3);

  element1 = element2;
  EXPECT_EQ(element1, element2);

  // Now test with a move.
  element3 = std::move(element2);
  EXPECT_EQ(element1, element3);
  EXPECT_NE(element2, element3);  // element2 should be invalid.
}

TEST_F(SVGElementTests, MovedFromElementQueriesReturnEmptyResults) {
  SVGElement element = createRect();
  SVGElement moved = std::move(element);
  ASSERT_TRUE(moved.unsafeEntityHandle().valid());
  ASSERT_FALSE(element.unsafeEntityHandle().valid());

  EXPECT_EQ(element.tryType(), std::nullopt);
  EXPECT_EQ(element.tryTagName(), std::nullopt);
  EXPECT_TRUE(element.id().empty());
  EXPECT_FALSE(element.hasAttribute("id"));
  EXPECT_EQ(element.getAttribute("id"), std::nullopt);
  EXPECT_TRUE(element.findMatchingAttributes("id").empty());
  EXPECT_TRUE(element.attributes().empty());
  EXPECT_EQ(element.firstChild(), std::nullopt);
  EXPECT_EQ(element.lastChild(), std::nullopt);
  EXPECT_EQ(element.previousSibling(), std::nullopt);
  EXPECT_EQ(element.nextSibling(), std::nullopt);
}

TEST_F(SVGElementTests, ElementAnchorHandlesEmptyAndSelfAssignment) {
  ElementAnchor empty;
  EXPECT_FALSE(empty);
  EXPECT_FALSE(empty.valid());
  EXPECT_EQ(empty.unsafeRegistry(), nullptr);
  EXPECT_FALSE(empty.unsafeResolve().valid());

  SVGRectElement rect = createRect();
  ElementAnchor anchor(rect.entityHandle());
  ASSERT_TRUE(anchor.valid());
  const Entity entity = anchor.entity();
  const std::uint32_t generation = anchor.generation();

  AssignAnchorToSelf(anchor);
  EXPECT_TRUE(anchor.valid());
  EXPECT_EQ(anchor.entity(), entity);
  EXPECT_EQ(anchor.generation(), generation);

  MoveAssignAnchorToSelf(anchor);
  EXPECT_TRUE(anchor.valid());
  EXPECT_EQ(anchor.entity(), entity);
  EXPECT_EQ(anchor.generation(), generation);
}

TEST_F(SVGElementTests, ScopedAccessExposesResolvedHandle) {
  document_.setThreadingMode(ThreadingMode::ConcurrentDom);
  SVGRectElement rect = createRect();

  const Entity rectEntity =
      rect.withReadAccess([](DocumentReadAccess& access, EntityHandle handle) {
        EXPECT_EQ(&access.registry(), handle.registry());
        return handle.entity();
      });

  const std::uint64_t initialRevision = document_.handle()->revision();
  rect.withWriteAccess([rect](DocumentWriteAccess&, EntityHandle handle) mutable {
    EXPECT_EQ(handle.entity(), rect.unsafeEntityHandle().entity());
    rect.setX(Lengthd(10));
    rect.setY(Lengthd(20));
  });

  EXPECT_EQ(document_.handle()->revision(), initialRevision + 1);
  EXPECT_EQ(rect.unsafeEntityHandle().entity(), rectEntity);
  rect.withReadAccess([rect](DocumentReadAccess&, EntityHandle) mutable {
    EXPECT_EQ(rect.x(), Lengthd(10));
    EXPECT_EQ(rect.y(), Lengthd(20));
  });
}

TEST_F(SVGElementTests, UnsafeEntityHandleNamesRawEscapeHatch) {
  SVGRectElement rect = createRect();

  EXPECT_EQ(rect.unsafeEntityHandle(), rect.entityHandle());
  EXPECT_EQ(rect.unsafeEntityHandle().registry(), &document_.unsafeRegistry());
}

TEST_F(SVGElementTests, ScopedWriteAccessAllowsExplicitRawMutationRevision) {
  SVGRectElement rect = createRect();

  const std::uint64_t initialRevision = document_.handle()->revision();
  rect.withWriteAccess([](DocumentWriteAccess& access, EntityHandle handle) {
    handle.get_or_emplace<components::DirtyFlagsComponent>().mark(
        components::DirtyFlagsComponent::RenderInstance);
    access.bumpMutationRevision();
  });

  EXPECT_EQ(document_.handle()->revision(), initialRevision + 1);
  const bool isDirty = rect.withReadAccess([](DocumentReadAccess&, EntityHandle handle) {
    const auto* dirty = handle.try_get<components::DirtyFlagsComponent>();
    return dirty != nullptr && dirty->test(components::DirtyFlagsComponent::RenderInstance);
  });
  EXPECT_TRUE(isDirty);
}

TEST_F(SVGElementTests, CastRect) {
  // Parse a simple SVG with a single rect
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="myRect" x="10" y="10" width="100" height="100" />
    </svg>
  )");

  // Ensure we have a result
  auto maybeRect = doc.querySelector("#myRect");
  ASSERT_TRUE(maybeRect.has_value());

  auto element = maybeRect.value();

  // Check isa<> for multiple types
  EXPECT_TRUE(element.isa<SVGElement>());
  EXPECT_TRUE(element.isa<SVGRectElement>());
  EXPECT_FALSE(element.isa<SVGGElement>());
  EXPECT_FALSE(element.isa<SVGUnknownElement>());

  // tryCast<>() should succeed for SVGRectElement
  {
    auto rectOptional = element.tryCast<SVGRectElement>();
    EXPECT_TRUE(rectOptional.has_value());
  }

  // tryCast<>() should fail for SVGGElement
  {
    auto gOptional = element.tryCast<SVGGElement>();
    EXPECT_FALSE(gOptional.has_value());
  }

  // cast<>() should succeed for SVGRectElement
  {
    // If the cast is not correct, an assertion will fail in debug builds.
    [[maybe_unused]] auto rectElement = element.cast<SVGRectElement>();
  }
}

TEST_F(SVGElementTests, CastGroup) {
  // Parse a simple SVG with a single group
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="myGroup"></g>
    </svg>
  )");

  // Ensure we have a result
  auto maybeGroup = doc.querySelector("#myGroup");
  ASSERT_TRUE(maybeGroup.has_value());

  auto element = maybeGroup.value();

  // Check isa<> for multiple types
  EXPECT_TRUE(element.isa<SVGElement>());
  EXPECT_TRUE(element.isa<SVGGElement>());
  EXPECT_FALSE(element.isa<SVGRectElement>());
  EXPECT_FALSE(element.isa<SVGUnknownElement>());

  // tryCast<>() should succeed for SVGGElement
  {
    auto gOptional = element.tryCast<SVGGElement>();
    EXPECT_TRUE(gOptional.has_value());
  }

  // tryCast<>() should fail for SVGRectElement
  {
    auto rectOptional = element.tryCast<SVGRectElement>();
    EXPECT_FALSE(rectOptional.has_value());
  }

  // cast<>() should succeed for SVGGElement
  [[maybe_unused]] auto groupElement = element.cast<SVGGElement>();
}

TEST_F(SVGElementTests, CastUnknown) {
  // create() returns an SVGUnknownElement::Create(document_, "unknown")
  auto element = create();
  EXPECT_EQ(element.type(), ElementType::Unknown);

  // This is definitely an SVGElement
  EXPECT_TRUE(element.isa<SVGElement>());

  // Should be recognized as an unknown
  EXPECT_TRUE(element.isa<SVGUnknownElement>());

  // A direct cast to unknown should succeed
  {
    auto unknownOpt = element.tryCast<SVGUnknownElement>();
    EXPECT_TRUE(unknownOpt.has_value());
    // Or do the hard cast
    [[maybe_unused]] auto unknownElem = element.cast<SVGUnknownElement>();
  }

  // But it's not a rect or group
  {
    auto rectOpt = element.tryCast<SVGRectElement>();
    EXPECT_FALSE(rectOpt.has_value());
    auto groupOpt = element.tryCast<SVGGElement>();
    EXPECT_FALSE(groupOpt.has_value());
  }
}

TEST_F(SVGElementTests, Id) {
  auto element = create();
  EXPECT_EQ(element.id(), "");

  element.setId("test");
  EXPECT_EQ(element.id(), "test");
  EXPECT_THAT(element.getAttribute("id"), testing::Optional(RcString("test")));

  element.setId("");
  EXPECT_EQ(element.id(), "");
  EXPECT_THAT(element.getAttribute("id"), testing::Optional(RcString("")));

  // createWithId is a helper that does the same thing
  EXPECT_EQ(createWithId("asdf").id(), "asdf");

  // Now verify setAttribute can affect the return value of \ref SVGElement::id.
  element.setAttribute("id", "abcd");
  EXPECT_EQ(element.id(), "abcd");
}

TEST_F(SVGElementTests, Type) {
  auto element = create();
  EXPECT_EQ(element.type(), ElementType::Unknown);
  EXPECT_EQ(element.tagName().toString(), "unknown");

  auto rectElement = createRect();
  EXPECT_EQ(rectElement.type(), ElementType::Rect);
  EXPECT_EQ(rectElement.tagName().toString(), "rect");
}

TEST_F(SVGElementTests, ClassName) {
  auto element = create();
  EXPECT_EQ(element.className(), "");

  element.setClassName("test");
  EXPECT_EQ(element.className(), "test");

  EXPECT_THAT(element.getAttribute("class"), testing::Optional(RcString("test")));

  // Now verify setAttribute can affect the return value of \ref SVGElement::className.
  element.setAttribute("class", "abcd");
  EXPECT_EQ(element.className(), "abcd");
}

TEST_F(SVGElementTests, ClassNameMarksStyleCascadeDirty) {
  auto element = create();
  element.setClassName("test");

  const auto* dirty = element.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(dirty, nullptr);
  EXPECT_TRUE(dirty->test(components::DirtyFlagsComponent::StyleCascade));
}

TEST_F(SVGElementTests, Style) {
  auto element = create();
  EXPECT_THAT(element.getAttribute("style"), testing::Eq(std::nullopt));

  element.setStyle("color: red");
  EXPECT_THAT(element.getAttribute("style"), testing::Optional(RcString("color: red")));
}

TEST_F(SVGElementTests, SetStyleReplacesStyleOriginPropertiesPreservingPresentationAttrs) {
  // Regression for a structured-editing prerequisite. `StyleComponent::setStyle`
  // must *replace* the prior `style=""` contribution (so declarations the
  // user removed from the source text don't linger in the ECS) while
  // preserving properties set by presentation attributes like `fill="red"`
  // - which live in the same PropertyRegistry but are tagged with a
  // distinct Specificity (FromABC(0,0,0) vs StyleAttribute()).
  auto element = create();
  auto& styleComponent = element.entityHandle().get_or_emplace<components::StyleComponent>();

  // Simulate the parse path: fill="red" lands via the presentation-
  // attribute code path, then style="stroke: green; opacity: 0.5"
  // lands via setStyle.
  auto fillResult =
      styleComponent.trySetPresentationAttribute(element.entityHandle(), "fill", "red");
  ASSERT_TRUE(fillResult.hasResult() && fillResult.result());
  styleComponent.setStyle("stroke: green; opacity: 0.5");

  EXPECT_TRUE(styleComponent.properties().fill.isSpecified());
  EXPECT_TRUE(styleComponent.properties().stroke.isSpecified());
  EXPECT_TRUE(styleComponent.properties().opacity.isSpecified());
  EXPECT_EQ(styleComponent.properties().fill.specificity, css::Specificity::FromABC(0, 0, 0));
  EXPECT_EQ(styleComponent.properties().stroke.specificity, css::Specificity::StyleAttribute());

  // Now the editor-rewrite case: user deletes `opacity` from the
  // style attribute and retypes the rest. setStyle must clear the
  // prior style-origin properties (stroke AND opacity) and then
  // re-parse the new value - but fill="red" must survive, because
  // its specificity marks it as a presentation attribute, not
  // style-origin.
  styleComponent.setStyle("stroke: blue");

  EXPECT_TRUE(styleComponent.properties().fill.isSpecified())
      << "fill presentation attribute must survive setStyle rewrite";
  EXPECT_TRUE(styleComponent.properties().stroke.isSpecified());
  EXPECT_FALSE(styleComponent.properties().opacity.isSpecified())
      << "opacity must be cleared - it was style-origin and no longer appears";
}

TEST_F(SVGElementTests, UpdateStyleMarksStyleCascadeDirty) {
  auto element = create();
  element.setStyle("fill: red");
  element.entityHandle().remove<components::DirtyFlagsComponent>();

  element.updateStyle("stroke: blue");

  const auto* dirty = element.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(dirty, nullptr);
  EXPECT_TRUE(dirty->test(components::DirtyFlagsComponent::StyleCascade));
}

TEST_F(SVGElementTests, StyleDirtyPropagatesToDescendants) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent">
        <rect id="child" width="10" height="10" />
      </g>
      <rect id="sibling" width="10" height="10" />
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(sibling.has_value());

  doc.registry().clear<components::DirtyFlagsComponent>();
  parent->setStyle("fill: red");

  const auto* parentDirty = parent->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::StyleCascade));

  const auto* childDirty = child->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(childDirty, nullptr);
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::Style));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::Paint));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::RenderInstance));

  EXPECT_EQ(sibling->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, TransformDirtyPropagatesWorldTransformToDescendants) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent">
        <rect id="child" width="10" height="10" />
      </g>
      <rect id="sibling" width="10" height="10" />
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(sibling.has_value());

  doc.registry().clear<components::DirtyFlagsComponent>();
  parent->setAttribute("transform", "translate(10 20)");

  const auto* parentDirty = parent->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::Transform));
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::WorldTransform));
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::RenderInstance));

  const auto* childDirty = child->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(childDirty, nullptr);
  EXPECT_FALSE(childDirty->test(components::DirtyFlagsComponent::Transform));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::WorldTransform));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::RenderInstance));

  EXPECT_EQ(sibling->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, TransformAttributeInvalidatesDescendantAbsoluteTransformCache) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <g id="parent">
        <rect id="child" width="10" height="10" />
      </g>
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());

  auto parentGraphics = parent->cast<SVGGraphicsElement>();
  auto childGraphics = child->cast<SVGGraphicsElement>();
  ASSERT_THAT(parentGraphics.elementFromWorld(), TransformEq(Transform2d()));
  ASSERT_THAT(childGraphics.elementFromWorld(), TransformEq(Transform2d()));

  parent->setAttribute("transform", "translate(10 20)");

  EXPECT_THAT(parentGraphics.elementFromWorld(), TransformEq(Transform2d::Translate({10.0, 20.0})));
  EXPECT_THAT(childGraphics.elementFromWorld(), TransformEq(Transform2d::Translate({10.0, 20.0})));
}

TEST_F(SVGElementTests, InheritedPresentationAttributePropagatesToDescendants) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent">
        <rect id="child" width="10" height="10" />
      </g>
      <rect id="sibling" width="10" height="10" />
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(sibling.has_value());

  doc.registry().clear<components::DirtyFlagsComponent>();
  parent->setAttribute("fill", "red");

  const auto* parentDirty = parent->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::StyleCascade));

  const auto* childDirty = child->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(childDirty, nullptr);
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::Style));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::Paint));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::RenderInstance));

  EXPECT_EQ(sibling->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, NonInheritedPresentationAttributeDoesNotPropagateToDescendants) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent">
        <rect id="child" width="10" height="10" />
      </g>
      <rect id="sibling" width="10" height="10" />
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_THAT(parent, testing::Optional(testing::_));
  ASSERT_THAT(child, testing::Optional(testing::_));
  ASSERT_THAT(sibling, testing::Optional(testing::_));

  doc.registry().clear<components::DirtyFlagsComponent>();
  parent->setAttribute("clip-path", "none");

  const auto* parentDirty = parent->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::StyleCascade));

  EXPECT_EQ(child->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
  EXPECT_EQ(sibling->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, OpacityWriteRestylesTheSubtreeButNotSiblings) {
  // A descendant may say `opacity: inherit`, so an opacity write restyles the written element's
  // subtree; elements outside it stay clean.
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent">
        <rect id="child" width="10" height="10" />
      </g>
      <rect id="sibling" width="10" height="10" />
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_THAT(parent, Optional(testing::_));
  ASSERT_THAT(child, Optional(testing::_));
  ASSERT_THAT(sibling, Optional(testing::_));

  doc.registry().clear<components::DirtyFlagsComponent>();
  parent->setAttribute("opacity", "0.5");

  const auto* parentDirty = parent->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::Style));

  const auto* childDirty = child->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(childDirty, nullptr);
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::Style));

  EXPECT_EQ(sibling->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, RemovingInheritedPresentationAttributePropagatesToDescendants) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent" fill="blue">
        <rect id="child" width="10" height="10" />
      </g>
      <rect id="sibling" width="10" height="10" />
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(sibling.has_value());

  doc.registry().clear<components::DirtyFlagsComponent>();
  parent->removeAttribute("fill");

  const auto* parentDirty = parent->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::StyleCascade));

  const auto* childDirty = child->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(childDirty, nullptr);
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::Style));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::Paint));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::RenderInstance));

  EXPECT_EQ(sibling->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, RemovingTransformPropagatesWorldTransformToDescendants) {
  auto doc = parseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent" transform="translate(10 20)">
        <rect id="child" width="10" height="10" />
      </g>
      <rect id="sibling" width="10" height="10" />
    </svg>
  )svg");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(sibling.has_value());

  doc.registry().clear<components::DirtyFlagsComponent>();
  parent->removeAttribute("transform");

  const auto* parentDirty = parent->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::Transform));
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::WorldTransform));
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::RenderInstance));

  const auto* childDirty = child->entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(childDirty, nullptr);
  EXPECT_FALSE(childDirty->test(components::DirtyFlagsComponent::Transform));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::WorldTransform));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::RenderInstance));

  EXPECT_EQ(sibling->entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, GeometryPresentationAttributeMarksShapeDirty) {
  auto rect = createRect();
  rect.setAttribute("x", "10");

  const auto* dirty = rect.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(dirty, nullptr);
  EXPECT_TRUE(dirty->test(components::DirtyFlagsComponent::Shape));
  EXPECT_TRUE(dirty->test(components::DirtyFlagsComponent::StyleCascade));
}

TEST_F(SVGElementTests, InheritedStyleChangeRecomputesDescendantStyle) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent" fill="blue">
        <rect id="child" width="10" height="10" />
      </g>
    </svg>
  )");

  auto parent = doc.querySelector("#parent");
  auto child = doc.querySelector("#child");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());

  components::StyleSystem styleSystem;
  {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    styleSystem.computeAllStyles(doc.registry(), disabledSink);
  }

  const auto* initialComputed = child->entityHandle().try_get<components::ComputedStyleComponent>();
  ASSERT_NE(initialComputed, nullptr);
  ASSERT_THAT(initialComputed->properties(), testing::NotNull());
  EXPECT_EQ(initialComputed->properties()->fill.get().value(),
            PaintServer::Solid(css::Color(css::RGBA::RGB(0, 0, 255))));

  parent->setAttribute("fill", "red");

  EXPECT_EQ(child->entityHandle().try_get<components::ComputedStyleComponent>(), nullptr);

  {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    styleSystem.computeAllStyles(doc.registry(), disabledSink);
  }

  const auto* updatedComputed = child->entityHandle().try_get<components::ComputedStyleComponent>();
  ASSERT_NE(updatedComputed, nullptr);
  ASSERT_THAT(updatedComputed->properties(), testing::NotNull());
  EXPECT_EQ(updatedComputed->properties()->fill.get().value(),
            PaintServer::Solid(css::Color(css::RGBA::RGB(255, 0, 0))));
}

TEST_F(SVGElementTests, SelectiveStyleRecomputeSkipsCleanSiblingsAfterFirstBuild) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="target" width="10" height="10" fill="red" />
      <rect id="sibling" width="10" height="10" fill="blue" />
    </svg>
  )");

  auto target = doc.querySelector("#target");
  auto sibling = doc.querySelector("#sibling");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(sibling.has_value());

  components::StyleSystem styleSystem;
  {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    styleSystem.computeAllStyles(doc.registry(), disabledSink);
  }

  if (!doc.registry().ctx().contains<components::RenderTreeState>()) {
    doc.registry().ctx().emplace<components::RenderTreeState>();
  }
  auto& renderState = doc.registry().ctx().get<components::RenderTreeState>();
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;

  auto* siblingComputed = sibling->entityHandle().try_get<components::ComputedStyleComponent>();
  ASSERT_NE(siblingComputed, nullptr);
  ASSERT_THAT(siblingComputed->properties(), testing::NotNull());

  // Stored records are immutable; mark the sibling by replacing its record with an edited copy.
  auto marked = std::make_shared<components::ComputedStyle>(*siblingComputed->style);
  marked->properties.fill.set(PaintServer::Solid(css::Color(css::RGBA::RGB(0, 255, 0))),
                              css::Specificity::Override());
  siblingComputed->style = std::move(marked);

  target->entityHandle().get_or_emplace<components::StyleComponent>().editProperties(
      [&](PropertyRegistry& properties) {
        properties.opacity.set(0.5, css::Specificity::Override());
      });
  components::StyleSystem().invalidateComputed(target->entityHandle());
  target->entityHandle().get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::Style);

  {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    styleSystem.computeAllStyles(doc.registry(), disabledSink);
  }

  const auto* targetComputed = target->entityHandle().try_get<components::ComputedStyleComponent>();
  ASSERT_NE(targetComputed, nullptr);
  ASSERT_THAT(targetComputed->properties(), testing::NotNull());
  EXPECT_DOUBLE_EQ(targetComputed->properties()->opacity.get().value(), 0.5);

  siblingComputed = sibling->entityHandle().try_get<components::ComputedStyleComponent>();
  ASSERT_NE(siblingComputed, nullptr);
  ASSERT_THAT(siblingComputed->properties(), testing::NotNull());
  EXPECT_EQ(siblingComputed->properties()->fill.get().value(),
            PaintServer::Solid(css::Color(css::RGBA::RGB(0, 255, 0))));
}

TEST_F(SVGElementTests, ClassMutationInvalidatesFollowingSelectorSubject) {
  auto doc = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        .trigger + rect { fill: blue; }
      </style>
      <rect id="first" class="trigger" width="10" height="10" />
      <rect id="second" width="10" height="10" />
    </svg>
  )");

  auto first = doc.querySelector("#first");
  auto second = doc.querySelector("#second");
  ASSERT_THAT(first, Optional(testing::_));
  ASSERT_THAT(second, Optional(testing::_));

  components::StyleSystem styleSystem;
  {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    styleSystem.computeAllStyles(doc.registry(), disabledSink);
  }

  if (!doc.registry().ctx().contains<components::RenderTreeState>()) {
    doc.registry().ctx().emplace<components::RenderTreeState>();
  }
  auto& renderState = doc.registry().ctx().get<components::RenderTreeState>();
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;

  const auto* initialComputed =
      second->entityHandle().try_get<components::ComputedStyleComponent>();
  ASSERT_THAT(initialComputed, testing::NotNull());
  ASSERT_THAT(initialComputed->properties(), testing::NotNull());
  EXPECT_EQ(initialComputed->properties()->fill.get().value(),
            PaintServer::Solid(css::Color(css::RGBA::RGB(0, 0, 255))));

  first->setClassName("");
  EXPECT_FALSE(renderState.needsFullStyleRecompute);
  EXPECT_THAT(second->entityHandle().try_get<components::ComputedStyleComponent>(),
              testing::IsNull());

  {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    styleSystem.computeAllStyles(doc.registry(), disabledSink);
  }

  const auto* updatedComputed =
      second->entityHandle().try_get<components::ComputedStyleComponent>();
  ASSERT_THAT(updatedComputed, testing::NotNull());
  ASSERT_THAT(updatedComputed->properties(), testing::NotNull());
  EXPECT_EQ(updatedComputed->properties()->fill.get().value(),
            PaintServer::Solid(css::Color(css::RGBA::RGB(0, 0, 0))));
}

TEST_F(SVGElementTests, Attributes) {
  auto element = create();
  EXPECT_THAT(element.getAttribute("foo"), testing::Eq(std::nullopt));
  EXPECT_FALSE(element.hasAttribute("foo"));

  element.setAttribute("foo", "bar");
  EXPECT_THAT(element.getAttribute("foo"), testing::Optional(RcString("bar")));
  EXPECT_TRUE(element.hasAttribute("foo"));

  element.removeAttribute("foo");
  EXPECT_THAT(element.getAttribute("foo"), testing::Eq(std::nullopt));
  EXPECT_FALSE(element.hasAttribute("foo"));
}

TEST_F(SVGElementTests, AppendChildMarksParentAndChildDirty) {
  auto parent = create();
  auto child = create();

  parent.appendChild(child);

  const auto* parentDirty = parent.entityHandle().try_get<components::DirtyFlagsComponent>();
  const auto* childDirty = child.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  ASSERT_NE(childDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::All));
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::All));
}

TEST_F(SVGElementTests, AppendChildMarksInsertedSubtreeDirty) {
  auto parent = create();
  auto child = create();
  auto grandchild = create();
  child.appendChild(grandchild);

  child.entityHandle().remove<components::DirtyFlagsComponent>();
  grandchild.entityHandle().remove<components::DirtyFlagsComponent>();

  parent.appendChild(child);

  const auto* childDirty = child.entityHandle().try_get<components::DirtyFlagsComponent>();
  const auto* grandchildDirty =
      grandchild.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(childDirty, nullptr);
  ASSERT_NE(grandchildDirty, nullptr);
  EXPECT_TRUE(childDirty->test(components::DirtyFlagsComponent::All));
  EXPECT_TRUE(grandchildDirty->test(components::DirtyFlagsComponent::All));
}

TEST_F(SVGElementTests, InsertBeforeMarksParentAndInsertedChildDirty) {
  auto parent = create();
  auto first = create();
  auto inserted = create();
  parent.appendChild(first);
  parent.entityHandle().remove<components::DirtyFlagsComponent>();
  first.entityHandle().remove<components::DirtyFlagsComponent>();

  parent.insertBefore(inserted, first);

  const auto* parentDirty = parent.entityHandle().try_get<components::DirtyFlagsComponent>();
  const auto* insertedDirty = inserted.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  ASSERT_NE(insertedDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::All));
  EXPECT_TRUE(insertedDirty->test(components::DirtyFlagsComponent::All));
  EXPECT_EQ(first.entityHandle().try_get<components::DirtyFlagsComponent>(), nullptr);
}

TEST_F(SVGElementTests, ReplaceChildMarksParentAndReplacementDirty) {
  auto parent = create();
  auto oldChild = create();
  auto newChild = create();
  parent.appendChild(oldChild);
  parent.entityHandle().remove<components::DirtyFlagsComponent>();
  oldChild.entityHandle().remove<components::DirtyFlagsComponent>();

  parent.replaceChild(newChild, oldChild);

  const auto* parentDirty = parent.entityHandle().try_get<components::DirtyFlagsComponent>();
  const auto* newChildDirty = newChild.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  ASSERT_NE(newChildDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::All));
  EXPECT_TRUE(newChildDirty->test(components::DirtyFlagsComponent::All));
}

TEST_F(SVGElementTests, RemoveChildMarksParentDirty) {
  auto parent = create();
  auto child = create();
  parent.appendChild(child);
  parent.entityHandle().remove<components::DirtyFlagsComponent>();
  child.entityHandle().remove<components::DirtyFlagsComponent>();

  parent.removeChild(child);

  const auto* parentDirty = parent.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::All));
}

TEST_F(SVGElementTests, RemoveMarksParentDirty) {
  auto parent = create();
  auto child = create();
  parent.appendChild(child);
  parent.entityHandle().remove<components::DirtyFlagsComponent>();
  child.entityHandle().remove<components::DirtyFlagsComponent>();

  child.remove();

  const auto* parentDirty = parent.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_NE(parentDirty, nullptr);
  EXPECT_TRUE(parentDirty->test(components::DirtyFlagsComponent::All));
}

TEST_F(SVGElementTests, PresentationProbeUnknownNameDoesNotConstructStyle) {
  auto element = create();
  ASSERT_FALSE(element.entityHandle().all_of<components::StyleComponent>());
  EXPECT_THAT(element.trySetPresentationAttribute("custom-geometry-note", "15"),
              ParseResultIs(false));
  EXPECT_THAT(element.getAttribute("custom-geometry-note"), testing::Eq(std::nullopt));
  EXPECT_FALSE(element.entityHandle().all_of<components::StyleComponent>());
}

TEST_F(SVGElementTests, PresentationProbeCustomXmlAttributeKeepsDataWithoutStyle) {
  auto element = create();
  ASSERT_FALSE(element.entityHandle().all_of<components::StyleComponent>());
  element.setAttribute("data-custom", "17");
  EXPECT_THAT(element.getAttribute("data-custom"), Optional(RcString("17")));
  auto selector = css::parser::SelectorParser::Parse("[data-custom='17']");
  ASSERT_THAT(selector, ParseResultIs(testing::_));
  css::SelectorMatchOptions<SVGElement> options;
  const SVGElement& target = element;
  EXPECT_TRUE(selector.result().matches(target, options).matched);
  EXPECT_FALSE(element.entityHandle().all_of<components::StyleComponent>());
}

TEST_F(SVGElementTests, PresentationProbeRetainsGeometryFallbackAndDirtyFlags) {
  auto rect = createRect();
  EXPECT_THAT(rect.trySetPresentationAttribute("x", "15"), ParseResultIs(true));
  EXPECT_THAT(rect.trySetPresentationAttribute("width", "30"), ParseResultIs(true));
  EXPECT_THAT(rect.x(), LengthIs(15, Lengthd::Unit::None));
  EXPECT_THAT(rect.width(), LengthIs(30, Lengthd::Unit::None));
  EXPECT_THAT(rect.getAttribute("x"), Optional(RcString("15")));
  const auto* dirty = rect.entityHandle().try_get<components::DirtyFlagsComponent>();
  ASSERT_THAT(dirty, testing::NotNull());
  EXPECT_TRUE(dirty->test(components::DirtyFlagsComponent::Shape));
  EXPECT_TRUE(dirty->test(components::DirtyFlagsComponent::StyleCascade));
}

TEST_F(SVGElementTests, PresentationAttributeOnlyInTheDomIsWrittenToSource) {
  auto document = parseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect/></svg>)");
  SVGElement rect = document.querySelector("rect").value();
  xml::XMLNode::TryCast(rect.entityHandle())->setAttribute("fill", "red");
  EXPECT_THAT(rect.trySetPresentationAttribute("fill", "blue"), ParseResultIs(true));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(RcString("blue")));
  EXPECT_EQ(document.source(),
            R"(<svg xmlns="http://www.w3.org/2000/svg"><rect fill="blue"/></svg>)");
}

TEST_F(SVGElementTests, PresentationProbeTransformRetainsSelectorInvalidation) {
  auto document = parseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>rect { fill: blue; } [transform] { fill: red; }</style><rect id="target"/>
  </svg>)svg");
  auto element = document.querySelector("#target");
  ASSERT_THAT(element, Optional(testing::_));
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  components::StyleSystem styles;
  styles.computeAllStyles(document.registry(), warnings);
  if (!document.registry().ctx().contains<components::RenderTreeState>()) {
    document.registry().ctx().emplace<components::RenderTreeState>();
  }
  auto& renderState = document.registry().ctx().get<components::RenderTreeState>();
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
  EXPECT_THAT(element->getComputedStyle().fill.get(),
              Optional(PaintServer::Solid(css::Color(css::RGBA::RGB(0, 0, 255)))));
  EXPECT_THAT(element->trySetPresentationAttribute("transform", "translate(7 9)"),
              ParseResultIs(true));
  EXPECT_THAT(element->getAttribute("transform"), Optional(RcString("translate(7 9)")));
  EXPECT_FALSE(renderState.needsFullStyleRecompute);
  EXPECT_THAT(element->entityHandle().try_get<components::ComputedStyleComponent>(),
              testing::IsNull());
  styles.computeAllStyles(document.registry(), warnings);
  EXPECT_THAT(element->getComputedStyle().fill.get(),
              Optional(PaintServer::Solid(css::Color(css::RGBA::RGB(255, 0, 0)))));
}

TEST_F(SVGElementTests, PresentationProbeGradientTransformRetainsAuthoredName) {
  auto gradient = SVGLinearGradientElement::Create(document_);
  EXPECT_THAT(gradient.trySetPresentationAttribute("gradientTransform", "translate(7 9)"),
              ParseResultIs(true));
  EXPECT_THAT(gradient.gradientTransform(), TransformEq(Transform2d::Translate({7, 9})));
  EXPECT_THAT(gradient.getAttribute("gradientTransform"), Optional(RcString("translate(7 9)")));
  EXPECT_THAT(gradient.getAttribute("transform"), testing::Eq(std::nullopt));
}

TEST_F(SVGElementTests, PresentationProbePatternTransformRetainsAuthoredName) {
  auto pattern = SVGPatternElement::Create(document_);
  EXPECT_THAT(pattern.trySetPresentationAttribute("patternTransform", "translate(7 9)"),
              ParseResultIs(true));
  EXPECT_THAT(pattern.patternTransform(), TransformEq(Transform2d::Translate({7, 9})));
  EXPECT_THAT(pattern.getAttribute("patternTransform"), Optional(RcString("translate(7 9)")));
  EXPECT_THAT(pattern.getAttribute("transform"), testing::Eq(std::nullopt));
}

/// Requires one \p Component to allocate a bounded first page: every document registry, including
/// each externally referenced one, holds at least one page of every component it uses.
template <typename Component>
void ExpectBoundedInitialStorage() {
  Registry registry;
  const Entity entity = registry.create();
  registry.emplace<Component>(entity);
  const Registry& readOnly = registry;
  const auto* storage = readOnly.storage<Component>();
  ASSERT_THAT(storage, testing::NotNull());
  EXPECT_EQ(storage->size(), 1u);
  EXPECT_LE(storage->capacity() * sizeof(Component), 512u * 1024u);
  testing::Test::RecordProperty("component_bytes", std::to_string(sizeof(Component)));
  testing::Test::RecordProperty("allocated_slots", std::to_string(storage->capacity()));
}

TEST_F(SVGElementTests, StyleStorageSmallPageHasBoundedInitialAllocation) {
  ExpectBoundedInitialStorage<components::StyleComponent>();
}

TEST_F(SVGElementTests, ComputedStyleStorageSmallPageHasBoundedInitialAllocation) {
  ExpectBoundedInitialStorage<components::ComputedStyleComponent>();
}

// Computed styles are stored in 64-entry pages, so a document with a few elements, such as a
// sprite sheet or an icon, allocates 64 slots rather than a full default page.
TEST_F(SVGElementTests, ComputedStyleStorageUsesSixtyFourEntryPages) {
  EXPECT_EQ(entt::component_traits<components::ComputedStyleComponent>::page_size, 64u);
  Registry registry;
  registry.emplace<components::ComputedStyleComponent>(registry.create());
  const Registry& readOnly = registry;
  const auto* storage = readOnly.storage<components::ComputedStyleComponent>();
  ASSERT_THAT(storage, testing::NotNull());
  EXPECT_EQ(storage->capacity(), 64u);
}

// Growing past several pages keeps every computed style at its address with its value, and the
// storage still visits each entity once.
TEST_F(SVGElementTests, ComputedStyleStorageGrowthKeepsComponentAddressesAndValues) {
  Registry registry;
  constexpr size_t kPage = entt::component_traits<components::ComputedStyleComponent>::page_size;
  std::vector<std::pair<Entity, const components::ComputedStyleComponent*>> retained;
  for (size_t index = 0; index < kPage * 2 + 1; ++index) {
    const Entity entity = registry.create();
    auto& style = registry.emplace<components::ComputedStyleComponent>(entity);
    auto record = std::make_shared<components::ComputedStyle>();
    record->properties.overflowWrap.set(
        index % 2 == 0 ? OverflowWrap::Anywhere : OverflowWrap::Normal, css::Specificity());
    style.style = std::move(record);
    retained.emplace_back(entity, &style);
  }
  const Registry& readOnly = registry;
  const auto* storage = readOnly.storage<components::ComputedStyleComponent>();
  ASSERT_THAT(storage, testing::NotNull());
  EXPECT_EQ(storage->capacity(), kPage * 3);
  EXPECT_EQ(storage->size(), retained.size());
  for (size_t index = 0; index < retained.size(); ++index) {
    const auto* current =
        registry.try_get<components::ComputedStyleComponent>(retained[index].first);
    ASSERT_THAT(current, testing::Eq(retained[index].second));
    ASSERT_THAT(current->properties(), testing::NotNull());
    EXPECT_THAT(current->properties()->overflowWrap.get(),
                Optional(index % 2 == 0 ? OverflowWrap::Anywhere : OverflowWrap::Normal));
  }
  std::vector<Entity> visited;
  for (const auto& [entity, style] :
       readOnly.view<const components::ComputedStyleComponent>().each()) {
    visited.push_back(entity);
  }
  std::vector<Entity> expected;
  for (const auto& [entity, style] : retained) {
    expected.push_back(entity);
  }
  EXPECT_THAT(visited, testing::UnorderedElementsAreArray(expected));
}

TEST_F(SVGElementTests, StyleStorageGrowthKeepsComponentAddressesAndValues) {
  Registry registry;
  constexpr size_t kPage = entt::component_traits<components::StyleComponent>::page_size;
  std::vector<std::pair<Entity, const components::StyleComponent*>> retained;
  for (size_t index = 0; index < kPage * 2 + 1; ++index) {
    const Entity entity = registry.create();
    auto& style = registry.emplace<components::StyleComponent>(entity);
    style.editProperties([&](PropertyRegistry& properties) {
      properties.overflowWrap.set(index % 2 == 0 ? OverflowWrap::Anywhere : OverflowWrap::Normal,
                                  css::Specificity());
    });
    retained.emplace_back(entity, &style);
  }
  const Registry& readOnly = registry;
  const auto* storage = readOnly.storage<components::StyleComponent>();
  ASSERT_THAT(storage, testing::NotNull());
  EXPECT_GT(storage->capacity(), kPage);
  EXPECT_EQ(storage->size(), retained.size());
  for (size_t index = 0; index < retained.size(); ++index) {
    const auto* current = registry.try_get<components::StyleComponent>(retained[index].first);
    ASSERT_THAT(current, testing::Eq(retained[index].second));
    EXPECT_THAT(current->properties().overflowWrap.get(),
                Optional(index % 2 == 0 ? OverflowWrap::Anywhere : OverflowWrap::Normal));
  }
  testing::Test::RecordProperty("page_slots", std::to_string(kPage));
  testing::Test::RecordProperty("used_slots", std::to_string(storage->size()));
  testing::Test::RecordProperty("allocated_slots", std::to_string(storage->capacity()));
}

TEST_F(SVGElementTests, TrySetPresentationAttribute) {
  // Create a fresh element (SVGUnknownElement by default in create()).
  auto element = create();

  // 1) Test a known/valid presentation attribute that parses successfully.
  {
    auto result = element.trySetPresentationAttribute("fill", "red");
    EXPECT_THAT(result, ParseResultIs(true));

    // Now confirm that the attribute is indeed set.
    EXPECT_THAT(element.getAttribute("fill"), testing::Optional(RcString("red")));
  }

  // 2) Test a known presentation attribute that fails to parse (e.g. invalid color).
  {
    auto result = element.trySetPresentationAttribute("fill", "this-is-not-a-valid-color");
    EXPECT_THAT(result, ParseErrorIs("Invalid paint server"));

    // Because it failed, it should not be stored and the previous 'fill' value remains.
    EXPECT_THAT(element.getAttribute("fill"), testing::Optional(RcString("red")));
  }

  // 3) Test an attribute name that is not recognized as a presentation attribute.
  {
    auto result = element.trySetPresentationAttribute("fancyNonExistentAttr", "1px");
    // Expect no parse error, but the returned bool is false indicating
    // "not a valid presentation attribute for this element."
    EXPECT_THAT(result, ParseResultIs(false));

    // This means it's not stored as a presentation attribute.
    EXPECT_THAT(element.getAttribute("fancyNonExistentAttr"), testing::Eq(std::nullopt));
  }
}

TEST_F(SVGElementTests, RemoveAttributeUndoesTrySetPresentationAttributeOnParsedDocument) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g fill="red"><rect id="t" fill="blue"/></g></svg>)",
      warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  std::optional<SVGElement> maybeRect = document.querySelector("#t");
  ASSERT_TRUE(maybeRect.has_value());
  SVGElement rect = *maybeRect;

  const auto computedFill = [&]() { return rect.getComputedStyle().fill.get(); };
  const PaintServer kBlue(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));
  const PaintServer kRed(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))));

  // Initial parsed fill is blue.
  EXPECT_THAT(computedFill(), Optional(kBlue));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(RcString("blue")));

  // 1) Remove initial fill -> inherits red from <g>.
  rect.removeAttribute("fill");
  EXPECT_THAT(computedFill(), Optional(kRed));
  EXPECT_EQ(rect.getAttribute("fill"), std::nullopt);
  EXPECT_EQ(document.source(),
            R"(<svg xmlns="http://www.w3.org/2000/svg"><g fill="red"><rect id="t"/></g></svg>)");

  // 2) Re-set fill with trySetPresentationAttribute -> updates both computed style and source.
  EXPECT_THAT(rect.trySetPresentationAttribute("fill", "blue"), ParseResultIs(true));
  EXPECT_THAT(computedFill(), Optional(kBlue));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(RcString("blue")));
  EXPECT_EQ(
      document.source(),
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g fill="red"><rect id="t" fill="blue"/></g></svg>)");

  // 3) Second removeAttribute must undo trySetPresentationAttribute and inherit red again.
  rect.removeAttribute("fill");
  EXPECT_THAT(computedFill(), Optional(kRed));
  EXPECT_EQ(rect.getAttribute("fill"), std::nullopt);
  EXPECT_EQ(document.source(),
            R"(<svg xmlns="http://www.w3.org/2000/svg"><g fill="red"><rect id="t"/></g></svg>)");

  // 4) Setting a presentation attribute never present in source, updating it, rejecting an invalid
  //    value cleanly, and removing it all keep source and DOM coherent.
  EXPECT_THAT(rect.trySetPresentationAttribute("stroke", "lime"), ParseResultIs(true));
  EXPECT_THAT(rect.getAttribute("stroke"), Optional(RcString("lime")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(stroke="lime")"));

  EXPECT_THAT(rect.trySetPresentationAttribute("stroke", "green"), ParseResultIs(true));
  EXPECT_THAT(rect.getAttribute("stroke"), Optional(RcString("green")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(stroke="green")"));

  EXPECT_THAT(rect.trySetPresentationAttribute("stroke", "not-a-color"),
              ParseErrorIs("Invalid paint server"));
  EXPECT_THAT(rect.getAttribute("stroke"), Optional(RcString("green")));
  EXPECT_THAT(document.source(), testing::HasSubstr(R"(stroke="green")"));

  EXPECT_THAT(rect.trySetPresentationAttribute("unknown-attr", "12"), ParseResultIs(false));
  EXPECT_EQ(rect.getAttribute("unknown-attr"), std::nullopt);
  EXPECT_THAT(document.source(), testing::Not(testing::HasSubstr("unknown-attr")));

  rect.removeAttribute("stroke");
  EXPECT_EQ(rect.getAttribute("stroke"), std::nullopt);
  EXPECT_EQ(document.source(),
            R"(<svg xmlns="http://www.w3.org/2000/svg"><g fill="red"><rect id="t"/></g></svg>)");
}

// Basic tests for each function, extensive coverage exists in tree_component_tests.cc
TEST_F(SVGElementTests, TreeOperations) {
  auto root = create();
  auto child1 = create();
  auto child2 = create();
  auto child3 = create();

  root.insertBefore(child1, std::nullopt);
  EXPECT_THAT(children(root), ElementsAre(child1));
  EXPECT_THAT(child1.parentElement(), Optional(root));

  root.insertBefore(child2, child1);
  EXPECT_THAT(children(root), ElementsAre(child2, child1));

  root.appendChild(child3);
  EXPECT_THAT(children(root), ElementsAre(child2, child1, child3));

  auto child4 = create();
  root.replaceChild(child4, child3);
  EXPECT_THAT(children(root), ElementsAre(child2, child1, child4));

  root.removeChild(child1);
  EXPECT_THAT(children(root), ElementsAre(child2, child4));

  child2.remove();
  EXPECT_THAT(children(root), ElementsAre(child4));

  EXPECT_EQ(root.ownerDocument(), document_);
  EXPECT_EQ(child1.ownerDocument(), document_);
  EXPECT_EQ(child2.ownerDocument(), document_);
  EXPECT_EQ(child3.ownerDocument(), document_);
  EXPECT_EQ(child4.ownerDocument(), document_);
}

TEST_F(SVGElementTests, Transform) {
  auto element = create();
  element.setStyle("transform: translate(1px, 2px)");

  EXPECT_THAT(element.transform(), TransformIs(1, 0, 0, 1, 1, 2));
}

TEST_F(SVGElementTests, SetTransformDirectly) {
  auto element = create();
  element.setTransform(Transform2d::Translate({3, 4}));

  EXPECT_THAT(element.transform(), TransformEq(Transform2d::Translate({3, 4})));
}

TEST_F(SVGElementTests, AbsoluteTransform) {
  auto document = parseSVG(R"-(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect id="rect1" x="10" y="10" width="100" height="100" transform="translate(10 20)" />
      <g transform="scale(2)">
        <rect id="rect2" x="10" y="10" width="100" height="100" transform="translate(-10 -20)" />
      </g>
    </svg>
    )-");

  auto rect1 = document.querySelector("#rect1").value().cast<SVGRectElement>();
  EXPECT_THAT(rect1.elementFromWorld(), TransformEq(Transform2d::Translate({10, 20})));

  auto rect2 = document.querySelector("#rect2").value().cast<SVGRectElement>();
  EXPECT_THAT(rect2.elementFromWorld(),
              TransformEq(Transform2d::Translate({-10, -20}) * Transform2d::Scale({2, 2})));
}

TEST_F(SVGElementTests, QuerySelector) {
  {
    auto document = parseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <rect id="rect1" x="10" y="10" width="100" height="100" />
        <rect id="rect2" x="10" y="10" width="100" height="100" />
      </svg>
    )");

    auto element = document.svgElement();

    EXPECT_THAT(element.querySelector("rect"), Optional(ElementIdEq("rect1")));
    EXPECT_THAT(element.querySelector("#rect2"), Optional(ElementIdEq("rect2")));
    EXPECT_THAT(element.querySelector("svg > :nth-child(2)"), Optional(ElementIdEq("rect2")));
    EXPECT_THAT(element.querySelector("does-not-exist"), testing::Eq(std::nullopt));
  }

  // Validate `:scope`
  {
    auto document = parseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <rect id="rect1" x="10" y="10" width="100" height="100" />
        <rect id="rect2" x="10" y="10" width="100" height="100" />
        <g>
          <rect id="rect3" x="10" y="10" width="100" height="100" />
          <rect id="rect4" x="10" y="10" width="100" height="100" />
        </g>
      </svg>
    )");

    auto svgElement = document.svgElement();
    auto gElement = svgElement.querySelector("g");
    ASSERT_THAT(gElement, testing::Ne(std::nullopt));
    EXPECT_EQ(gElement->type(), ElementType::G);

    auto gScopeResult = gElement->querySelector(":scope > rect");
    EXPECT_THAT(gScopeResult, Optional(ElementIdEq("rect3")));
    EXPECT_THAT(gScopeResult->type(), ElementType::Rect);

    auto svgScopeResult = svgElement.querySelector(":scope > rect");
    EXPECT_THAT(svgScopeResult, Optional(ElementIdEq("rect1")));
    EXPECT_THAT(svgScopeResult->type(), ElementType::Rect);
  }
}

TEST_F(SVGElementTests, TraversalSkipsShadowRootsBetweenAuthoredChildren) {
  auto host = create();
  // Give these synthetic shadow roots an element type to exercise the defensive checks.
  auto firstShadow = createWithId("shadow-first");
  auto middleShadow = createWithId("shadow-middle");
  auto lastShadow = createWithId("shadow-last");
  auto label = createWithId("label");
  auto description = createWithId("description");

  host.appendChild(firstShadow);
  host.appendChild(label);
  host.appendChild(middleShadow);
  host.appendChild(description);
  host.appendChild(lastShadow);

  auto& registry = document_.registry();
  const Entity hostEntity = host.unsafeEntityHandle().entity();
  registry.emplace<components::ShadowTreeComponent>(hostEntity);
  for (const SVGElement& shadow : {firstShadow, middleShadow, lastShadow}) {
    registry.emplace<components::ShadowTreeRootComponent>(shadow.unsafeEntityHandle().entity(),
                                                          hostEntity);
  }

  EXPECT_THAT(children(host), ElementsAre(ElementIdEq("label"), ElementIdEq("description")));
  EXPECT_THAT(QueriedId(label.previousSibling()), testing::Eq(std::nullopt));
  EXPECT_THAT(QueriedId(description.nextSibling()), testing::Eq(std::nullopt));
  EXPECT_THAT(QueriedId(host.querySelector("#shadow-middle")), testing::Eq(std::nullopt));
  EXPECT_THAT(host.querySelector("#description"), Optional(ElementIdEq("description")));
}

TEST_F(SVGElementTests, TraversalSkipsXmlTextNodes) {
  auto document = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <rect id="rect1" x="10" y="10" width="10" height="10" />
      <text id="label" x="20" y="20">hello<tspan id="span">world</tspan>tail</text>
      <circle id="circle" cx="40" cy="40" r="5" />
    </svg>
  )");

  auto svgElement = document.svgElement();
  EXPECT_THAT(children(svgElement),
              ElementsAre(ElementIdEq("rect1"), ElementIdEq("label"), ElementIdEq("circle")));

  auto label = document.querySelector("#label");
  ASSERT_THAT(label, testing::Ne(std::nullopt));
  std::optional<SVGElement> span = label->firstChild();
  ASSERT_THAT(span, Optional(ElementIdEq("span")));
  EXPECT_THAT(label->lastChild(), Optional(ElementIdEq("span")));
  EXPECT_THAT(span->nextSibling(), testing::Eq(std::nullopt));
  EXPECT_THAT(span->previousSibling(), testing::Eq(std::nullopt));
}

TEST_F(SVGElementTests, TraversalSkipsCommentsAndCDataNodes) {
  auto document = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
      <!-- before -->
      <![CDATA[ignored]]>
      <rect id="a"/>
      <!-- middle -->
      <rect id="b"/>
      <![CDATA[ignored too]]>
    </svg>
  )");

  SVGElement root = document.svgElement();
  ASSERT_THAT(root.firstChild(), Optional(ElementIdEq("a")));
  ASSERT_THAT(root.lastChild(), Optional(ElementIdEq("b")));

  SVGElement a = root.firstChild().value();
  SVGElement b = root.lastChild().value();
  ASSERT_THAT(a.nextSibling(), Optional(ElementIdEq("b")));
  ASSERT_THAT(b.previousSibling(), Optional(ElementIdEq("a")));
  EXPECT_THAT(a.previousSibling(), testing::Eq(std::nullopt));
  EXPECT_THAT(b.nextSibling(), testing::Eq(std::nullopt));
}

TEST_F(SVGElementTests, IsKnownType) {
  auto unknown = create();  // by default "unknown" from create()
  EXPECT_FALSE(unknown.isKnownType());
  EXPECT_EQ(unknown.type(), ElementType::Unknown);

  auto rect = createRect();
  EXPECT_TRUE(rect.isKnownType());
  EXPECT_EQ(rect.type(), ElementType::Rect);
}

TEST_F(SVGElementTests, OptionalTypeAndTagNameHandleMissingComponents) {
  SVGElement element = createRect();
  EXPECT_THAT(element.tryType(), Optional(ElementType::Rect));
  ASSERT_THAT(element.tryTagName(), testing::Ne(std::nullopt));
  EXPECT_EQ(element.tryTagName()->name, "rect");

  element.entityHandle().remove<components::ElementTypeComponent>();
  EXPECT_THAT(element.tryType(), testing::Eq(std::nullopt));

  element.entityHandle().remove<::donner::components::TreeComponent>();
  EXPECT_THAT(element.tryTagName(), testing::Eq(std::nullopt));
}

TEST_F(SVGElementTests, IsKnownTypeWhenParsed) {
  auto rectDocument = parseSVG(R"(<svg><rect id="myRect" /></svg>)");

  auto maybeRectFromTree = rectDocument.svgElement().firstChild();
  ASSERT_TRUE(maybeRectFromTree.has_value());
  EXPECT_TRUE(maybeRectFromTree->isKnownType());  // <rect> is recognized as known
  EXPECT_EQ(maybeRectFromTree->type(), ElementType::Rect);

  auto maybeRectQuery = rectDocument.querySelector("#myRect");
  ASSERT_TRUE(maybeRectQuery.has_value());
  EXPECT_TRUE(maybeRectQuery->isKnownType());  // <rect> is recognized as known
  EXPECT_EQ(maybeRectQuery->type(), ElementType::Rect);

  EXPECT_EQ(maybeRectFromTree, maybeRectQuery);
}

TEST_F(SVGElementTests, EntityHandle) {
  // Test that entityHandle() returns a valid ECS handle
  auto element = create();
  auto handle = element.entityHandle();
  // Just basic checks: handle should not be null and should be the same when retrieved again
  EXPECT_TRUE(handle.valid());

  auto handle2 = element.entityHandle();
  EXPECT_EQ(handle, handle2);
}

TEST_F(SVGElementTests, UpdateStyle) {
  // This tests setting an initial style, then updating only part of it.
  auto element = create();
  // Start with multiple style attributes
  element.setStyle("fill: red; stroke: blue; opacity: 0.8");

  // updateStyle(...) merges in new or updated properties
  element.updateStyle("stroke: green; visibility: hidden");
  // Expect final style to have fill=red, stroke=green, opacity=0.8, visibility=hidden
  // The exact location of the stored style depends on your implementation. If your code
  // moves them to presentation attributes, you might check getAttribute("stroke") etc.
  // Here, we assume you can see them in getAttribute("style"):
  auto maybeStyle = element.getAttribute("style");
  ASSERT_TRUE(maybeStyle.has_value());

  // The order of properties might differ, so check logically rather than string matching:
  RcString styleString = maybeStyle.value();
  EXPECT_THAT(styleString, testing::HasSubstr("fill: red"));
  EXPECT_THAT(styleString, testing::HasSubstr("stroke: green"));
  EXPECT_THAT(styleString, testing::Not(testing::HasSubstr("stroke: blue")));
  EXPECT_THAT(styleString, testing::HasSubstr("opacity: 0.8"));
  EXPECT_THAT(styleString, testing::HasSubstr("visibility: hidden"));
}

// Verify that the merged style attribute string, when reparsed into a fresh PropertyRegistry,
// produces property values that match what you'd get from applying both existing + update to
// a PropertyRegistry via parseStyle (the additive path).
TEST_F(SVGElementTests, UpdateStyleMergedStringMatchesPropertyRegistry) {
  auto element = create();
  element.setStyle("fill: red; stroke: blue; opacity: 0.8");
  element.updateStyle("stroke: green; visibility: hidden");

  // Get the merged style string from the attribute.
  auto maybeStyle = element.getAttribute("style");
  ASSERT_TRUE(maybeStyle.has_value());

  // Parse the merged style string into a fresh PropertyRegistry.
  PropertyRegistry fromMergedString;
  fromMergedString.parseStyle(maybeStyle.value());

  // Build the expected registry by applying existing then update (additive).
  PropertyRegistry expected;
  expected.parseStyle("fill: red; stroke: blue; opacity: 0.8");
  expected.parseStyle("stroke: green; visibility: hidden");

  // Compare individual properties.
  EXPECT_EQ(fromMergedString.fill.get(), expected.fill.get());
  EXPECT_EQ(fromMergedString.stroke.get(), expected.stroke.get());
  EXPECT_EQ(fromMergedString.opacity.get(), expected.opacity.get());
  EXPECT_EQ(fromMergedString.visibility.get(), expected.visibility.get());
}

TEST_F(SVGElementTests, UpdateStyleMergedStringMatchesRegistryColorOverride) {
  auto element = create();
  element.setStyle("fill: #ff0000; stroke-width: 2px");
  element.updateStyle("fill: rgb(0, 128, 0); stroke-opacity: 0.5");

  auto maybeStyle = element.getAttribute("style");
  ASSERT_TRUE(maybeStyle.has_value());

  PropertyRegistry fromMergedString;
  fromMergedString.parseStyle(maybeStyle.value());

  PropertyRegistry expected;
  expected.parseStyle("fill: #ff0000; stroke-width: 2px");
  expected.parseStyle("fill: rgb(0, 128, 0); stroke-opacity: 0.5");

  EXPECT_EQ(fromMergedString.fill.get(), expected.fill.get());
  EXPECT_EQ(fromMergedString.strokeWidth.get(), expected.strokeWidth.get());
  EXPECT_EQ(fromMergedString.strokeOpacity.get(), expected.strokeOpacity.get());
}

TEST_F(SVGElementTests, UpdateStyleMergedStringMatchesRegistryAllOverridden) {
  auto element = create();
  element.setStyle("fill: red; stroke: blue");
  element.updateStyle("fill: green; stroke: orange");

  auto maybeStyle = element.getAttribute("style");
  ASSERT_TRUE(maybeStyle.has_value());

  PropertyRegistry fromMergedString;
  fromMergedString.parseStyle(maybeStyle.value());

  PropertyRegistry expected;
  expected.parseStyle("fill: red; stroke: blue");
  expected.parseStyle("fill: green; stroke: orange");

  EXPECT_EQ(fromMergedString.fill.get(), expected.fill.get());
  EXPECT_EQ(fromMergedString.stroke.get(), expected.stroke.get());
}

TEST_F(SVGElementTests, UpdateStyleMergedStringMatchesRegistryNoOverlap) {
  auto element = create();
  element.setStyle("fill: red");
  element.updateStyle("stroke: blue");

  auto maybeStyle = element.getAttribute("style");
  ASSERT_TRUE(maybeStyle.has_value());

  PropertyRegistry fromMergedString;
  fromMergedString.parseStyle(maybeStyle.value());

  PropertyRegistry expected;
  expected.parseStyle("fill: red");
  expected.parseStyle("stroke: blue");

  EXPECT_EQ(fromMergedString.fill.get(), expected.fill.get());
  EXPECT_EQ(fromMergedString.stroke.get(), expected.stroke.get());
}

TEST_F(SVGElementTests, UpdateStyleMultipleSequentialUpdates) {
  auto element = create();
  element.setStyle("fill: red; stroke: blue; opacity: 0.5");
  element.updateStyle("stroke: green");
  element.updateStyle("opacity: 1.0; visibility: hidden");

  auto maybeStyle = element.getAttribute("style");
  ASSERT_TRUE(maybeStyle.has_value());

  PropertyRegistry fromMergedString;
  fromMergedString.parseStyle(maybeStyle.value());

  PropertyRegistry expected;
  expected.parseStyle("fill: red; stroke: blue; opacity: 0.5");
  expected.parseStyle("stroke: green");
  expected.parseStyle("opacity: 1.0; visibility: hidden");

  EXPECT_EQ(fromMergedString.fill.get(), expected.fill.get());
  EXPECT_EQ(fromMergedString.stroke.get(), expected.stroke.get());
  EXPECT_EQ(fromMergedString.opacity.get(), expected.opacity.get());
  EXPECT_EQ(fromMergedString.visibility.get(), expected.visibility.get());
}

TEST_F(SVGElementTests, UpdateStyleFromEmptyBase) {
  auto element = create();
  // No setStyle - start with nothing.
  element.updateStyle("fill: red; stroke: blue");

  auto maybeStyle = element.getAttribute("style");
  ASSERT_TRUE(maybeStyle.has_value());

  PropertyRegistry fromMergedString;
  fromMergedString.parseStyle(maybeStyle.value());

  PropertyRegistry expected;
  expected.parseStyle("fill: red; stroke: blue");

  EXPECT_EQ(fromMergedString.fill.get(), expected.fill.get());
  EXPECT_EQ(fromMergedString.stroke.get(), expected.stroke.get());
}

TEST_F(SVGElementTests, FindMatchingAttributes) {
  // create() is an Unknown element, but that's fine for testing generic XML attributes
  auto element = create();
  element.setAttribute("foo", "valueFoo");
  element.setAttribute({"namespace", "bar"}, "valueBar");
  element.setAttribute({"anotherNS", "bar"}, "valueBar2");
  // So we have:
  //   foo="valueFoo"
  //   namespace:bar="valueBar"
  //   anotherNS:bar="valueBar2"

  // 1) findMatchingAttributes("foo") -> [ "foo" ]
  {
    auto matches = element.findMatchingAttributes("foo");
    EXPECT_EQ(matches.size(), 1u);
    EXPECT_EQ(matches[0].name, "foo");
    EXPECT_TRUE(matches[0].namespacePrefix.empty());
  }

  // 2) findMatchingAttributes({"namespace", "bar"}) -> exactly [ "namespace:bar" ]
  {
    auto matches = element.findMatchingAttributes({"namespace", "bar"});
    EXPECT_EQ(matches.size(), 1u);
    EXPECT_EQ(matches[0].name, "bar");
    EXPECT_EQ(matches[0].namespacePrefix, "namespace");
  }

  // 3) Using a wildcard on the namespace, findMatchingAttributes({ "*", "bar" })
  //    Expect matches from both "namespace:bar" and "anotherNS:bar"
  {
    auto matches = element.findMatchingAttributes({"*", "bar"});
    ASSERT_EQ(matches.size(), 2u);
    // Because the order of attributes might not be guaranteed, verify via a set or multiple checks.
    // For simplicity, just do:
    EXPECT_THAT(matches,
                testing::UnorderedElementsAre(xml::XMLQualifiedNameRef("namespace", "bar"),
                                              xml::XMLQualifiedNameRef("anotherNS", "bar")));
  }
}

TEST_F(SVGElementTests, GetComputedStyleBasic) {
  // This is a minimal test verifying getComputedStyle() after setting a property.
  // For more robust style tests, see your existing style test suite (ElementStyleTests).

  // Let's parse a rectangle with an inline style and a presentation attribute:
  auto doc = parseSVG(R"(
    <svg>
      <rect id="myRect" style="stroke: green" fill="red" />
    </svg>
  )");

  auto maybeRect = doc.querySelector("#myRect");
  ASSERT_TRUE(maybeRect.has_value());

  const auto& computedStyle = maybeRect->getComputedStyle();

  // Expect transform-origin plus the two properties we set.
  EXPECT_EQ(computedStyle.numPropertiesSet(), 3);
}

TEST_F(SVGElementTests, SetAttributeGetAttributeRoundtripNamespaced) {
  auto element = create();

  // Set a namespaced attribute and verify roundtrip.
  element.setAttribute({"xlink", "href"}, "#target");
  EXPECT_THAT(element.getAttribute({"xlink", "href"}), Optional(RcString("#target")));
  EXPECT_TRUE(element.hasAttribute({"xlink", "href"}));

  // A different namespace with the same local name should not match.
  EXPECT_FALSE(element.hasAttribute({"other", "href"}));
  EXPECT_THAT(element.getAttribute({"other", "href"}), testing::Eq(std::nullopt));

  // Overwrite the same namespaced attribute.
  element.setAttribute({"xlink", "href"}, "#updated");
  EXPECT_THAT(element.getAttribute({"xlink", "href"}), Optional(RcString("#updated")));
}

TEST_F(SVGElementTests, SetAttributePresentationAttributeRoundtrip) {
  auto element = create();

  // setAttribute with a known presentation attribute name stores it and parses it.
  element.setAttribute("fill", "blue");
  EXPECT_THAT(element.getAttribute("fill"), Optional(RcString("blue")));
  EXPECT_TRUE(element.hasAttribute("fill"));

  // Overwrite with a new value.
  element.setAttribute("fill", "green");
  EXPECT_THAT(element.getAttribute("fill"), Optional(RcString("green")));

  // setAttribute with an invalid value for a presentation attribute stores as generic attribute.
  element.setAttribute("fill", "not-a-color");
  EXPECT_THAT(element.getAttribute("fill"), Optional(RcString("not-a-color")));
}

TEST_F(SVGElementTests, RemoveAttributePresentation) {
  auto element = create();
  element.setAttribute("fill", "red");
  EXPECT_TRUE(element.hasAttribute("fill"));

  element.removeAttribute("fill");
  EXPECT_FALSE(element.hasAttribute("fill"));
  EXPECT_THAT(element.getAttribute("fill"), testing::Eq(std::nullopt));
}

/// Wraps \p content in an `<svg>` root.
std::string SvgOf(std::string_view content) {
  return R"(<svg xmlns="http://www.w3.org/2000/svg">)" + std::string(content) + "</svg>";
}

/// The computed value of \p member on the element `#t` of \p document.
template <typename Member>
auto ComputedTargetValue(SVGDocument& document, Member member) {
  std::optional<SVGElement> target = document.querySelector("#t");
  using Value = decltype((target->getComputedStyle().*member).get());
  if (!target.has_value()) {
    ADD_FAILURE() << "no #t element";
    return Value();
  }
  return (target->getComputedStyle().*member).get();
}

/// Matches an optional value equal to \p expected, which may be empty.
template <typename T>
testing::Matcher<const std::optional<T>&> OptionalEq(const std::optional<T>& expected) {
  if (expected.has_value()) {
    return Optional(testing::Eq(*expected));
  }
  return testing::Eq(std::nullopt);
}

/// Expects the computed \p member of `#t` in \p edited to equal that in \p expected, naming the
/// property on failure.
template <typename Member>
void ExpectSameComputedValue(SVGDocument& edited, SVGDocument& expected, Member member) {
  SCOPED_TRACE(testing::Message() << "property " << (PropertyRegistry().*member).name);
  EXPECT_THAT(ComputedTargetValue(edited, member),
              OptionalEq(ComputedTargetValue(expected, member)));
}

// Removing a presentation attribute leaves the computed style of a document authored without it:
// an inherited property inherits again, a non-inherited one takes its initial value, and a
// stylesheet rule or `style` declaration of the same property stays in effect.
TEST_F(SVGElementTests, RemovingPresentationAttributeRestoresTheUnauthoredCascade) {
  struct Case {
    const char* name;
    std::string authored;  //!< Document whose `#t` has the attribute.
    std::string fresh;     //!< The same document authored without it.
    const char* attribute;
  };
  const auto expectRemoval = [&](const Case& item, auto... members) {
    SCOPED_TRACE(item.name);
    SVGDocument edited = parseSVG(SvgOf(item.authored));
    (void(ComputedTargetValue(edited, members)), ...);
    std::optional<SVGElement> target = edited.querySelector("#t");
    ASSERT_THAT(target, Optional(testing::_));
    target->removeAttribute(item.attribute);
    SVGDocument expected = parseSVG(SvgOf(item.fresh));
    (ExpectSameComputedValue(edited, expected, members), ...);
  };
  for (const Case& item :
       {Case{"inherited", "<g fill='red'><rect id='t' fill='blue'/></g>",
             "<g fill='red'><rect id='t'/></g>", "fill"},
        Case{"stylesheet", "<style>#t { fill: green }</style><rect id='t' fill='blue'/>",
             "<style>#t { fill: green }</style><rect id='t'/>", "fill"},
        Case{"style-attribute", "<g fill='red'><rect id='t' fill='blue' style='fill: green'/></g>",
             "<g fill='red'><rect id='t' style='fill: green'/></g>", "fill"},
        Case{"never-set", "<g fill='red'><rect id='t'/></g>", "<g fill='red'><rect id='t'/></g>",
             "fill"}}) {
    expectRemoval(item, &PropertyRegistry::fill);
  }
  expectRemoval(
      {"inherited-interpolation",
       "<g color-interpolation-filters='sRGB'><rect id='t' "
       "color-interpolation-filters='linearRGB'/></g>",
       "<g color-interpolation-filters='sRGB'><rect id='t'/></g>", "color-interpolation-filters"},
      &PropertyRegistry::colorInterpolationFilters);
  expectRemoval({"non-inherited", "<g opacity='.5'><rect id='t' opacity='.25'/></g>",
                 "<g opacity='.5'><rect id='t'/></g>", "opacity"},
                &PropertyRegistry::opacity);
  expectRemoval({"resource-color-style-attribute",
                 "<filter><feFlood id='t' flood-color='blue' style='flood-color: green'/></filter>",
                 "<filter><feFlood id='t' style='flood-color: green'/></filter>", "flood-color"},
                &PropertyRegistry::floodColor);
  // A shorthand clears every longhand it wrote, and an alias clears the property it writes.
  expectRemoval({"shorthand",
                 "<text id='t' text-decoration='overline wavy red' "
                 "style='text-decoration-line: underline'/>",
                 "<text id='t' style='text-decoration-line: underline'/>", "text-decoration"},
                &PropertyRegistry::textDecoration, &PropertyRegistry::textDecorationStyle,
                &PropertyRegistry::textDecorationColor, &PropertyRegistry::textDecorationThickness);
  expectRemoval(
      {"alias", "<g text-orientation='upright'><text id='t' glyph-orientation-vertical='90'/></g>",
       "<g text-orientation='upright'><text id='t'/></g>", "glyph-orientation-vertical"},
      &PropertyRegistry::textOrientation);
}

/// Computes every style of \p document as a frame does, leaving it marked as built so later
/// mutations take the selective or full restyle a frame would.
void ComputeFrameStyles(SVGDocument& document) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  components::StyleSystem().computeAllStyles(document.registry(), disabledSink);
  auto& renderState = document.registry().ctx().contains<components::RenderTreeState>()
                          ? document.registry().ctx().get<components::RenderTreeState>()
                          : document.registry().ctx().emplace<components::RenderTreeState>();
  renderState.hasBeenBuilt = true;
  renderState.needsFullRebuild = false;
  renderState.needsFullStyleRecompute = false;
}

// Removing an attribute re-matches stylesheet selectors that test for it on the next frame, whether
// its value was the element's declaration, was overridden by `style`, did not parse, or is not a
// style property.
TEST_F(SVGElementTests, RemovingAnAttributeRematchesAttributeSelectors) {
  struct Case {
    const char* name;
    const char* attribute;
    const char* authored;  //!< `#t` with the attribute.
    const char* fresh;     //!< `#t` without it.
  };
  for (const Case& item :
       {Case{"declared", "fill", "<rect id='t' fill='blue'/>", "<rect id='t'/>"},
        Case{"style-overrides", "fill", "<rect id='t' fill='blue' style='fill: green'/>",
             "<rect id='t' style='fill: green'/>"},
        Case{"unparsable", "fill", "<rect id='t' fill='notacolor'/>", "<rect id='t'/>"},
        Case{"not-a-property", "transform", "<rect id='t' transform='scale(2)'/>",
             "<rect id='t'/>"}}) {
    SCOPED_TRACE(item.name);
    const std::string rule =
        std::string("<style>rect[") + item.attribute + "] { stroke: red }</style>";
    SVGDocument edited = parseSVG(SvgOf(rule + item.authored));
    ComputeFrameStyles(edited);
    std::optional<SVGElement> target = edited.querySelector("#t");
    ASSERT_THAT(target, Optional(testing::_));
    target->removeAttribute(item.attribute);
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    components::StyleSystem().computeAllStyles(edited.registry(), disabledSink);
    SVGDocument expected = parseSVG(SvgOf(rule + item.fresh));
    ExpectSameComputedValue(edited, expected, &PropertyRegistry::stroke);
  }
}

// Removing a presentation attribute the element never had changes nothing, including on a
// document built without a parser: no style storage is created and nothing is invalidated.
TEST_F(SVGElementTests, RemovingAnUnsetPresentationAttributeIsANoOp) {
  SVGRectElement rect = createRect();
  (void)rect.getComputedStyle();
  const bool hadStyle = rect.entityHandle().all_of<components::StyleComponent>();
  document_.registry().clear<components::DirtyFlagsComponent>();
  auto& renderState = document_.registry().ctx().emplace<components::RenderTreeState>();
  renderState.needsFullStyleRecompute = false;

  rect.removeAttribute("fill");
  rect.removeAttribute("text-decoration");
  EXPECT_EQ(rect.entityHandle().all_of<components::StyleComponent>(), hadStyle);
  EXPECT_THAT(rect.entityHandle().try_get<components::DirtyFlagsComponent>(), testing::IsNull());
  EXPECT_FALSE(
      document_.registry().ctx().get<components::RenderTreeState>().needsFullStyleRecompute);
}

// A presentation attribute set after a removal applies, and removing it again inherits again.
TEST_F(SVGElementTests, PresentationAttributeSetAndRemoveRoundTrip) {
  SVGDocument document = parseSVG(SvgOf("<g fill='red'><rect id='t' fill='blue'/></g>"));
  std::optional<SVGElement> maybeTarget = document.querySelector("#t");
  ASSERT_THAT(maybeTarget, Optional(testing::_));
  SVGElement target = *maybeTarget;
  const auto fill = [&]() { return ComputedTargetValue(document, &PropertyRegistry::fill); };
  const PaintServer red = PaintServer::Solid(css::Color(css::RGBA::RGB(255, 0, 0)));
  const PaintServer blue = PaintServer::Solid(css::Color(css::RGBA::RGB(0, 0, 255)));

  target.removeAttribute("fill");
  EXPECT_THAT(fill(), Optional(red));
  target.setAttribute("fill", "blue");
  EXPECT_THAT(fill(), Optional(blue));

  target.removeAttribute("fill");
  EXPECT_THAT(fill(), Optional(red));
}

TEST_F(SVGElementTests, RemoveAttributeId) {
  auto element = create();
  element.setId("myId");
  EXPECT_EQ(element.id(), "myId");
  EXPECT_TRUE(element.hasAttribute("id"));

  element.removeAttribute("id");
  EXPECT_EQ(element.id(), "");
  // After removing, the attribute storage should reflect removal.
  EXPECT_FALSE(element.hasAttribute("id"));
}

TEST_F(SVGElementTests, RemoveAttributeClass) {
  auto element = create();
  element.setClassName("myClass");
  EXPECT_EQ(element.className(), "myClass");
  EXPECT_TRUE(element.hasAttribute("class"));

  element.removeAttribute("class");
  EXPECT_EQ(element.className(), "");
  EXPECT_FALSE(element.hasAttribute("class"));
}

TEST_F(SVGElementTests, RemoveAttributeStyle) {
  auto element = create();
  element.setStyle("fill: red");
  EXPECT_TRUE(element.hasAttribute("style"));

  element.removeAttribute("style");
  EXPECT_FALSE(element.hasAttribute("style"));
}

TEST_F(SVGElementTests, RemoveAttributeNamespaced) {
  auto element = create();
  element.setAttribute({"xlink", "href"}, "#target");
  EXPECT_TRUE(element.hasAttribute({"xlink", "href"}));

  element.removeAttribute({"xlink", "href"});
  EXPECT_FALSE(element.hasAttribute({"xlink", "href"}));
  EXPECT_THAT(element.getAttribute({"xlink", "href"}), testing::Eq(std::nullopt));
}

TEST_F(SVGElementTests, QuerySelectorComplexSelector) {
  auto document = parseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="g1">
        <rect id="rect1" width="10" height="10" />
      </g>
      <g id="g2">
        <rect id="rect2" width="20" height="20" />
        <rect id="rect3" width="30" height="30" />
      </g>
    </svg>
  )");

  auto svgElement = document.svgElement();

  // svg > g:nth-child(2) > rect should match the first rect in g2
  EXPECT_THAT(svgElement.querySelector("svg > g:nth-child(2) > rect"),
              Optional(ElementIdEq("rect2")));

  // :scope > * should match the first direct child of svgElement
  EXPECT_THAT(svgElement.querySelector(":scope > *"), Optional(ElementIdEq("g1")));

  // :scope > g:nth-child(2) should match g2
  EXPECT_THAT(svgElement.querySelector(":scope > g:nth-child(2)"), Optional(ElementIdEq("g2")));
}

TEST_F(SVGElementTests, QuerySelectorInvalidSelector) {
  auto element = create();

  // Invalid CSS selector should return nullopt without crashing.
  EXPECT_THAT(element.querySelector("[[[invalid"), testing::Eq(std::nullopt));
  EXPECT_THAT(element.querySelector(""), testing::Eq(std::nullopt));
}

TEST_F(SVGElementTests, ReplaceChildVerifiesTreeStructure) {
  auto parent = create();
  auto child1 = createWithId("c1");
  auto child2 = createWithId("c2");
  auto child3 = createWithId("c3");
  auto replacement = createWithId("replacement");

  parent.appendChild(child1);
  parent.appendChild(child2);
  parent.appendChild(child3);
  EXPECT_THAT(children(parent), ElementsAre(child1, child2, child3));

  // Replace the middle child.
  parent.replaceChild(replacement, child2);
  EXPECT_THAT(children(parent), ElementsAre(child1, replacement, child3));

  // The old child should no longer have a parent.
  EXPECT_FALSE(child2.parentElement().has_value());

  // The replacement should have the correct parent.
  EXPECT_THAT(replacement.parentElement(), Optional(parent));
}

TEST_F(SVGElementTests, ReplaceChildWithExistingSibling) {
  // When newChild is already a child of the same parent, it should be moved.
  auto parent = create();
  auto child1 = createWithId("c1");
  auto child2 = createWithId("c2");
  auto child3 = createWithId("c3");

  parent.appendChild(child1);
  parent.appendChild(child2);
  parent.appendChild(child3);

  // Replace child1 with child3 (child3 is already in the tree).
  parent.replaceChild(child3, child1);
  // child3 should have moved to child1's position; child1 is removed.
  EXPECT_THAT(children(parent), ElementsAre(child3, child2));
  EXPECT_FALSE(child1.parentElement().has_value());
}

TEST_F(SVGElementTests, InsertBeforeNulloptAppendsWithExistingChildren) {
  auto parent = create();
  auto child1 = createWithId("c1");
  auto child2 = createWithId("c2");
  auto child3 = createWithId("c3");

  parent.appendChild(child1);
  parent.appendChild(child2);

  // insertBefore with nullopt reference should append at the end.
  parent.insertBefore(child3, std::nullopt);
  EXPECT_THAT(children(parent), ElementsAre(child1, child2, child3));
}

TEST_F(SVGElementTests, RemoveOnRootIsNoOp) {
  // An element without a parent (acting as root) should not crash on remove().
  auto element = create();
  EXPECT_FALSE(element.parentElement().has_value());

  // This should be a no-op, not crash or assert.
  element.remove();

  // Element should still be valid and have no parent.
  EXPECT_FALSE(element.parentElement().has_value());
  EXPECT_TRUE(element.entityHandle().valid());
}

TEST_F(SVGElementTests, AppendChildMovesFromAnotherParent) {
  auto parent1 = create();
  auto parent2 = create();
  auto child = createWithId("child");

  parent1.appendChild(child);
  EXPECT_THAT(children(parent1), ElementsAre(child));
  EXPECT_THAT(child.parentElement(), Optional(parent1));

  // Moving child to parent2 should remove it from parent1.
  parent2.appendChild(child);
  EXPECT_THAT(children(parent1), testing::IsEmpty());
  EXPECT_THAT(children(parent2), ElementsAre(child));
  EXPECT_THAT(child.parentElement(), Optional(parent2));
}

TEST_F(SVGElementTests, InsertBeforeMovesFromAnotherParent) {
  auto parent1 = create();
  auto parent2 = create();
  auto existingChild = createWithId("existing");
  auto movedChild = createWithId("moved");

  parent1.appendChild(movedChild);
  parent2.appendChild(existingChild);

  // insertBefore should remove movedChild from parent1 and insert before existingChild in parent2.
  parent2.insertBefore(movedChild, existingChild);
  EXPECT_THAT(children(parent1), testing::IsEmpty());
  EXPECT_THAT(children(parent2), ElementsAre(movedChild, existingChild));
  EXPECT_THAT(movedChild.parentElement(), Optional(parent2));
}

TEST_F(SVGElementTests, MultipleAppendRemoveCycles) {
  auto parent = create();
  auto child = createWithId("child");

  // Cycle 1: add and remove.
  parent.appendChild(child);
  EXPECT_THAT(children(parent), ElementsAre(child));
  parent.removeChild(child);
  EXPECT_THAT(children(parent), testing::IsEmpty());
  EXPECT_FALSE(child.parentElement().has_value());

  // Cycle 2: re-add.
  parent.appendChild(child);
  EXPECT_THAT(children(parent), ElementsAre(child));
  EXPECT_THAT(child.parentElement(), Optional(parent));

  // Cycle 3: remove via child.remove().
  child.remove();
  EXPECT_THAT(children(parent), testing::IsEmpty());

  // Cycle 4: re-add again.
  parent.appendChild(child);
  EXPECT_THAT(children(parent), ElementsAre(child));
  EXPECT_THAT(child.parentElement(), Optional(parent));
}

TEST_F(SVGElementTests, OwnerDocumentReturnsSameDocument) {
  auto element = create();
  auto ownerDoc = element.ownerDocument();
  EXPECT_EQ(ownerDoc, document_);

  // Child elements also return the same document.
  auto child = create();
  element.appendChild(child);
  EXPECT_EQ(child.ownerDocument(), document_);

  // Elements from a parsed document return their parsed document.
  auto parsedDoc = parseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)");
  auto rect = parsedDoc.querySelector("#r");
  ASSERT_TRUE(rect.has_value());
  EXPECT_EQ(rect->ownerDocument(), parsedDoc);
  // And it should NOT equal our test fixture document.
  EXPECT_NE(rect->ownerDocument(), document_);
}

TEST_F(SVGElementTests, TagNameForDifferentElementTypes) {
  // Verify tagName returns the correct value for various element types created via the API.
  auto rect = SVGRectElement::Create(document_);
  EXPECT_EQ(rect.tagName().name, "rect");
  EXPECT_TRUE(rect.tagName().namespacePrefix.empty());

  auto group = SVGGElement::Create(document_);
  EXPECT_EQ(group.tagName().name, "g");
  EXPECT_TRUE(group.tagName().namespacePrefix.empty());

  // Unknown element created with a custom tag name.
  auto unknown = SVGUnknownElement::Create(document_, "custom-element");
  EXPECT_EQ(unknown.tagName().name, "custom-element");
  EXPECT_TRUE(unknown.tagName().namespacePrefix.empty());

  // Verify tagName via a parsed document.
  auto doc = parseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><circle id="c"/></svg>)");
  auto circle = doc.querySelector("#c");
  ASSERT_TRUE(circle.has_value());
  EXPECT_EQ(circle->tagName().name, "circle");
}

TEST_F(SVGElementTests, IsKnownTypeForVariousElements) {
  // SVGGElement is known.
  auto group = SVGGElement::Create(document_);
  EXPECT_TRUE(group.isKnownType());
  EXPECT_EQ(group.type(), ElementType::G);

  // SVGRectElement is known.
  auto rect = SVGRectElement::Create(document_);
  EXPECT_TRUE(rect.isKnownType());
  EXPECT_EQ(rect.type(), ElementType::Rect);

  // SVGUnknownElement is NOT known.
  auto unknown = SVGUnknownElement::Create(document_, "foobar");
  EXPECT_FALSE(unknown.isKnownType());
  EXPECT_EQ(unknown.type(), ElementType::Unknown);
}

}  // namespace donner::svg
