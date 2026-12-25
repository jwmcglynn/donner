#include "donner/base/xml/XMLNode.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "donner/base/ParseResult.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"

using testing::AllOf;
using testing::ElementsAre;
using testing::Eq;
using testing::Field;
using testing::IsEmpty;
using testing::IsNull;
using testing::Ne;
using testing::Optional;

// TODO(jwmcglynn): Add an ErrorHighlightsText matcher

namespace donner::xml {

class XMLNodeTests : public testing::Test {
protected:
  /**
   * Parse an XML string and return the first node.
   */
  std::optional<XMLNode> parseAndGetFirstNode(std::string_view xml,
                                              XMLParser::Options options = {}) {
    SCOPED_TRACE(testing::Message() << "Parsing XML:\n" << xml << "\n\n");

    ParseResult<XMLDocument> maybeDocument = XMLParser::Parse(xml, options);
    EXPECT_THAT(maybeDocument, NoParseError());
    if (maybeDocument.hasError()) {
      return std::nullopt;
    }

    document_ = std::move(maybeDocument.result());
    XMLNode root = document_.root();
    EXPECT_EQ(root.type(), XMLNode::Type::Document);
    EXPECT_THAT(root.nextSibling(), Eq(std::nullopt))
        << "XML must contain only a single element, such as <node></node>";

    return root.firstChild();
  }

  // Helper to create a basic document with a single element
  XMLDocument createTestDocument() {
    XMLDocument doc;
    XMLNode element = XMLNode::CreateElementNode(doc, "test");
    doc.root().appendChild(element);
    return doc;
  }

private:
  XMLDocument document_;
};

TEST_F(XMLNodeTests, TypeOstreamOutput) {
  EXPECT_THAT(XMLNode::Type::Document, ToStringIs("Document"));
  EXPECT_THAT(XMLNode::Type::Element, ToStringIs("Element"));
  EXPECT_THAT(XMLNode::Type::Data, ToStringIs("Data"));
  EXPECT_THAT(XMLNode::Type::CData, ToStringIs("CData"));
  EXPECT_THAT(XMLNode::Type::Comment, ToStringIs("Comment"));
  EXPECT_THAT(XMLNode::Type::DocType, ToStringIs("DocType"));
  EXPECT_THAT(XMLNode::Type::ProcessingInstruction, ToStringIs("ProcessingInstruction"));
  EXPECT_THAT(XMLNode::Type::XMLDeclaration, ToStringIs("XMLDeclaration"));
}

TEST_F(XMLNodeTests, CreateElementNode) {
  XMLDocument doc;
  XMLNode element = XMLNode::CreateElementNode(doc, "test");

  EXPECT_EQ(element.type(), XMLNode::Type::Element);
  EXPECT_THAT(element.tagName(), Eq("test"));
  EXPECT_THAT(element.value(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, CreateDataNode) {
  XMLDocument doc;
  const char* testValue = "Hello, world!";
  XMLNode node = XMLNode::CreateDataNode(doc, testValue);

  EXPECT_EQ(node.type(), XMLNode::Type::Data);
  EXPECT_THAT(node.tagName(), Eq(""));
  EXPECT_THAT(node.value(), Optional(Eq(testValue)));
}

TEST_F(XMLNodeTests, TryCast) {
  XMLDocument doc;
  XMLNode node = XMLNode::CreateElementNode(doc, "test");

  EntityHandle handle = node.entityHandle();
  EXPECT_THAT(XMLNode::TryCast(handle), Optional(Eq(node)));

  // Create an unrelated entity and try to cast.
  EntityHandle unrelatedHandle(doc.registry(), doc.registry().create());
  EXPECT_THAT(XMLNode::TryCast(unrelatedHandle), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, CreateElementNodeOnAttachesXmlIdentityToExistingEntity) {
  XMLDocument doc;
  EntityHandle handle(doc.registry(), doc.registry().create());

  ASSERT_THAT(XMLNode::TryCast(handle), Eq(std::nullopt));

  XMLNode attached = XMLNode::CreateElementNodeOn(doc, handle, "attached");

  EXPECT_EQ(attached.entityHandle(), handle);
  EXPECT_EQ(attached.type(), XMLNode::Type::Element);
  EXPECT_THAT(attached.tagName(), Eq("attached"));
  EXPECT_THAT(XMLNode::TryCast(handle), Optional(Eq(attached)));

  XMLNode reused = XMLNode::CreateElementNodeOn(doc, handle, "attached");
  EXPECT_EQ(reused, attached);
}

TEST_F(XMLNodeTests, CopyAndMove) {
  XMLDocument doc;
  XMLNode node = XMLNode::CreateElementNode(doc, "test");
  XMLNode node2 = XMLNode::CreateElementNode(doc, "test2");

  // Test copy constructor
  XMLNode copy(node);
  EXPECT_EQ(copy, node);

  // Test move constructor
  XMLNode move(std::move(copy));
  EXPECT_EQ(move, node);

  // Test copy assignment
  XMLNode copyAssign = node;
  EXPECT_EQ(copyAssign, node);
  copyAssign = node2;
  EXPECT_EQ(copyAssign, node2);

  // Test move assignment
  XMLNode moveAssign = std::move(copyAssign);
  EXPECT_EQ(moveAssign, node2);
  moveAssign = node;
  EXPECT_EQ(moveAssign, node);
}

TEST_F(XMLNodeTests, TreeManipulation) {
  XMLDocument doc;
  XMLNode parent = XMLNode::CreateElementNode(doc, "parent");
  XMLNode child1 = XMLNode::CreateElementNode(doc, "child1");
  XMLNode child2 = XMLNode::CreateElementNode(doc, "child2");

  // Test appendChild
  parent.appendChild(child1);
  parent.appendChild(child2);

  EXPECT_THAT(parent.firstChild(), Optional(Eq(child1)));
  EXPECT_THAT(parent.lastChild(), Optional(Eq(child2)));
  EXPECT_THAT(child1.nextSibling(), Optional(Eq(child2)));
  EXPECT_THAT(child2.previousSibling(), Optional(Eq(child1)));
  EXPECT_THAT(child1.parentElement(), Optional(Eq(parent)));
  EXPECT_THAT(child2.parentElement(), Optional(Eq(parent)));

  // Test insertBefore
  XMLNode child3 = XMLNode::CreateElementNode(doc, "child3");
  parent.insertBefore(child3, child2);

  EXPECT_THAT(child1.nextSibling(), Optional(Eq(child3)));
  EXPECT_THAT(child3.nextSibling(), Optional(Eq(child2)));

  // With an empty referenceNode
  XMLNode child4 = XMLNode::CreateElementNode(doc, "child4");
  parent.insertBefore(child4, std::nullopt);

  EXPECT_THAT(parent.lastChild(), Optional(Eq(child4)));

  // Test removeChild
  parent.removeChild(child3);
  EXPECT_THAT(child1.nextSibling(), Optional(Eq(child2)));
  EXPECT_THAT(child3.parentElement(), Eq(std::nullopt));

  // Test replaceChild
  XMLNode replacement = XMLNode::CreateElementNode(doc, "replacement");
  parent.replaceChild(replacement, child1);

  EXPECT_THAT(parent.firstChild(), Optional(Eq(replacement)));
  EXPECT_THAT(child1.parentElement(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, TreeTraversalEmpty) {
  XMLDocument doc;
  XMLNode node = XMLNode::CreateElementNode(doc, "test");

  EXPECT_THAT(node.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(node.firstChild(), Eq(std::nullopt));
  EXPECT_THAT(node.lastChild(), Eq(std::nullopt));
  EXPECT_THAT(node.previousSibling(), Eq(std::nullopt));
  EXPECT_THAT(node.nextSibling(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, AttributeHandling) {
  auto maybeRoot = parseAndGetFirstNode(R"(<root attr1="value1" attr2="value2"></root>)");
  ASSERT_TRUE(maybeRoot.has_value());
  XMLNode root = std::move(maybeRoot.value());

  // Test attribute existence
  EXPECT_TRUE(root.hasAttribute("attr1"));
  EXPECT_TRUE(root.hasAttribute("attr2"));
  EXPECT_FALSE(root.hasAttribute("attr3"));

  // Test attribute values
  EXPECT_THAT(root.getAttribute("attr1"), Optional(Eq("value1")));
  EXPECT_THAT(root.getAttribute("attr2"), Optional(Eq("value2")));
  EXPECT_THAT(root.getAttribute("attr3"), Eq(std::nullopt));

  // Test setting attributes
  root.setAttribute("attr3", "value3");
  EXPECT_THAT(root.getAttribute("attr3"), Optional(Eq("value3")));

  // Test removing attributes
  root.removeAttribute("attr1");
  EXPECT_FALSE(root.hasAttribute("attr1"));
}

TEST_F(XMLNodeTests, AttributeGettersDoNotChangeTheNode) {
  XMLDocument doc;
  const XMLNode data = XMLNode::CreateDataNode(doc, "data");
  using donner::components::AttributesComponent;
  ASSERT_THAT(data.entityHandle().try_get<AttributesComponent>(), IsNull());

  EXPECT_FALSE(data.hasAttribute("attr"));
  EXPECT_THAT(data.getAttribute("attr"), Eq(std::nullopt));
  EXPECT_THAT(data.attributes(), IsEmpty());
  EXPECT_THAT(data.entityHandle().try_get<AttributesComponent>(), IsNull());
}

TEST_F(XMLNodeTests, NodeTypes) {
  XMLDocument doc;

  // Test various node types
  XMLNode element = XMLNode::CreateElementNode(doc, "element");
  EXPECT_EQ(element.type(), XMLNode::Type::Element);

  XMLNode data = XMLNode::CreateDataNode(doc, "data");
  EXPECT_EQ(data.type(), XMLNode::Type::Data);

  XMLNode cdata = XMLNode::CreateCDataNode(doc, "cdata");
  EXPECT_EQ(cdata.type(), XMLNode::Type::CData);

  XMLNode comment = XMLNode::CreateCommentNode(doc, "comment");
  EXPECT_EQ(comment.type(), XMLNode::Type::Comment);

  XMLNode doctype = XMLNode::CreateDocTypeNode(doc, "doctype");
  EXPECT_EQ(doctype.type(), XMLNode::Type::DocType);

  XMLNode pi = XMLNode::CreateProcessingInstructionNode(doc, "target", "value");
  EXPECT_EQ(pi.type(), XMLNode::Type::ProcessingInstruction);

  XMLNode xmlDecl = XMLNode::CreateXMLDeclarationNode(doc);
  EXPECT_EQ(xmlDecl.type(), XMLNode::Type::XMLDeclaration);
}

TEST_F(XMLNodeTests, SourceOffsets) {
  XMLDocument doc;
  XMLNode element = XMLNode::CreateElementNode(doc, "test");

  auto start = FileOffset::Offset(42);
  auto end = FileOffset::Offset(100);

  element.setSourceStartOffset(start);
  element.setSourceEndOffset(end);

  EXPECT_THAT(element.sourceStartOffset(), Optional(Eq(start)));
  EXPECT_THAT(element.sourceEndOffset(), Optional(Eq(end)));
}

TEST_F(XMLNodeTests, SourceOffsetsNotSet) {
  XMLDocument doc;
  XMLNode element = XMLNode::CreateElementNode(doc, "test");

  EXPECT_THAT(element.sourceStartOffset(), Eq(std::nullopt));
  EXPECT_THAT(element.sourceEndOffset(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, AuxiliarySourceLocationsSetClearAndRejectInvalidRanges) {
  constexpr std::string_view kXml = R"(<root attr="x">text</root>)";
  auto maybeRoot = parseAndGetFirstNode(kXml);
  ASSERT_TRUE(maybeRoot.has_value());
  XMLNode root = *maybeRoot;

  const auto openingRange =
      SourceRange{FileOffset::Offset(0), FileOffset::Offset(kXml.find('>') + 1)};
  const auto valueRange =
      SourceRange{FileOffset::Offset(kXml.find("text")), FileOffset::Offset(kXml.find("text") + 4)};
  const auto closingRange =
      SourceRange{FileOffset::Offset(kXml.find("</root>")), FileOffset::Offset(kXml.size())};

  root.setOpeningTagLocation(openingRange);
  root.setValueLocation(valueRange);
  root.setClosingTagLocation(closingRange);

  EXPECT_THAT(root.getOpeningTagLocation(), Optional(Eq(openingRange)));
  EXPECT_THAT(root.getValueLocation(), Optional(Eq(valueRange)));
  EXPECT_THAT(root.getClosingTagLocation(), Optional(Eq(closingRange)));

  root.setOpeningTagLocation(
      SourceRange{FileOffset::Offset(kXml.find("attr")), FileOffset::Offset(1)});
  EXPECT_THAT(root.getOpeningTagLocation(), Eq(std::nullopt));

  root.setValueLocation(SourceRange{FileOffset::EndOfString(), FileOffset::Offset(1)});
  EXPECT_THAT(root.getValueLocation(), Eq(std::nullopt));

  root.clearClosingTagLocation();
  EXPECT_THAT(root.getClosingTagLocation(), Eq(std::nullopt));
  root.clearClosingTagLocation();
  EXPECT_THAT(root.getClosingTagLocation(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, ClearAuxiliarySourceLocationsNoOpsWhenUnset) {
  XMLDocument doc;
  XMLNode element = XMLNode::CreateElementNode(doc, "test");

  element.clearOpeningTagLocation();
  element.clearClosingTagLocation();
  element.clearValueLocation();

  EXPECT_THAT(element.getOpeningTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(element.getClosingTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(element.getValueLocation(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, ProgrammaticAuxiliarySourceLocationsRemainUnresolvedAndClearable) {
  XMLDocument doc;
  XMLNode element = XMLNode::CreateElementNode(doc, "test");
  const SourceRange range{FileOffset::Offset(0), FileOffset::Offset(4)};

  element.setOpeningTagLocation(range);
  element.setClosingTagLocation(range);
  element.setValueLocation(range);

  EXPECT_THAT(element.getOpeningTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(element.getClosingTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(element.getValueLocation(), Eq(std::nullopt));

  element.clearOpeningTagLocation();
  element.clearClosingTagLocation();
  element.clearValueLocation();

  EXPECT_THAT(element.getOpeningTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(element.getClosingTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(element.getValueLocation(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, NodeEquality) {
  XMLDocument doc;
  XMLNode node1 = XMLNode::CreateElementNode(doc, "test");
  XMLNode node2 = node1;  // NOLINT, Create a copy
  XMLNode node3 = XMLNode::CreateElementNode(doc, "test");

  EXPECT_EQ(node1, node2);  // Same underlying node
  EXPECT_NE(node1, node3);  // Different nodes
}

TEST_F(XMLNodeTests, GetNodeLocation) {
  std::string_view xml = R"(<root><child attr="Hello, world!"></child></root>)";

  auto maybeRoot = parseAndGetFirstNode(xml);
  ASSERT_TRUE(maybeRoot.has_value());

  XMLNode root = std::move(maybeRoot.value());
  {
    EXPECT_EQ(root.type(), XMLNode::Type::Element);
    EXPECT_THAT(root.tagName(), Eq("root"));

    auto location = root.getNodeLocation();
    ASSERT_THAT(location, Ne(std::nullopt));

    // Extract substring from the returned offsets.
    const size_t start = location->start.offset.value();
    const size_t end = location->end.offset.value();
    EXPECT_LT(start, end);
    std::string_view nodeSubstr = xml.substr(start, end - start);

    EXPECT_THAT(nodeSubstr, Eq(xml));
  }

  auto maybeChild = root.firstChild();
  ASSERT_TRUE(maybeChild.has_value());

  XMLNode child = std::move(maybeChild.value());
  {
    EXPECT_EQ(child.type(), XMLNode::Type::Element);
    EXPECT_THAT(child.tagName(), Eq("child"));
    auto childLocation = child.getNodeLocation();
    ASSERT_THAT(childLocation, Ne(std::nullopt));

    const size_t childStart = childLocation->start.offset.value();
    const size_t childEnd = childLocation->end.offset.value();
    EXPECT_LT(childStart, childEnd);
    std::string_view childSubstr = xml.substr(childStart, childEnd - childStart);

    EXPECT_THAT(childSubstr, Eq(R"(<child attr="Hello, world!"></child>)"));
  }
}

TEST_F(XMLNodeTests, GetNodeLocationInvalid) {
  XMLDocument doc;
  XMLNode node = XMLNode::CreateElementNode(doc, "child");
  EXPECT_THAT(node.getNodeLocation(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, NodeLocationAnchorsTrackSourceEdits) {
  constexpr std::string_view kXml = "<root><child/></root>";
  XMLDocument doc = std::move(XMLParser::Parse(kXml).result());
  XMLNode root = *doc.root().firstChild();
  XMLNode child = *root.firstChild();
  const SourceRange originalLocation = *child.getNodeLocation();

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)},
      .replacement = "<!--prefix-->",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);

  const SourceRange movedLocation = *child.getNodeLocation();
  EXPECT_GT(*movedLocation.start.offset, *originalLocation.start.offset);
  EXPECT_EQ(doc.source().substr(*movedLocation.start.offset,
                                *movedLocation.end.offset - *movedLocation.start.offset),
            "<child/>");
}

TEST_F(XMLNodeTests, NodeLocationReturnsNulloptWhenSourceEditInvalidatesStartAnchor) {
  constexpr std::string_view kXml = "<root><child/></root>";
  XMLDocument doc = std::move(XMLParser::Parse(kXml).result());
  XMLNode child = *doc.root().firstChild()->firstChild();
  const SourceRange location = *child.getNodeLocation();

  ASSERT_TRUE(doc.sourceStore()->replace(*location.start.offset - 1, 2, "x").has_value());

  EXPECT_THAT(child.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(child.sourceStartOffset(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, NodeLocationReturnsNulloptWhenSourceEditInvalidatesEndAnchor) {
  constexpr std::string_view kXml = "<root><child/></root>";
  XMLDocument doc = std::move(XMLParser::Parse(kXml).result());
  XMLNode child = *doc.root().firstChild()->firstChild();
  const SourceRange location = *child.getNodeLocation();

  ASSERT_TRUE(
      doc.sourceStore()
          ->replace(*location.start.offset + 1, *location.end.offset - *location.start.offset, "x")
          .has_value());

  EXPECT_THAT(child.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(child.sourceEndOffset(), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, GetAttributeLocation) {
  std::string_view xml = R"(<child attr="Hello, world!"></child>)";

  auto maybeChild = parseAndGetFirstNode(xml);
  ASSERT_TRUE(maybeChild.has_value());

  XMLNode child = std::move(maybeChild.value());
  auto location = child.getAttributeLocation(xml, "attr");
  ASSERT_THAT(location, Ne(std::nullopt));

  const size_t start = location->start.offset.value();
  const size_t end = location->end.offset.value();
  EXPECT_LT(start, end);
  std::string_view foundAttribute = xml.substr(start, end - start);

  EXPECT_THAT(foundAttribute, Eq(R"(attr="Hello, world!")"));

  // Test attribute not found
  auto missingLocation = child.getAttributeLocation(xml, "missing");
  EXPECT_THAT(missingLocation, Eq(std::nullopt));
}

TEST_F(XMLNodeTests, GetAttributeLocationInvalid) {
  std::string_view mismatchedXml = R"(<child attr="Hello, world!"></child>)";

  XMLDocument doc;
  XMLNode node = XMLNode::CreateElementNode(doc, "child");

  auto location = node.getAttributeLocation(mismatchedXml, "attr");
  EXPECT_THAT(location, Eq(std::nullopt));

  // Try with a source offset set
  node.setSourceEndOffset(FileOffset::Offset(42));
  EXPECT_THAT(node.getAttributeLocation(mismatchedXml, "attr"), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, AttributeSourceLocationSetClearAndInvalidRangeHandling) {
  constexpr std::string_view kXml = R"(<child attr="Hello"></child>)";
  auto maybeChild = parseAndGetFirstNode(kXml);
  ASSERT_TRUE(maybeChild.has_value());
  XMLNode child = *maybeChild;
  ASSERT_TRUE(child.hasAttribute("attr"));

  const SourceRange fullRange{FileOffset::Offset(kXml.find("attr")),
                              FileOffset::Offset(kXml.find("\">") + 1)};
  const SourceRange valueRange{FileOffset::Offset(kXml.find("Hello")),
                               FileOffset::Offset(kXml.find("Hello") + 5)};
  child.setAttributeSourceLocation("attr", fullRange, valueRange, '\'');

  std::optional<XMLAttributeSourceLocation> sourceLocation =
      child.getAttributeSourceLocation("attr");
  ASSERT_THAT(sourceLocation, Ne(std::nullopt));
  EXPECT_THAT(sourceLocation->fullRange, Eq(fullRange));
  EXPECT_THAT(sourceLocation->valueRange, Eq(valueRange));
  EXPECT_EQ(sourceLocation->quote, '\'');

  child.setAttributeSourceLocation("attr", fullRange,
                                   SourceRange{FileOffset::Offset(kXml.find("Hello") + 6),
                                               FileOffset::Offset(kXml.find("Hello"))},
                                   '"');
  EXPECT_THAT(child.getAttributeSourceLocation("attr"), Eq(std::nullopt));

  child.setAttributeSourceLocation("missing", fullRange, valueRange, '"');
  EXPECT_THAT(child.getAttributeSourceLocation("missing"), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, AttributeSourceLocationRejectsNonUtf8BoundaryRanges) {
  const std::string xml = "<child attr=\"\xC3\xA9\"></child>";
  auto maybeChild = parseAndGetFirstNode(xml);
  ASSERT_TRUE(maybeChild.has_value());
  XMLNode child = *maybeChild;

  const std::size_t attributeOffset = xml.find("attr");
  const std::size_t valueOffset = xml.find("\xC3\xA9");
  ASSERT_NE(attributeOffset, std::string::npos);
  ASSERT_NE(valueOffset, std::string::npos);

  const SourceRange validFullRange{FileOffset::Offset(attributeOffset),
                                   FileOffset::Offset(xml.find("\">") + 1)};
  const SourceRange invalidBoundaryRange{FileOffset::Offset(valueOffset + 1),
                                         FileOffset::Offset(valueOffset + 2)};

  child.setAttributeSourceLocation("attr", invalidBoundaryRange, invalidBoundaryRange, '"');
  EXPECT_THAT(child.getAttributeSourceLocation("attr"), Eq(std::nullopt));

  child.setAttributeSourceLocation("attr", validFullRange, invalidBoundaryRange, '"');
  EXPECT_THAT(child.getAttributeSourceLocation("attr"), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, ProgrammaticAttributeSourceLocationsRemainUnresolvedAndClearable) {
  XMLDocument doc;
  XMLNode child = XMLNode::CreateElementNode(doc, "child");
  child.setAttribute("attr", "Hello");
  const SourceRange fullRange{FileOffset::Offset(1), FileOffset::Offset(13)};
  const SourceRange valueRange{FileOffset::Offset(7), FileOffset::Offset(12)};

  child.setAttributeSourceLocation("attr", fullRange, valueRange, '"');

  EXPECT_THAT(child.getAttributeSourceLocation("attr"), Eq(std::nullopt));
  child.clearAttributeSourceLocation("attr");
  EXPECT_THAT(child.getAttributeSourceLocation("attr"), Eq(std::nullopt));

  XMLNode empty = XMLNode::CreateElementNode(doc, "empty");
  empty.clearAttributeSourceLocation("missing");
  EXPECT_THAT(empty.getAttributeSourceLocation("missing"), Eq(std::nullopt));
}

TEST_F(XMLNodeTests, ClearSourceLocationRemovesNodeAndAttributeSourceAnchors) {
  constexpr std::string_view kXml = R"(<child attr="Hello">text</child>)";
  auto maybeChild = parseAndGetFirstNode(kXml);
  ASSERT_TRUE(maybeChild.has_value());
  XMLNode child = *maybeChild;
  ASSERT_THAT(child.getNodeLocation(), Ne(std::nullopt));
  ASSERT_THAT(child.getAttributeSourceLocation("attr"), Ne(std::nullopt));

  child.clearSourceLocation();

  EXPECT_THAT(child.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(child.getOpeningTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(child.getClosingTagLocation(), Eq(std::nullopt));
  EXPECT_THAT(child.getValueLocation(), Eq(std::nullopt));
  EXPECT_THAT(child.getAttributeSourceLocation("attr"), Eq(std::nullopt));
  EXPECT_THAT(child.getAttribute("attr"), Optional(Eq("Hello")));
}

// ---------------------------------------------------------------------------
// serializeToString tests
// ---------------------------------------------------------------------------

TEST_F(XMLNodeTests, SerializeToString_SelfClosingElement) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "br");
  EXPECT_EQ(el.serializeToString(), "<br/>");
}

TEST_F(XMLNodeTests, SerializeToString_ElementWithAttributes) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "rect");
  el.setAttribute("width", "100");
  el.setAttribute("height", "200");
  const std::string s(std::string_view(el.serializeToString()));
  // Must start with <rect, contain both attributes, and self-close.
  EXPECT_THAT(s, testing::StartsWith("<rect "));
  EXPECT_THAT(s, testing::HasSubstr("width=\"100\""));
  EXPECT_THAT(s, testing::HasSubstr("height=\"200\""));
  EXPECT_THAT(s, testing::EndsWith("/>"));
}

TEST_F(XMLNodeTests, SerializeToString_AttributeEscaping) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "node");
  el.setAttribute("val", "a&b<c>d\"e");
  const std::string s(std::string_view(el.serializeToString()));
  EXPECT_THAT(s, testing::HasSubstr("val=\"a&amp;b&lt;c&gt;d&quot;e\""));
}

TEST_F(XMLNodeTests, SerializeToString_SkipsInvalidAttributeValues) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "node");
  el.setAttribute("valid", "yes");
  el.setAttribute("invalid", std::string("bad\001value", 9));

  const std::string s(std::string_view(el.serializeToString()));

  EXPECT_THAT(s, testing::HasSubstr("valid=\"yes\""));
  EXPECT_THAT(s, testing::Not(testing::HasSubstr("invalid=")));
}

TEST_F(XMLNodeTests, SerializeToString_ElementWithTextChild) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "text");
  XMLNode data = XMLNode::CreateDataNode(doc, "Hello, world!");
  el.appendChild(data);
  EXPECT_EQ(el.serializeToString(), "<text>Hello, world!</text>");
}

TEST_F(XMLNodeTests, SerializeToString_TextDataEscaping) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "p");
  XMLNode data = XMLNode::CreateDataNode(doc, "a<b>&c");
  el.appendChild(data);
  EXPECT_EQ(el.serializeToString(), "<p>a&lt;b&gt;&amp;c</p>");
}

TEST_F(XMLNodeTests, SerializeToString_InvalidTextDataFallsBackToRawValue) {
  XMLDocument doc;
  const std::string invalidText("bad\001value", 9);
  XMLNode data = XMLNode::CreateDataNode(doc, std::string_view(invalidText));

  EXPECT_EQ(data.serializeToString(), invalidText);
}

TEST_F(XMLNodeTests, SerializeToString_NestedElements) {
  XMLDocument doc;
  XMLNode parent = XMLNode::CreateElementNode(doc, "svg");
  XMLNode child = XMLNode::CreateElementNode(doc, "g");
  XMLNode grandchild = XMLNode::CreateElementNode(doc, "rect");
  child.appendChild(grandchild);
  parent.appendChild(child);

  const std::string s(std::string_view(parent.serializeToString()));
  EXPECT_EQ(s,
            "<svg>\n"
            "  <g>\n"
            "    <rect/>\n"
            "  </g>\n"
            "</svg>");
}

TEST_F(XMLNodeTests, SerializeToString_PrettyPrintCanBeDisabledForNestedElements) {
  XMLDocument doc;
  XMLNode parent = XMLNode::CreateElementNode(doc, "svg");
  XMLNode child = XMLNode::CreateElementNode(doc, "g");
  child.appendChild(XMLNode::CreateElementNode(doc, "rect"));
  parent.appendChild(child);

  EXPECT_EQ(parent.serializeToString(0, /*prettyPrint=*/false), "<svg><g><rect/></g></svg>");
}

TEST_F(XMLNodeTests, SerializeToString_DocumentNodeWithAndWithoutPrettyNewlines) {
  XMLDocument doc;
  XMLNode first = XMLNode::CreateElementNode(doc, "a");
  XMLNode second = XMLNode::CreateElementNode(doc, "b");
  doc.root().appendChild(first);
  doc.root().appendChild(second);

  EXPECT_EQ(doc.root().serializeToString(), "<a/>\n<b/>\n");
  EXPECT_EQ(doc.root().serializeToString(0, /*prettyPrint=*/false), "<a/><b/>");
}

TEST_F(XMLNodeTests, SerializeToString_IndentLevel) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "rect");
  // At indent level 2 the element should have 4 leading spaces.
  const std::string s(std::string_view(el.serializeToString(2)));
  EXPECT_EQ(s, "    <rect/>");
}

TEST_F(XMLNodeTests, SerializeToString_Comment) {
  XMLDocument doc;
  XMLNode comment = XMLNode::CreateCommentNode(doc, " this is a comment ");
  EXPECT_EQ(comment.serializeToString(), "<!-- this is a comment -->");
}

TEST_F(XMLNodeTests, SerializeToString_CData) {
  XMLDocument doc;
  XMLNode cdata = XMLNode::CreateCDataNode(doc, "raw <data> & more");
  EXPECT_EQ(cdata.serializeToString(), "<![CDATA[raw <data> & more]]>");
}

TEST_F(XMLNodeTests, SerializeToString_DocType) {
  XMLDocument doc;
  XMLNode dt = XMLNode::CreateDocTypeNode(doc, "svg");
  EXPECT_EQ(dt.serializeToString(), "<!DOCTYPE svg>");
}

TEST_F(XMLNodeTests, SerializeToString_ProcessingInstruction) {
  XMLDocument doc;
  XMLNode pi = XMLNode::CreateProcessingInstructionNode(doc, "xml-stylesheet",
                                                        "type=\"text/css\" href=\"style.css\"");
  EXPECT_EQ(pi.serializeToString(), "<?xml-stylesheet type=\"text/css\" href=\"style.css\"?>");
}

TEST_F(XMLNodeTests, SerializeToString_ProcessingInstructionNoValue) {
  XMLDocument doc;
  XMLNode pi = XMLNode::CreateProcessingInstructionNode(doc, "foo", "");
  EXPECT_EQ(pi.serializeToString(), "<?foo?>");
}

TEST_F(XMLNodeTests, SerializeToString_XMLDeclaration) {
  XMLDocument doc;
  XMLNode decl = XMLNode::CreateXMLDeclarationNode(doc);
  decl.setAttribute("version", "1.0");
  decl.setAttribute("encoding", "UTF-8");
  const std::string s(std::string_view(decl.serializeToString()));
  EXPECT_THAT(s, testing::StartsWith("<?xml "));
  EXPECT_THAT(s, testing::HasSubstr("version=\"1.0\""));
  EXPECT_THAT(s, testing::HasSubstr("encoding=\"UTF-8\""));
  EXPECT_THAT(s, testing::EndsWith("?>"));
}

TEST_F(XMLNodeTests, SerializeToString_XMLDeclarationSkipsInvalidAttributeValues) {
  XMLDocument doc;
  XMLNode decl = XMLNode::CreateXMLDeclarationNode(doc);
  decl.setAttribute("version", "1.0");
  decl.setAttribute("invalid", std::string("bad\001value", 9));

  const std::string s(std::string_view(decl.serializeToString()));

  EXPECT_THAT(s, testing::HasSubstr("version=\"1.0\""));
  EXPECT_THAT(s, testing::Not(testing::HasSubstr("invalid=")));
}

TEST_F(XMLNodeTests, SerializeToString_MixedContent) {
  // Mixed content: text nodes only → inline, no block indentation.
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "span");
  el.appendChild(XMLNode::CreateDataNode(doc, "Hello "));
  el.appendChild(XMLNode::CreateDataNode(doc, "world"));
  EXPECT_EQ(el.serializeToString(), "<span>Hello world</span>");
}

TEST_F(XMLNodeTests, SerializeToString_NamespacedElement) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, XMLQualifiedNameRef("xlink", "href"));
  EXPECT_EQ(el.serializeToString(), "<xlink:href/>");
}

TEST_F(XMLNodeTests, SerializeToString_NamespacedAttribute) {
  XMLDocument doc;
  XMLNode el = XMLNode::CreateElementNode(doc, "use");
  el.setAttribute(XMLQualifiedNameRef("xlink", "href"), "#icon");
  const std::string s(std::string_view(el.serializeToString()));
  EXPECT_THAT(s, testing::HasSubstr("xlink:href=\"#icon\""));
}

// ---------------------------------------------------------------------------
// Round-trip test
// ---------------------------------------------------------------------------

namespace {

/// Find the first child of `parent` that is an Element node, skipping whitespace Data nodes that
/// are injected by the serializer's block indentation.
std::optional<XMLNode> FirstElementChild(const XMLNode& parent) {
  for (std::optional<XMLNode> child = parent.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() == XMLNode::Type::Element) {
      return child;
    }
  }
  return std::nullopt;
}

/// Find the next sibling that is an Element node.
std::optional<XMLNode> NextElementSibling(const XMLNode& node) {
  for (std::optional<XMLNode> sib = node.nextSibling(); sib.has_value(); sib = sib->nextSibling()) {
    if (sib->type() == XMLNode::Type::Element) {
      return sib;
    }
  }
  return std::nullopt;
}

}  // namespace

TEST_F(XMLNodeTests, SerializeToString_RoundTrip) {
  // Build a tree programmatically, serialize it, then re-parse and verify structure.
  XMLDocument doc;
  XMLNode root = XMLNode::CreateElementNode(doc, "svg");
  root.setAttribute("xmlns", "http://www.w3.org/2000/svg");
  root.setAttribute("width", "100");

  XMLNode g = XMLNode::CreateElementNode(doc, "g");
  g.setAttribute("id", "layer1");

  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  rect.setAttribute("x", "10");
  rect.setAttribute("y", "20");

  XMLNode text = XMLNode::CreateElementNode(doc, "text");
  text.appendChild(XMLNode::CreateDataNode(doc, "Hello & <world>"));

  g.appendChild(rect);
  g.appendChild(text);
  root.appendChild(g);

  const RcString serialized = root.serializeToString();

  // Re-parse the serialized string.
  ParseResult<XMLDocument> maybeDoc = XMLParser::Parse(serialized);
  ASSERT_THAT(maybeDoc, NoParseError());

  XMLDocument reparsed = std::move(maybeDoc.result());
  XMLNode reparsedRoot = reparsed.root();

  // The document root should have one child (the <svg> element).
  // Note: block indentation adds whitespace Data nodes around element children, so we
  // use FirstElementChild / NextElementSibling to skip them.
  ASSERT_THAT(reparsedRoot.firstChild(), Ne(std::nullopt));
  XMLNode svgEl = *reparsedRoot.firstChild();
  EXPECT_THAT(svgEl.tagName(), Eq("svg"));
  EXPECT_THAT(svgEl.getAttribute("width"), Optional(Eq("100")));

  // <svg> → first element child is <g>
  std::optional<XMLNode> maybeGEl = FirstElementChild(svgEl);
  ASSERT_THAT(maybeGEl, Ne(std::nullopt));
  XMLNode gEl = *maybeGEl;
  EXPECT_THAT(gEl.tagName(), Eq("g"));
  EXPECT_THAT(gEl.getAttribute("id"), Optional(Eq("layer1")));

  // <g> → first element child is <rect>
  std::optional<XMLNode> maybeRectEl = FirstElementChild(gEl);
  ASSERT_THAT(maybeRectEl, Ne(std::nullopt));
  XMLNode rectEl = *maybeRectEl;
  EXPECT_THAT(rectEl.tagName(), Eq("rect"));
  EXPECT_THAT(rectEl.getAttribute("x"), Optional(Eq("10")));
  EXPECT_THAT(rectEl.getAttribute("y"), Optional(Eq("20")));

  // <g> → second element child is <text>
  std::optional<XMLNode> maybeTextEl = NextElementSibling(rectEl);
  ASSERT_THAT(maybeTextEl, Ne(std::nullopt));
  XMLNode textEl = *maybeTextEl;
  EXPECT_THAT(textEl.tagName(), Eq("text"));

  // <text> → first child is a Data node with unescaped value (no block indent - text-only children)
  ASSERT_THAT(textEl.firstChild(), Ne(std::nullopt));
  XMLNode dataNode = *textEl.firstChild();
  EXPECT_EQ(dataNode.type(), XMLNode::Type::Data);
  EXPECT_THAT(dataNode.value(), Optional(Eq("Hello & <world>")));
}

// ---------------------------------------------------------------------------
// Entities that share the tree but are not XML nodes
// ---------------------------------------------------------------------------

namespace {

/// Attach an entity to \p parent that carries a \ref donner::components::TreeComponent but no XML
/// node type, the shape the renderer produces when it instantiates `<use>` content into the tree.
/// Such an entity is part of the entity tree but not part of the XML document, so the XML node
/// accessors must not surface it.
void AppendNonXmlTreeChild(XMLDocument& document, const XMLNode& parent,
                           const XMLQualifiedNameRef& tagName) {
  Registry& registry = document.registry();
  const Entity entity = registry.create();
  registry.emplace<donner::components::TreeComponent>(entity, tagName);
  registry.get<donner::components::TreeComponent>(parent.entityHandle().entity())
      .appendChild(registry, entity);
}

/// Tag names reached by walking \p parent with firstChild()/nextSibling(), in document order.
std::vector<XMLQualifiedName> ForwardChildTagNames(const XMLNode& parent) {
  std::vector<XMLQualifiedName> names;
  for (std::optional<XMLNode> child = parent.firstChild(); child.has_value();
       child = child->nextSibling()) {
    names.push_back(child->tagName());
  }
  return names;
}

/// Tag names reached by walking \p parent with lastChild()/previousSibling(), in reverse order.
std::vector<XMLQualifiedName> ReverseChildTagNames(const XMLNode& parent) {
  std::vector<XMLQualifiedName> names;
  for (std::optional<XMLNode> child = parent.lastChild(); child.has_value();
       child = child->previousSibling()) {
    names.push_back(child->tagName());
  }
  return names;
}

/// Tag name of \p node's XML parent, or "(none)" when it has none. `std::optional<XMLNode>` has no
/// printer, so asserting on it directly reports a raw byte dump instead of the offending parent.
std::string ParentTagName(const XMLNode& node) {
  const std::optional<XMLNode> parent = node.parentElement();
  return parent.has_value() ? std::string(parent->tagName().name) : std::string("(none)");
}

}  // namespace

TEST_F(XMLNodeTests, ChildTraversalSkipsNonXmlTreeEntities) {
  XMLDocument doc;
  XMLNode svg = XMLNode::CreateElementNode(doc, "svg");
  doc.root().appendChild(svg);

  AppendNonXmlTreeChild(doc, svg, "generated-leading");
  svg.appendChild(XMLNode::CreateElementNode(doc, "rect"));
  AppendNonXmlTreeChild(doc, svg, "generated-middle");
  svg.appendChild(XMLNode::CreateElementNode(doc, "circle"));
  AppendNonXmlTreeChild(doc, svg, "generated-trailing");

  EXPECT_THAT(ForwardChildTagNames(svg),
              ElementsAre(XMLQualifiedNameRef("rect"), XMLQualifiedNameRef("circle")));
  EXPECT_THAT(ReverseChildTagNames(svg),
              ElementsAre(XMLQualifiedNameRef("circle"), XMLQualifiedNameRef("rect")));
}

TEST_F(XMLNodeTests, ParentElementIsEmptyForNonXmlTreeParent) {
  XMLDocument doc;
  XMLNode svg = XMLNode::CreateElementNode(doc, "svg");
  doc.root().appendChild(svg);
  AppendNonXmlTreeChild(doc, svg, "generated");

  Registry& registry = doc.registry();
  const Entity generated =
      registry.get<donner::components::TreeComponent>(svg.entityHandle().entity()).firstChild();
  XMLNode adopted = XMLNode::CreateElementNode(doc, "rect");
  registry.get<donner::components::TreeComponent>(generated).appendChild(
      registry, adopted.entityHandle().entity());

  EXPECT_THAT(ParentTagName(adopted), Eq("(none)"));
}

TEST_F(XMLNodeTests, SerializeToStringOmitsNonXmlTreeEntities) {
  XMLDocument doc;
  XMLNode svg = XMLNode::CreateElementNode(doc, "svg");
  doc.root().appendChild(svg);
  svg.appendChild(XMLNode::CreateElementNode(doc, "rect"));
  AppendNonXmlTreeChild(doc, svg, "generated");

  EXPECT_THAT(std::string(std::string_view(svg.serializeToString(0, /*prettyPrint=*/false))),
              Eq("<svg><rect/></svg>"));
}

TEST_F(XMLNodeTests, SerializeToStringKeepsTextInlineWhenOnlyNonXmlTreeChildrenAreElements) {
  XMLDocument doc;
  XMLNode text = XMLNode::CreateElementNode(doc, "text");
  doc.root().appendChild(text);
  text.appendChild(XMLNode::CreateDataNode(doc, "Hello"));
  AppendNonXmlTreeChild(doc, text, "generated");

  // Block indentation applies only when a real XML element child exists, so the text stays inline.
  EXPECT_THAT(std::string(std::string_view(text.serializeToString(0, /*prettyPrint=*/true))),
              Eq("<text>Hello</text>"));
}

TEST_F(XMLNodeTests, SerializeToStringStillIndentsAlongsideNonXmlTreeChildren) {
  XMLDocument doc;
  XMLNode text = XMLNode::CreateElementNode(doc, "text");
  doc.root().appendChild(text);
  text.appendChild(XMLNode::CreateDataNode(doc, "Hello"));
  AppendNonXmlTreeChild(doc, text, "generated");
  text.appendChild(XMLNode::CreateElementNode(doc, "tspan"));

  EXPECT_THAT(std::string(std::string_view(text.serializeToString(0, /*prettyPrint=*/true))),
              Eq("<text>\n  Hello\n  <tspan/>\n</text>"));
}

TEST_F(XMLNodeTests, ValueLocationIgnoresNonXmlTreeEntities) {
  ParseResult<XMLDocument> parsed = XMLParser::Parse("<text>ab<tspan/>cd</text>");
  ASSERT_THAT(parsed, NoParseError());
  XMLDocument document = std::move(parsed.result());
  const XMLNode parent = document.root().firstChild().value();
  AppendNonXmlTreeChild(document, parent, "generated");

  // The value location of an element is that of its last text.
  const SourceRange lastText{FileOffset::Offset(16), FileOffset::Offset(18)};
  EXPECT_THAT(parent.getValueLocation(), Optional(Eq(lastText)));
  EXPECT_THAT(parent.lastChild().value().getValueLocation(), Optional(Eq(lastText)));
}

TEST_F(XMLNodeTests, ProjectedTextIgnoresNonXmlTreeEntities) {
  ParseResult<XMLDocument> parsed = XMLParser::Parse("<text>ab<tspan/>cd</text>");
  ASSERT_THAT(parsed, NoParseError());
  XMLDocument document = std::move(parsed.result());
  const XMLNode parent = document.root().firstChild().value();
  parent.firstChild().value().removeForProjection();
  parent.lastChild().value().removeForProjection();
  AppendNonXmlTreeChild(document, parent, "generated");

  using Text = XMLNode::ProjectedTextChild;
  EXPECT_THAT(parent.projectedTextChildren(),
              ElementsAre(AllOf(Field(&Text::start, Eq(6u)), Field(&Text::end, Eq(8u))),
                          AllOf(Field(&Text::start, Eq(16u)), Field(&Text::end, Eq(18u)))));
  const SourceRange decoded{FileOffset::Offset(2), FileOffset::Offset(4)};
  const SourceRange lastText{FileOffset::Offset(16), FileOffset::Offset(18)};
  EXPECT_THAT(parent.mapProjectedTextRange("abcd", decoded), Optional(Eq(lastText)));
}

TEST_F(XMLNodeTests, ReplaceDirectTextPlacesTextBetweenElements) {
  XMLDocument doc;
  XMLNode text = XMLNode::CreateElementNode(doc, "text");
  doc.root().appendChild(text);
  text.appendChild(XMLNode::CreateDataNode(doc, "old"));
  text.appendChild(XMLNode::CreateElementNode(doc, "a"));
  text.appendChild(XMLNode::CreateCommentNode(doc, "note"));
  text.appendChild(XMLNode::CreateCDataNode(doc, "old"));
  text.appendChild(XMLNode::CreateElementNode(doc, "b"));

  const std::vector<XMLNode> added = text.replaceDirectText(
      std::vector<XMLNode::DirectTextPiece>{{.value = "1 < 2", .elementsBefore = 0},
                                            {.value = "3 < 4", .elementsBefore = 1},
                                            {.value = "5", .elementsBefore = 2}});
  EXPECT_THAT(added, testing::SizeIs(3));
  EXPECT_THAT(text.serializeToString(0, /*prettyPrint=*/false),
              Eq("<text>1 &lt; 2<a/><!--note-->3 &lt; 4<b/>5</text>"));

  text.replaceDirectText({});
  EXPECT_THAT(text.serializeToString(0, /*prettyPrint=*/false),
              Eq("<text><a/><!--note--><b/></text>"));
}

}  // namespace donner::xml
