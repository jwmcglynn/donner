#include "donner/base/xml/XMLDocument.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/ParseResult.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/XMLWriter.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/TreeMutationContext.h"
#include "donner/base/xml/components/XMLDocumentContext.h"

using testing::Eq;
using testing::IsEmpty;
using testing::IsNull;
using testing::NotNull;
using testing::Optional;

namespace donner::xml {

namespace internal {

bool IsXmlWhitespace(char ch);
void AppendQualifiedName(std::string& out, const XMLQualifiedNameRef& name);
bool ContainsOffset(const SourceRange& range, std::size_t offset);
std::optional<std::size_t> FindOpeningTagEnd(std::string_view source, std::size_t tagStart);
std::optional<std::size_t> FindDirtyOpeningTagEnd(std::string_view source, std::size_t tagStart,
                                                  std::size_t nodeEnd);
std::optional<std::size_t> FindClosingTagStart(std::string_view source, std::size_t nodeEnd);
bool IsRawTextLikeNode(XMLNode::Type type);
std::string SerializeAttributeInsertion(std::string_view source, std::size_t insertionOffset,
                                        const XMLQualifiedName& name,
                                        std::string_view escapedValue);
std::optional<SourceRange> ShiftRangeLeft(SourceRange range, std::size_t amount);
bool IsXmlSpace(char ch);
std::string ClosingTagFor(const XMLNode& node);
bool SourceHasClosingTagAt(std::string_view source, std::size_t offset,
                           std::string_view closingTag);
std::optional<std::size_t> FindParentClosingTagInsertionOffset(const XMLDocument& document,
                                                               const XMLNode& parent);
SourceRange OffsetRange(SourceRange range, std::size_t sourceOffsetBase);
std::optional<RcString> ElementId(const XMLNode& node);
std::optional<std::size_t> FindReusableChild(const XMLNode& parsedChild,
                                             const std::vector<XMLNode>& oldChildren,
                                             const std::vector<bool>& usedChildren);
bool HasCompatibleNodeIdentity(const XMLNode& target, const XMLNode& parsedNode);
void AddUnreparsedSpan(XMLDocument& document, std::size_t start, std::size_t end,
                       ParseDiagnostic diagnostic);

}  // namespace internal

namespace {

/// The type of an optional node, so an unexpected node prints what it is.
std::optional<XMLNode::Type> NodeType(const std::optional<XMLNode>& node) {
  return node ? std::optional<XMLNode::Type>(node->type()) : std::nullopt;
}

/// Parse \p xml and return the resulting source-backed document, asserting no parse error.
XMLDocument ParseDocument(std::string_view xml, const XMLParser::Options& options = {}) {
  ParseResult<XMLDocument> maybeDocument = XMLParser::Parse(xml, options);
  EXPECT_THAT(maybeDocument, NoParseError());
  return std::move(maybeDocument.result());
}

/// The \p index-th element child of \p parent, skipping any whitespace/text nodes. Used by
/// the source-formatting tests, whose fixtures are laid out across indented lines and thus
/// carry inter-element whitespace text nodes.
XMLNode ElementChild(const XMLNode& parent, std::size_t index) {
  std::size_t seen = 0;
  for (std::optional<XMLNode> child = parent.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() != XMLNode::Type::Element) {
      continue;
    }
    if (seen == index) {
      return *child;
    }
    ++seen;
  }
  ADD_FAILURE() << "no element child at index " << index;
  return parent;
}

/// Returns true when \p result carries a diagnostic whose reason contains \p needle.
MATCHER_P(DiagnosticReasonContains, needle, "") {
  if (!arg.diagnostic.has_value()) {
    *result_listener << "result has no diagnostic";
    return false;
  }

  const std::string reason(arg.diagnostic->reason);
  *result_listener << "diagnostic reason is \"" << reason << "\"";
  return reason.find(std::string(needle)) != std::string::npos;
}

/// Matches an \ref ApplySourceEditResult whose operation was fully applied.
MATCHER(WasApplied, "") {
  *result_listener << (arg.applied ? "which was applied" : "which was not applied");
  if (arg.diagnostic.has_value()) {
    *result_listener << ", diagnostic " << *arg.diagnostic;
  }
  return arg.applied;
}

std::vector<XMLMutation::Kind> MutationKinds(const ApplySourceEditResult& result) {
  std::vector<XMLMutation::Kind> kinds;
  kinds.reserve(result.mutations.size());
  for (const XMLMutation& mutation : result.mutations) {
    kinds.push_back(mutation.kind);
  }
  return kinds;
}

void ExpectSourceRangeOffsets(const SourceRange& range, std::size_t expectedStart,
                              std::size_t expectedEnd) {
  ASSERT_TRUE(range.start.offset.has_value());
  ASSERT_TRUE(range.end.offset.has_value());
  EXPECT_EQ(*range.start.offset, expectedStart);
  EXPECT_EQ(*range.end.offset, expectedEnd);
}

void ExpectRejectedInsert(XMLDocument& doc, XMLNode parent, XMLNode node,
                          std::string_view diagnostic) {
  const std::string sourceBefore(doc.source());
  const std::string treeBefore = WriteXmlNode(doc.root()).value();
  const std::uint64_t versionBefore = doc.sourceVersion();
  const std::optional<XMLNode> parentBefore = node.parentElement();
  const std::optional<SourceRange> locationBefore = node.getNodeLocation();
  ApplySourceEditResult result = doc.insertNode(parent, node);
  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains(diagnostic));
  EXPECT_THAT(result.mutations, IsEmpty());
  EXPECT_THAT(result.sourceDeltas, IsEmpty());
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_EQ(WriteXmlNode(doc.root()).value(), treeBefore);
  EXPECT_THAT(node.parentElement(), Eq(parentBefore));
  EXPECT_THAT(node.getNodeLocation(), Eq(locationBefore));
}

}  // namespace

class XMLDocumentTests : public testing::Test {};

namespace {

void ExpectInvalidRawEditAndValidReplacement(std::string_view source, std::string_view marker,
                                             bool insertOnly, std::string_view prefix,
                                             std::string_view suffix, ReparseScope scope,
                                             std::string_view invalid) {
  XMLDocument document = ParseDocument(source, XMLParser::Options::ParseAll());
  XMLNode root = document.root().firstChild().value();
  XMLNode tracked = root.firstChild().value();
  const std::string treeBefore = WriteXmlNode(document.root()).value();
  const auto versionBefore = document.sourceVersion();
  const size_t start = document.source().find(marker);
  ASSERT_NE(start, std::string_view::npos);
  const SourceRange range{FileOffset::Offset(start),
                          FileOffset::Offset(start + (insertOnly ? 0 : marker.size()))};
  const auto rejected = document.applySourceEdit(XMLEditIntent{
      .range = range,
      .replacement = std::string(prefix) + std::string(invalid) + std::string(suffix),
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(rejected.applied);
  EXPECT_EQ(rejected.scope, scope);
  EXPECT_THAT(rejected, DiagnosticReasonContains("Invalid source replacement"));
  EXPECT_TRUE(rejected.sourceDeltas.empty());
  EXPECT_TRUE(rejected.mutations.empty());
  EXPECT_EQ(document.source(), source);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
  EXPECT_EQ(root.firstChild(), tracked);
  EXPECT_EQ(WriteXmlNode(document.root()).value(), treeBefore);
  EXPECT_FALSE(document.sourceDiagnostic());

  const auto accepted = document.applySourceEdit(XMLEditIntent{
      .range = range,
      .replacement = std::string(prefix) + "fixed\xC3\xA9" + std::string(suffix),
      .sourceVersion = versionBefore,
  });
  EXPECT_TRUE(accepted.applied);
  EXPECT_EQ(accepted.scope, scope);
  EXPECT_FALSE(accepted.diagnostic);
  EXPECT_FALSE(document.sourceDiagnostic());
  EXPECT_EQ(root.firstChild(), tracked);
  EXPECT_THAT(WriteXmlNode(document.root()).value(), testing::HasSubstr("fixed\xC3\xA9"));
}

}  // namespace

TEST_F(XMLDocumentTests, RawInputEditsRejectInvalidBytesTransactionallyEveryLocalScope) {
  for (const std::string_view invalid : {"\x80", "\x0B"}) {
    SCOPED_TRACE(static_cast<unsigned int>(static_cast<unsigned char>(invalid.front())));
    ExpectInvalidRawEditAndValidReplacement("<root><child a='ok'/><other/></root>", "ok", false, "",
                                            "", ReparseScope::AttributeValue, invalid);
    ExpectInvalidRawEditAndValidReplacement("<root><child a='ok'/><other/></root>", "/>", true,
                                            " b='", "'", ReparseScope::OpeningTag, invalid);
    ExpectInvalidRawEditAndValidReplacement("<root><child>ok</child><other/></root>", "ok", false,
                                            "", "", ReparseScope::TextNode, invalid);
    ExpectInvalidRawEditAndValidReplacement("<root><!--ok--><other/></root>", "ok", false, "", "",
                                            ReparseScope::TextNode, invalid);
    ExpectInvalidRawEditAndValidReplacement("<root><![CDATA[ok]]><other/></root>", "ok", false, "",
                                            "", ReparseScope::TextNode, invalid);
    ExpectInvalidRawEditAndValidReplacement("<root><?p ok?><other/></root>", "ok", false, "", "",
                                            ReparseScope::TextNode, invalid);
    ExpectInvalidRawEditAndValidReplacement("<root><host><old/></host><other/></root>", "<old/>",
                                            true, "<more>", "</more>", ReparseScope::ElementSubtree,
                                            invalid);
  }
}

TEST_F(XMLDocumentTests, RawInputMalformedDraftDoesNotBlockUnrelatedLocalEdit) {
  XMLDocument document = ParseDocument("<root><a v='old'/><b v='good'/></root>");
  XMLNode first = document.root().firstChild()->firstChild().value();
  XMLNode second = first.nextSibling().value();
  const size_t firstOffset = document.source().find("old");
  const auto failed = document.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(firstOffset), FileOffset::Offset(firstOffset + 3)},
      .replacement = "&#xB;",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(failed.applied);
  ASSERT_TRUE(failed.diagnostic);
  EXPECT_THAT(failed, DiagnosticReasonContains("Invalid numeric character entity"));
  EXPECT_EQ(failed.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(first.getAttribute("v"), Optional(RcString("old")));
  const size_t secondOffset = document.source().find("good");
  const auto accepted = document.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(secondOffset), FileOffset::Offset(secondOffset + 4)},
      .replacement = "new",
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_TRUE(accepted.applied);
  EXPECT_EQ(accepted.scope, ReparseScope::AttributeValue);
  EXPECT_FALSE(accepted.diagnostic);
  EXPECT_TRUE(document.sourceDiagnostic());
  EXPECT_THAT(second.getAttribute("v"), Optional(RcString("new")));
  EXPECT_THAT(first.getAttribute("v"), Optional(RcString("old")));
  EXPECT_EQ(document.root().firstChild()->firstChild(), first);
  EXPECT_EQ(first.nextSibling(), second);
  const auto attributeLocation = first.getAttributeSourceLocation("v");
  ASSERT_TRUE(attributeLocation);
  ASSERT_TRUE(attributeLocation->valueRange.start.offset);
  ASSERT_TRUE(attributeLocation->valueRange.end.offset);
  EXPECT_EQ(failed.diagnostic->range.start.offset, attributeLocation->valueRange.start.offset);
  EXPECT_EQ(failed.diagnostic->range.end.offset, attributeLocation->valueRange.end.offset);

  const size_t repairOffset = document.source().find("&#xB;");
  ASSERT_NE(repairOffset, std::string_view::npos);
  const auto repaired = document.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(repairOffset), FileOffset::Offset(repairOffset + 5)},
      .replacement = "fixed",
      .sourceVersion = document.sourceVersion(),
  });
  EXPECT_TRUE(repaired.applied);
  EXPECT_FALSE(repaired.diagnostic);
  EXPECT_FALSE(document.sourceDiagnostic());
  EXPECT_THAT(first.getAttribute("v"), Optional(RcString("fixed")));
  EXPECT_EQ(document.root().firstChild()->firstChild(), first);
  EXPECT_EQ(first.nextSibling(), second);
}

TEST_F(XMLDocumentTests, RawInputSplitUtf8ScalarIsRejectedBeforeWholeScalarReplacement) {
  constexpr std::string_view source = "<root><child>\xC3\xA9</child></root>";
  XMLDocument document = ParseDocument(source);
  XMLNode child = document.root().firstChild()->firstChild().value();
  XMLNode text = child.firstChild().value();
  const auto versionBefore = document.sourceVersion();
  const std::string treeBefore = WriteXmlNode(document.root()).value();
  const size_t lead = document.source().find("\xC3\xA9");
  const auto rejected = document.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(lead + 1), FileOffset::Offset(lead + 2)},
      .replacement = "",
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains("Invalid source replacement"));
  EXPECT_EQ(rejected.scope, ReparseScope::TextNode);
  EXPECT_TRUE(rejected.sourceDeltas.empty());
  EXPECT_TRUE(rejected.mutations.empty());
  EXPECT_EQ(document.source(), source);
  EXPECT_EQ(document.sourceVersion(), versionBefore);
  EXPECT_EQ(WriteXmlNode(document.root()).value(), treeBefore);
  EXPECT_FALSE(document.sourceDiagnostic());
  EXPECT_EQ(child.firstChild(), text);

  const auto accepted = document.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(lead), FileOffset::Offset(lead + 2)},
      .replacement = "\xF0\x9F\x99\x82",
      .sourceVersion = versionBefore,
  });
  EXPECT_TRUE(accepted.applied);
  EXPECT_FALSE(accepted.diagnostic);
  EXPECT_FALSE(document.sourceDiagnostic());
  EXPECT_EQ(child.firstChild(), text);
  EXPECT_THAT(text.value(), Optional(RcString("\xF0\x9F\x99\x82")));
}

//
// Construction / accessors.
//

TEST_F(XMLDocumentTests, DefaultConstructedDocumentHasDocumentRootAndNoSource) {
  XMLDocument doc;

  EXPECT_EQ(doc.root().type(), XMLNode::Type::Document);
  EXPECT_FALSE(doc.hasSourceStore());
  EXPECT_THAT(doc.source(), IsEmpty());
  EXPECT_EQ(doc.sourceVersion(), 0u);
  EXPECT_THAT(doc.sourceStore(), IsNull());

  const auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  EXPECT_EQ(context.maximumSourceEditTreeNodes, XMLParser::Options().maxElements);
  EXPECT_EQ(context.maximumSourceEditTreeDepth, XMLParser::Options().maxNestingDepth);
  EXPECT_EQ(context.maximumSourceEditTotalAttributes, XMLParser::Options().maxTotalAttributes);

  // const overload also returns nullptr.
  const XMLDocument& constDoc = doc;
  EXPECT_THAT(constDoc.sourceStore(), IsNull());
}

TEST_F(XMLDocumentTests, SourceDiagnosticIsEmptyForFreshDocuments) {
  XMLDocument defaultDoc;
  EXPECT_FALSE(defaultDoc.sourceDiagnostic().has_value());

  XMLDocument parsedDoc = ParseDocument("<root><child/></root>");
  EXPECT_FALSE(parsedDoc.sourceDiagnostic().has_value());
}

TEST_F(XMLDocumentTests, SetSourceRejectsIntentsFromEarlierSourceVersions) {
  for (int editCount : {0, 2}) {
    SCOPED_TRACE(editCount);
    XMLDocument doc = ParseDocument("<root id=\"a\"/>");
    const std::size_t valueOffset = doc.source().find("id=\"") + 4;
    for (int index = 0; index < editCount; ++index) {
      ASSERT_TRUE(doc.sourceStore()->replace(valueOffset, 1, index % 2 ? "a" : "x").has_value());
    }

    const std::uint64_t staleVersion = doc.sourceVersion();
    const XMLEditIntent staleIntent{
        .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 1)},
        .replacement = "z",
        .sourceVersion = staleVersion,
    };
    doc.setSource("<root id=\"b\"/>");
    for (int index = 0; index < editCount; ++index) {
      ASSERT_TRUE(doc.sourceStore()->replace(valueOffset, 1, index % 2 ? "b" : "y").has_value());
    }

    EXPECT_GT(doc.sourceVersion(), staleVersion);
    const std::string sourceBefore(doc.source());
    ApplySourceEditResult result = doc.applySourceEdit(staleIntent);
    EXPECT_FALSE(result.applied);
    EXPECT_THAT(result, DiagnosticReasonContains("Source version mismatch"));
    EXPECT_EQ(doc.source(), sourceBefore);
  }
}

TEST_F(XMLDocumentTests, SetSourceInvalidatesOldNodeSourceLocations) {
  XMLDocument doc = ParseDocument("<root id=\"a\"><child/></root>");
  ASSERT_TRUE(doc.root().firstChild().has_value());
  XMLNode root = *doc.root().firstChild();
  ASSERT_TRUE(root.firstChild().has_value());
  XMLNode child = *root.firstChild();
  ASSERT_TRUE(root.getNodeLocation().has_value());
  ASSERT_TRUE(root.getAttributeSourceLocation("id").has_value());
  ASSERT_TRUE(child.getNodeLocation().has_value());
  child.remove();
  ASSERT_TRUE(child.getNodeLocation().has_value());

  doc.setSource("<root id=\"b\"><other/></root>");

  EXPECT_FALSE(root.getNodeLocation().has_value());
  EXPECT_FALSE(root.getAttributeSourceLocation("id").has_value());
  EXPECT_FALSE(child.getNodeLocation().has_value());
}

TEST_F(XMLDocumentTests, SourceDiagnosticRecordsUnclassifiedEditsUntilCovered) {
  XMLDocument doc = ParseDocument("<root><child id=\"c\"/></root>");
  const std::size_t closeOffset = doc.source().find("</root>");
  ASSERT_NE(closeOffset, std::string_view::npos);

  // Deleting the root close tag classifies nowhere: the bytes change, the tree keeps its
  // last-valid state, and the failure is recorded for staleness gates.
  ApplySourceEditResult failed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(closeOffset), FileOffset::Offset(closeOffset + 7)},
      .replacement = "",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(failed.applied);
  ASSERT_TRUE(failed.diagnostic.has_value());
  EXPECT_THAT(std::string(doc.source()), testing::Not(testing::HasSubstr("</root>")));
  ASSERT_TRUE(doc.root().firstChild().has_value());
  EXPECT_EQ(doc.root().firstChild()->tagName(), XMLQualifiedNameRef("root"));
  ASSERT_TRUE(doc.sourceDiagnostic().has_value());
  EXPECT_EQ(doc.sourceDiagnostic()->reason, failed.diagnostic->reason);

  // A later attribute-value success elsewhere revalidates only its own fragment: the
  // broken span stays.
  const std::size_t valueOffset = doc.source().find("id=\"c\"") + 4;
  ApplySourceEditResult elsewhere = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 1)},
      .replacement = "d",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(elsewhere.applied);
  EXPECT_EQ(elsewhere.scope, ReparseScope::AttributeValue);
  EXPECT_FALSE(elsewhere.diagnostic.has_value());
  EXPECT_TRUE(doc.sourceDiagnostic().has_value());

  // Retyping the close does not incrementally reconcile: no narrow scope covers a lone
  // close tag at end of source, so the failure persists until the caller reparses fresh
  // (the editor remounts on Document-scope results for exactly this reason).
  ApplySourceEditResult retyped = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(doc.source().size()),
                           FileOffset::Offset(doc.source().size())},
      .replacement = "</root>",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(retyped.applied);
  EXPECT_TRUE(retyped.diagnostic.has_value());
  EXPECT_TRUE(doc.sourceDiagnostic().has_value());
}

TEST_F(XMLDocumentTests, SourceDiagnosticClearsOnlyOnCoveringRepair) {
  XMLDocument doc = ParseDocument("<root><a x=\"1\" y=\"2\"/><b/></root>");
  auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  const std::size_t tagOffset = doc.source().find("<a ");
  ASSERT_NE(tagOffset, std::string_view::npos);

  // An empty span strictly inside a successfully reparsed tag clears: the reparse
  // re-derives everything around the point.
  const std::size_t yOffset = doc.source().find("y=\"2\"");
  ASSERT_NE(yOffset, std::string_view::npos);
  context.unreparsedSpans.push_back(
      {yOffset + 3, yOffset + 3,
       ParseDiagnostic::Error(
           "seeded", SourceRange{FileOffset::Offset(yOffset + 3), FileOffset::Offset(yOffset + 3)}),
       1});
  ASSERT_TRUE(doc.sourceDiagnostic().has_value());
  ApplySourceEditResult repaired = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(yOffset), FileOffset::Offset(yOffset + 1)},
      .replacement = "z",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(repaired.applied);
  EXPECT_EQ(repaired.scope, ReparseScope::OpeningTag);
  EXPECT_FALSE(repaired.diagnostic.has_value());
  EXPECT_FALSE(doc.sourceDiagnostic().has_value());

  // An empty span exactly at the tag's end boundary stays: a reparse does not see past
  // its edges, so absence at the boundary is still unvalidated.
  const std::size_t tagEnd = doc.source().find("/>", tagOffset) + 2;
  context.unreparsedSpans.push_back(
      {tagEnd, tagEnd,
       ParseDiagnostic::Error("seeded",
                              SourceRange{FileOffset::Offset(tagEnd), FileOffset::Offset(tagEnd)}),
       2});
  const std::size_t xOffset = doc.source().find("x=\"1\"");
  ASSERT_NE(xOffset, std::string_view::npos);
  ApplySourceEditResult adjacent = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(xOffset), FileOffset::Offset(xOffset + 1)},
      .replacement = "w",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(adjacent.applied);
  EXPECT_EQ(adjacent.scope, ReparseScope::OpeningTag);
  EXPECT_FALSE(adjacent.diagnostic.has_value());
  EXPECT_TRUE(doc.sourceDiagnostic().has_value());
}

TEST_F(XMLDocumentTests, SourceDiagnosticTracksIndependentSpansSeparately) {
  XMLDocument doc = ParseDocument("<root><a x=\"1\"/><b y=\"2\"/></root>");

  // Break `a` with an unbalanced quote in its value (attribute scope).
  const std::size_t aValue = doc.source().find("x=\"1\"") + 3;
  ApplySourceEditResult firstFailed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(aValue), FileOffset::Offset(aValue + 1)},
      .replacement = "b\"a",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(firstFailed.applied);
  EXPECT_EQ(firstFailed.scope, ReparseScope::AttributeValue);
  ASSERT_TRUE(firstFailed.diagnostic.has_value());

  // Break `b` the same way: an independent span.
  const std::size_t bValue = doc.source().find("y=\"2\"") + 3;
  ApplySourceEditResult secondFailed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(bValue), FileOffset::Offset(bValue + 1)},
      .replacement = "d\"c",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(secondFailed.applied);
  EXPECT_EQ(secondFailed.scope, ReparseScope::AttributeValue);
  ASSERT_TRUE(secondFailed.diagnostic.has_value());

  // Fixing the first span leaves the second pending with its own reason.
  const std::size_t brokenA = doc.source().find("b\"a");
  ASSERT_NE(brokenA, std::string_view::npos);
  ApplySourceEditResult firstFixed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(brokenA), FileOffset::Offset(brokenA + 3)},
      .replacement = "1",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(firstFixed.applied);
  EXPECT_FALSE(firstFixed.diagnostic.has_value());
  ASSERT_TRUE(doc.sourceDiagnostic().has_value());
  EXPECT_EQ(doc.sourceDiagnostic()->reason, secondFailed.diagnostic->reason);

  const std::size_t brokenB = doc.source().find("d\"c");
  ASSERT_NE(brokenB, std::string_view::npos);
  ApplySourceEditResult secondFixed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(brokenB), FileOffset::Offset(brokenB + 3)},
      .replacement = "2",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(secondFixed.applied);
  EXPECT_FALSE(secondFixed.diagnostic.has_value());
  EXPECT_FALSE(doc.sourceDiagnostic().has_value());
}

TEST_F(XMLDocumentTests, DomRemovalKeepsAbuttingGapSpan) {
  XMLDocument doc = ParseDocument("<root><a/><b/></root>");
  auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  const std::size_t bStart = doc.source().find("<b/>");
  ASSERT_NE(bStart, std::string_view::npos);

  // A gap exactly at the removal start outlives the deleted bytes beside it: the
  // missing bytes are still missing after the node is gone.
  context.unreparsedSpans.push_back(
      {bStart, bStart,
       ParseDiagnostic::Error("seeded",
                              SourceRange{FileOffset::Offset(bStart), FileOffset::Offset(bStart)}),
       1});
  XMLNode root = doc.root().firstChild().value();
  ApplySourceEditResult removed = doc.removeNode(ElementChild(root, 1));
  ASSERT_TRUE(removed.applied);
  EXPECT_TRUE(doc.sourceDiagnostic().has_value());
}

TEST_F(XMLDocumentTests, DomRemovalConsumesBrokenBytesSpan) {
  XMLDocument doc = ParseDocument("<root><a/><b/></root>");
  auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  const std::size_t bStart = doc.source().find("<b/>");
  ASSERT_NE(bStart, std::string_view::npos);

  // Broken bytes fully inside the removed range clear with the mirrored tree content.
  context.unreparsedSpans.push_back(
      {bStart, bStart + 4,
       ParseDiagnostic::Error(
           "seeded", SourceRange{FileOffset::Offset(bStart), FileOffset::Offset(bStart + 4)}),
       1});
  XMLNode root = doc.root().firstChild().value();
  ApplySourceEditResult removed = doc.removeNode(ElementChild(root, 1));
  ASSERT_TRUE(removed.applied);
  EXPECT_FALSE(doc.sourceDiagnostic().has_value());
  EXPECT_THAT(MutationKinds(removed),
              testing::Contains(XMLMutation::Kind::SourceDiagnosticChanged));
}

TEST_F(XMLDocumentTests, UnreparsedSpanMergingKeepsTouchingSeparate) {
  XMLDocument doc = ParseDocument("<root><a/><b/></root>");
  auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  const auto err = [](const char* reason) {
    return ParseDiagnostic::Error(reason,
                                  SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)});
  };

  internal::AddUnreparsedSpan(doc, 0, 5, err("first"));
  internal::AddUnreparsedSpan(doc, 5, 10, err("second"));
  ASSERT_EQ(context.unreparsedSpans.size(), 2u);

  internal::AddUnreparsedSpan(doc, 4, 8, err("third"));
  ASSERT_EQ(context.unreparsedSpans.size(), 1u);
  EXPECT_EQ(context.unreparsedSpans[0].start, 0u);
  EXPECT_EQ(context.unreparsedSpans[0].end, 10u);
  EXPECT_EQ(context.unreparsedSpans[0].diagnostic.reason, "third");

  internal::AddUnreparsedSpan(doc, 0, 10, err("fourth"));
  ASSERT_EQ(context.unreparsedSpans.size(), 1u);
  EXPECT_EQ(context.unreparsedSpans[0].diagnostic.reason, "fourth");
}

TEST_F(XMLDocumentTests, UnreparsedSpansCoalescePastCap) {
  const std::string xml = "<root>" + std::string(70, ' ') + "</root>";
  XMLDocument doc = ParseDocument(xml);
  auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  const auto err = [](const char* reason) {
    return ParseDiagnostic::Error(reason,
                                  SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)});
  };

  for (int i = 0; i < 65; ++i) {
    internal::AddUnreparsedSpan(doc, 10 + i, 10 + i, err("old"));
  }
  internal::AddUnreparsedSpan(doc, 75, 75, err("newest"));

  ASSERT_EQ(context.unreparsedSpans.size(), 1u);
  EXPECT_EQ(context.unreparsedSpans[0].start, 0u);
  EXPECT_EQ(context.unreparsedSpans[0].end, doc.source().size());
  EXPECT_EQ(context.unreparsedSpans[0].diagnostic.reason, "newest");
}

TEST_F(XMLDocumentTests, RootEntityHandleMatchesRootNode) {
  XMLDocument doc;
  EXPECT_EQ(doc.rootEntityHandle(), doc.root().entityHandle());
}

TEST_F(XMLDocumentTests, SharedRegistryIsStable) {
  XMLDocument doc;
  EXPECT_EQ(doc.sharedRegistry().get(), &doc.registry());
}

TEST_F(XMLDocumentTests, CreateFromRegistryRehydratesSameTree) {
  XMLDocument original;
  XMLNode element = XMLNode::CreateElementNode(original, "svg");
  original.root().appendChild(element);

  XMLDocument rehydrated = XMLDocument::CreateFromRegistry(original.sharedRegistry());

  // Both facades wrap the same registry, so they see the same root and children.
  EXPECT_EQ(rehydrated.sharedRegistry().get(), original.sharedRegistry().get());
  EXPECT_EQ(rehydrated.root(), original.root());
  ASSERT_TRUE(rehydrated.root().firstChild().has_value());
  EXPECT_EQ(rehydrated.root().firstChild()->tagName(), XMLQualifiedNameRef("svg"));
}

TEST_F(XMLDocumentTests, CreateFromRegistryInstallsMissingTreeMutationContext) {
  XMLDocument original;
  XMLNode element = XMLNode::CreateElementNode(original, "svg");
  original.root().appendChild(element);
  original.registry().ctx().erase<donner::components::TreeMutationContext>();

  XMLDocument rehydrated = XMLDocument::CreateFromRegistry(original.sharedRegistry());

  EXPECT_TRUE(rehydrated.registry().ctx().contains<donner::components::TreeMutationContext>());
  ASSERT_TRUE(rehydrated.root().firstChild().has_value());
  EXPECT_EQ(rehydrated.root().firstChild()->tagName(), XMLQualifiedNameRef("svg"));
}

TEST_F(XMLDocumentTests, CreateFromRegistryNullRegistryAsserts) {
  EXPECT_DEATH({ XMLDocument::CreateFromRegistry(nullptr); }, "null registry");
}

TEST_F(XMLDocumentTests, CreateFromRegistryWithoutDocumentContextAsserts) {
  auto registry = std::make_shared<Registry>();
  EXPECT_DEATH({ XMLDocument::CreateFromRegistry(registry); }, "XMLDocumentContext");
}

TEST_F(XMLDocumentTests, InternalWhitespaceAndNameHelpersHandleBoundaryCases) {
  EXPECT_TRUE(internal::IsXmlWhitespace(' '));
  EXPECT_TRUE(internal::IsXmlWhitespace('\t'));
  EXPECT_TRUE(internal::IsXmlWhitespace('\n'));
  EXPECT_TRUE(internal::IsXmlWhitespace('\r'));
  EXPECT_FALSE(internal::IsXmlWhitespace('\f'));

  EXPECT_TRUE(internal::IsXmlSpace(' '));
  EXPECT_TRUE(internal::IsXmlSpace('\t'));
  EXPECT_TRUE(internal::IsXmlSpace('\n'));
  EXPECT_TRUE(internal::IsXmlSpace('\r'));
  EXPECT_FALSE(internal::IsXmlSpace('x'));

  std::string name;
  internal::AppendQualifiedName(name, XMLQualifiedNameRef("rect"));
  EXPECT_EQ(name, "rect");

  name.clear();
  internal::AppendQualifiedName(name, XMLQualifiedNameRef("xlink", "href"));
  EXPECT_EQ(name, "xlink:href");
}

TEST_F(XMLDocumentTests, InternalOffsetHelpersHandleMissingAndShiftedOffsets) {
  const SourceRange missingStart{FileOffset::EndOfString(), FileOffset::Offset(4)};
  const SourceRange missingEnd{FileOffset::Offset(2), FileOffset::EndOfString()};
  const SourceRange range{FileOffset::Offset(2), FileOffset::Offset(5)};

  EXPECT_FALSE(internal::ContainsOffset(missingStart, 2));
  EXPECT_FALSE(internal::ContainsOffset(missingEnd, 2));
  EXPECT_TRUE(internal::ContainsOffset(range, 2));
  EXPECT_FALSE(internal::ContainsOffset(range, 5));

  EXPECT_THAT(internal::ShiftRangeLeft(missingStart, 1), Eq(std::nullopt));
  EXPECT_THAT(internal::ShiftRangeLeft(range, 3), Eq(std::nullopt));
  std::optional<SourceRange> shifted = internal::ShiftRangeLeft(range, 1);
  ASSERT_TRUE(shifted.has_value());
  ExpectSourceRangeOffsets(*shifted, 1, 4);

  EXPECT_EQ(internal::OffsetRange(missingStart, 10), missingStart);
  ExpectSourceRangeOffsets(internal::OffsetRange(range, 10), 12, 15);
}

TEST_F(XMLDocumentTests, InternalTagScannersHandleMalformedAndQuotedTags) {
  EXPECT_THAT(internal::FindOpeningTagEnd(R"(<rect data='a>b' label="c>d"/>)", 0),
              Optional(Eq(30u)));
  EXPECT_THAT(internal::FindOpeningTagEnd("rect/>", 0), Eq(std::nullopt));
  EXPECT_THAT(internal::FindOpeningTagEnd("<rect <bad>", 0), Eq(std::nullopt));
  EXPECT_THAT(internal::FindOpeningTagEnd("<rect", 0), Eq(std::nullopt));
  EXPECT_THAT(internal::FindOpeningTagEnd("<rect/>", 99), Eq(std::nullopt));

  EXPECT_THAT(internal::FindDirtyOpeningTagEnd("<rect><tail", 0, 6), Optional(Eq(6u)));
  EXPECT_THAT(internal::FindDirtyOpeningTagEnd("", 0, 0), Eq(std::nullopt));
  EXPECT_THAT(internal::FindDirtyOpeningTagEnd("<rect>", 0, 0), Eq(std::nullopt));
  EXPECT_THAT(internal::FindDirtyOpeningTagEnd("<rect", 0, 5), Eq(std::nullopt));

  EXPECT_THAT(internal::FindClosingTagStart("<a></a>", 0), Eq(std::nullopt));
  EXPECT_THAT(internal::FindClosingTagStart("<a></a>", 99), Eq(std::nullopt));
  EXPECT_THAT(internal::FindClosingTagStart("<a><b/></a>", 11), Optional(Eq(7u)));
  EXPECT_TRUE(internal::SourceHasClosingTagAt("<a></a>", 3, "</a>"));
  EXPECT_FALSE(internal::SourceHasClosingTagAt("<a></a>", 99, "</a>"));
  EXPECT_FALSE(internal::SourceHasClosingTagAt("<a></a>", 3, "</b>"));
}

TEST_F(XMLDocumentTests, InternalAttributeAndClosingTagSerializersUseXmlNames) {
  EXPECT_EQ(internal::SerializeAttributeInsertion("<rect", 5, XMLQualifiedName("fill"), "red"),
            R"( fill="red")");
  EXPECT_EQ(internal::SerializeAttributeInsertion("<rect ", 6, XMLQualifiedName("fill"), "red"),
            R"(fill="red")");
  EXPECT_EQ(internal::SerializeAttributeInsertion(
                "<use", 4, XMLQualifiedName(RcString("xlink"), RcString("href")), "#icon"),
            R"( xlink:href="#icon")");

  XMLDocument doc;
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  XMLNode use =
      XMLNode::CreateElementNode(doc, XMLQualifiedNameRef(RcString("xlink"), RcString("use")));

  EXPECT_EQ(internal::ClosingTagFor(rect), "</rect>");
  EXPECT_EQ(internal::ClosingTagFor(use), "</xlink:use>");
}

TEST_F(XMLDocumentTests, InternalClosingTagInsertionOffsetUsesCachedOrScannedTag) {
  XMLDocument doc = ParseDocument(R"(<svg><g></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  const std::size_t closingOffset = doc.source().find("</svg>");
  ASSERT_NE(closingOffset, std::string_view::npos);

  EXPECT_THAT(internal::FindParentClosingTagInsertionOffset(doc, svg), Optional(Eq(closingOffset)));

  svg.setClosingTagLocation(SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)});
  EXPECT_THAT(internal::FindParentClosingTagInsertionOffset(doc, svg), Optional(Eq(closingOffset)));

  svg.setSourceEndOffset(FileOffset::Offset(3));
  EXPECT_THAT(internal::FindParentClosingTagInsertionOffset(doc, svg), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, InternalNodeIdentityHelpersMatchReusableElementsByStableId) {
  XMLDocument document;
  XMLNode rect = XMLNode::CreateElementNode(document, "rect");
  rect.setAttribute("id", "keep");
  XMLNode duplicate = XMLNode::CreateElementNode(document, "rect");
  duplicate.setAttribute("id", "keep");
  XMLNode circle = XMLNode::CreateElementNode(document, "circle");
  circle.setAttribute("id", "keep");
  XMLNode emptyId = XMLNode::CreateElementNode(document, "rect");
  emptyId.setAttribute("id", "");
  XMLNode text = XMLNode::CreateDataNode(document, "text");

  EXPECT_THAT(internal::ElementId(rect), Optional(Eq("keep")));
  EXPECT_THAT(internal::ElementId(text), Eq(std::nullopt));
  EXPECT_THAT(internal::FindReusableChild(rect, {circle, duplicate}, {false, false}),
              Optional(Eq(1u)));
  EXPECT_THAT(internal::FindReusableChild(rect, {circle, duplicate}, {false, true}),
              Eq(std::nullopt));
  EXPECT_THAT(internal::FindReusableChild(emptyId, {rect}, {false}), Eq(std::nullopt));

  EXPECT_TRUE(internal::IsRawTextLikeNode(XMLNode::Type::CData));
  EXPECT_TRUE(internal::IsRawTextLikeNode(XMLNode::Type::Comment));
  EXPECT_TRUE(internal::IsRawTextLikeNode(XMLNode::Type::ProcessingInstruction));
  EXPECT_FALSE(internal::IsRawTextLikeNode(XMLNode::Type::Data));

  EXPECT_TRUE(internal::HasCompatibleNodeIdentity(rect, duplicate));
  EXPECT_FALSE(internal::HasCompatibleNodeIdentity(rect, circle));
  EXPECT_FALSE(internal::HasCompatibleNodeIdentity(rect, text));
  EXPECT_TRUE(internal::HasCompatibleNodeIdentity(text, XMLNode::CreateDataNode(document, "new")));
}

//
// setSource / source store.
//

TEST_F(XMLDocumentTests, SetSourceInstallsSourceStore) {
  XMLDocument doc;
  EXPECT_FALSE(doc.hasSourceStore());

  doc.setSource("<svg/>");

  EXPECT_TRUE(doc.hasSourceStore());
  EXPECT_EQ(doc.source(), "<svg/>");
  EXPECT_THAT(doc.sourceStore(), NotNull());
}

TEST_F(XMLDocumentTests, SetSourceClearsSourceDiagnostic) {
  XMLDocument doc = ParseDocument("<svg></svg>");
  const std::size_t closeOffset = doc.source().find("</svg>");
  ASSERT_NE(closeOffset, std::string_view::npos);

  // Seed a stale diagnostic with a failing edit and confirm setSource() clears it.
  ApplySourceEditResult failed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(closeOffset), FileOffset::Offset(closeOffset + 6)},
      .replacement = "",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(failed.applied);
  ASSERT_TRUE(failed.diagnostic.has_value());
  ASSERT_TRUE(doc.sourceDiagnostic().has_value());

  doc.setSource("<svg/>");

  EXPECT_FALSE(doc.sourceDiagnostic().has_value());
}

//
// nodeAtSourceOffset / attributeAtSourceOffset.
//

TEST_F(XMLDocumentTests, NodeAtSourceOffsetWithoutSourceStoreReturnsNullopt) {
  XMLDocument doc;
  EXPECT_THAT(doc.nodeAtSourceOffset(0), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, NodeAtSourceOffsetOutOfRangeReturnsNullopt) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  EXPECT_THAT(doc.nodeAtSourceOffset(doc.source().size()), Eq(std::nullopt));
  EXPECT_THAT(doc.nodeAtSourceOffset(doc.source().size() + 100), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, NodeAtSourceOffsetReturnsDeepestNode) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  const std::size_t rectOffset = doc.source().find("rect");
  ASSERT_NE(rectOffset, std::string_view::npos);

  std::optional<XMLNode> node = doc.nodeAtSourceOffset(rectOffset);
  ASSERT_TRUE(node.has_value());
  EXPECT_EQ(node->tagName(), XMLQualifiedNameRef("rect"));
}

TEST_F(XMLDocumentTests, NodeAtSourceOffsetReturnsParentAtChildEndBoundary) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = svg.firstChild().value();
  std::optional<SourceRange> rectLocation = rect.getNodeLocation();
  ASSERT_TRUE(rectLocation.has_value());
  ASSERT_TRUE(rectLocation->end.offset.has_value());

  std::optional<XMLNode> node = doc.nodeAtSourceOffset(*rectLocation->end.offset);

  ASSERT_TRUE(node.has_value());
  EXPECT_EQ(*node, svg);
}

TEST_F(XMLDocumentTests, NodeAtSourceOffsetSkipsNodesWithClearedSourceLocations) {
  XMLDocument doc = ParseDocument(R"(<svg><g><rect/></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode rect = group.firstChild().value();
  const std::size_t rectOffset = doc.source().find("rect");
  ASSERT_NE(rectOffset, std::string_view::npos);
  rect.clearSourceLocation();

  std::optional<XMLNode> node = doc.nodeAtSourceOffset(rectOffset);

  ASSERT_TRUE(node.has_value());
  EXPECT_EQ(*node, group);
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetWithoutSourceStoreReturnsNullopt) {
  XMLDocument doc;
  EXPECT_THAT(doc.attributeAtSourceOffset(0), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetOutOfRangeReturnsNullopt) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  EXPECT_THAT(doc.attributeAtSourceOffset(doc.source().size()), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetLocatesAttribute) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  const std::size_t fillOffset = doc.source().find("fill");
  ASSERT_NE(fillOffset, std::string_view::npos);

  std::optional<XMLAttributeAtSourceOffset> attribute = doc.attributeAtSourceOffset(fillOffset);
  ASSERT_TRUE(attribute.has_value());
  EXPECT_EQ(attribute->name, XMLQualifiedName("fill"));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetFallsBackToOpeningTagScan) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill = 'red' /></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  std::optional<XMLAttributeAtSourceOffset> attribute = doc.attributeAtSourceOffset(valueOffset);

  ASSERT_TRUE(attribute.has_value());
  EXPECT_EQ(attribute->node, rect);
  EXPECT_EQ(attribute->name, XMLQualifiedName("fill"));
  EXPECT_EQ(attribute->quote, '\'');
  ASSERT_TRUE(attribute->valueLocation.start.offset.has_value());
  ASSERT_TRUE(attribute->valueLocation.end.offset.has_value());
  EXPECT_EQ(*attribute->valueLocation.start.offset, valueOffset);
  EXPECT_EQ(*attribute->valueLocation.end.offset, valueOffset + 3);
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetInWhitespaceReturnsNullopt) {
  XMLDocument doc = ParseDocument(R"(<svg> <rect/> </svg>)");
  // Offset inside the whitespace text node between <svg> and <rect> is not on an attribute.
  std::optional<XMLAttributeAtSourceOffset> attribute = doc.attributeAtSourceOffset(5);
  EXPECT_THAT(attribute, Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetWithSourceOnlyDocumentReturnsNullopt) {
  XMLDocument doc;
  doc.setSource(R"(<svg fill="red"/>)");

  EXPECT_THAT(doc.attributeAtSourceOffset(5), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetIgnoresMalformedFallbackAttributeSpan) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");
  const std::size_t fillOffset = doc.source().find("fill");
  ASSERT_NE(fillOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()
                  ->replace(fillOffset, std::string_view(R"(fill="red")").size(), "fill=")
                  .has_value());

  EXPECT_THAT(doc.attributeAtSourceOffset(fillOffset), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetIgnoresFallbackAttributeWithUnquotedValue) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");
  const std::size_t fillOffset = doc.source().find("fill");
  ASSERT_NE(fillOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()
                  ->replace(fillOffset, std::string_view(R"(fill="red")").size(), "fill=red")
                  .has_value());

  EXPECT_THAT(doc.attributeAtSourceOffset(fillOffset), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetIgnoresFallbackAttributeWithMismatchedQuote) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");
  const std::size_t fillOffset = doc.source().find("fill");
  ASSERT_NE(fillOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()
                  ->replace(fillOffset, std::string_view(R"(fill="red")").size(), "fill='red\"")
                  .has_value());

  EXPECT_THAT(doc.attributeAtSourceOffset(fillOffset), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeAtSourceOffsetIgnoresFallbackAttributeWithoutEquals) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");
  const std::size_t fillOffset = doc.source().find("fill");
  ASSERT_NE(fillOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()
                  ->replace(fillOffset, std::string_view(R"(fill="red")").size(), "fill")
                  .has_value());

  EXPECT_THAT(doc.attributeAtSourceOffset(fillOffset), Eq(std::nullopt));
}

//
// applySourceEdit - error paths.
//

TEST_F(XMLDocumentTests, ApplySourceEditWithoutSourceStoreFails) {
  XMLDocument doc;
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(1)},
      .replacement = "x",
      .sourceVersion = 0,
  });

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without source text"));
}

TEST_F(XMLDocumentTests, ApplySourceEditVersionMismatchFails) {
  XMLDocument doc = ParseDocument(R"(<svg/>)");
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(1)},
      .replacement = "x",
      .sourceVersion = doc.sourceVersion() + 99,
  });

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Source version mismatch"));
}

TEST_F(XMLDocumentTests, ApplySourceEditCannotGrowPastParserInputLimit) {
  XMLParser::Options options;
  options.maximumInputSize = 64;
  ParseResult<XMLDocument> maybeDocument = XMLParser::Parse("<root/>", options);
  ASSERT_THAT(maybeDocument, NoParseError());
  XMLDocument document = std::move(maybeDocument.result());

  const std::string nearLimit = "<root>" + std::string(50, 'a') + "</root>";
  ASSERT_EQ(nearLimit.size(), 63u);
  ApplySourceEditResult accepted = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(document.source().size())},
      .replacement = nearLimit,
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_EQ(document.source(), nearLimit);

  const std::uint64_t acceptedVersion = document.sourceVersion();
  const std::string oversized = "<root>" + std::string(52, 'a') + "</root>";
  ASSERT_EQ(oversized.size(), 65u);
  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(document.source().size())},
      .replacement = oversized,
      .sourceVersion = acceptedVersion,
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains("Invalid source replacement"));
  EXPECT_EQ(document.source(), nearLimit);
  EXPECT_EQ(document.sourceVersion(), acceptedVersion);
}

TEST_F(XMLDocumentTests, ApplySourceEditInvalidRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg/>)");
  // end < start is an invalid edit range.
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(3), FileOffset::Offset(1)},
      .replacement = "x",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Invalid source edit range"));
}

TEST_F(XMLDocumentTests, ApplySourceEditRangePastSourceEndFails) {
  XMLDocument doc = ParseDocument(R"(<svg/>)");

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(doc.source().size() + 1)},
      .replacement = "x",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Invalid source edit range"));
}

TEST_F(XMLDocumentTests, ApplySourceEditUnresolvedRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg/>)");

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::EndOfString(), FileOffset::EndOfString()},
      .replacement = "x",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Invalid source edit range"));
}

TEST_F(XMLDocumentTests, ApplySourceEditUpdatesAttributeValueScope) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "blue",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="blue"/></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditAttributeValueUsesFallbackSourceRange) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "blue",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="blue"/></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditMalformedAttributeValueKeepsDomAndReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "bad\"",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(result, DiagnosticReasonContains("Node not closed"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_THAT(MutationKinds(result),
              testing::ElementsAre(XMLMutation::Kind::SourceDiagnosticChanged));
}

TEST_F(XMLDocumentTests, ApplySourceEditAttributeValueReportsInvalidatedOpeningTagRange) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t attributeOffset = doc.source().find("fill");
  ASSERT_NE(attributeOffset, std::string_view::npos);
  const std::size_t attributeEnd = attributeOffset + std::string_view(R"(fill="red")").size();
  rect.setAttributeSourceLocation(
      "fill", SourceRange{FileOffset::Offset(attributeOffset), FileOffset::Offset(attributeEnd)},
      SourceRange{FileOffset::Offset(attributeOffset), FileOffset::Offset(attributeEnd)}, '"');

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(attributeOffset), FileOffset::Offset(attributeEnd)},
      .replacement = R"(fool="red")",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(result, DiagnosticReasonContains("opening tag malformed"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_EQ(doc.source(), R"(<svg><rect fool="red"/></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditAttributeValueReportsRemovedTargetAttribute) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" /></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t attributeOffset = doc.source().find("fill");
  ASSERT_NE(attributeOffset, std::string_view::npos);
  const std::size_t attributeEnd = attributeOffset + std::string_view(R"(fill="red")").size();
  rect.setAttributeSourceLocation(
      "fill",
      SourceRange{FileOffset::Offset(attributeOffset), FileOffset::Offset(attributeEnd + 1)},
      SourceRange{FileOffset::Offset(attributeOffset), FileOffset::Offset(attributeEnd)}, '"');

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(attributeOffset), FileOffset::Offset(attributeEnd)},
      .replacement = R"(stroke="blue")",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(result, DiagnosticReasonContains("removed the target attribute"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_EQ(doc.source(), R"(<svg><rect stroke="blue" /></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditRepeatedDiagnosticDoesNotEmitDuplicateMutation) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult first = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "bad\"",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(first.applied);
  ASSERT_TRUE(first.diagnostic.has_value());

  const std::size_t updatedValueOffset = doc.source().find("bad");
  ASSERT_NE(updatedValueOffset, std::string_view::npos);
  ApplySourceEditResult repeated = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(updatedValueOffset),
                           FileOffset::Offset(updatedValueOffset + 4)},
      .replacement = "bad\"",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(repeated.applied);
  EXPECT_EQ(repeated.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(repeated.diagnostic, Eq(first.diagnostic));
  EXPECT_THAT(MutationKinds(repeated), IsEmpty());
}

TEST_F(XMLDocumentTests, ApplySourceEditChangedDiagnosticRangeEmitsMutation) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult first = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "bad\"",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(first.applied);
  ASSERT_TRUE(first.diagnostic.has_value());

  auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  context.unreparsedSpans.clear();
  context.unreparsedSpans.push_back(
      {0, 0,
       ParseDiagnostic::Error(first.diagnostic->reason,
                              SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)}),
       1});

  const std::size_t updatedValueOffset = doc.source().find("bad");
  ASSERT_NE(updatedValueOffset, std::string_view::npos);
  ApplySourceEditResult repeated = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(updatedValueOffset),
                           FileOffset::Offset(updatedValueOffset + 4)},
      .replacement = "bad\"",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(repeated.applied);
  EXPECT_EQ(repeated.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(repeated.diagnostic, Eq(first.diagnostic));
  EXPECT_THAT(MutationKinds(repeated),
              testing::ElementsAre(XMLMutation::Kind::SourceDiagnosticChanged));
}

TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagUpdatesAttributeSet) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t editStart = doc.source().find(R"( fill="red")");
  const std::size_t editEnd = doc.source().find("/>", editStart);
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"( opacity="0.5")",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_FALSE(rect.hasAttribute("fill"));
  EXPECT_FALSE(rect.hasAttribute("stroke"));
  EXPECT_THAT(rect.getAttribute("opacity"), Optional(Eq("0.5")));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::AttributeRemoved,
                                                          XMLMutation::Kind::AttributeRemoved,
                                                          XMLMutation::Kind::AttributeSet));
}

TEST_F(XMLDocumentTests, OpeningTagPreflightRejectsZeroNodeBudgetTransactionally) {
  XMLDocument doc = ParseDocument("<svg><rect/></svg>");
  XMLNode rect = *doc.root().firstChild()->firstChild();
  doc.setSourceEditTreeLimits(0, 10);
  const std::string sourceBefore(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  const std::optional<SourceRange> locationBefore = rect.getNodeLocation();
  const std::size_t insertion = doc.source().find("/>");
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = R"( fill="red")",
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result, DiagnosticReasonContains("tree-node limit"));
  EXPECT_THAT(result.sourceDeltas, IsEmpty());
  EXPECT_THAT(result.mutations, IsEmpty());
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_THAT(rect.getNodeLocation(), Eq(locationBefore));
  EXPECT_THAT(rect.getAttribute("fill"), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, ParsedLimitsRejectRepeatedOpeningTagAttributeGrowthTransactionally) {
  XMLParser::Options options;
  options.maxElements = 2;
  options.maxNestingDepth = 2;
  options.maxTotalAttributes = 3;
  XMLDocument doc = ParseDocument(R"(<root a="1"><child b="2"/></root>)", options);

  const auto& context = doc.registry().ctx().get<donner::xml::components::XMLDocumentContext>();
  EXPECT_EQ(context.maximumSourceEditTreeNodes, options.maxElements);
  EXPECT_EQ(context.maximumSourceEditTreeDepth, options.maxNestingDepth);
  EXPECT_EQ(context.maximumSourceEditTotalAttributes, options.maxTotalAttributes);

  std::size_t insertion = doc.source().find("/>", doc.source().find("<child"));
  ASSERT_NE(insertion, std::string_view::npos);
  ApplySourceEditResult accepted = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = R"( c="3")",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));
  XMLNode child = doc.root().firstChild()->firstChild().value();
  EXPECT_THAT(child.getAttribute("c"), Optional(Eq("3")));

  insertion = doc.source().find("/>", doc.source().find("<child"));
  ASSERT_NE(insertion, std::string_view::npos);
  const std::string sourceBefore = std::string(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  ApplySourceEditResult rejected = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = R"( d="4")",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_EQ(rejected.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(rejected, DiagnosticReasonContains("total-attribute limit"));
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_FALSE(child.hasAttribute("d"));
}

/// The nodes below \p node with their values and attributes, one line for each.
void AppendTree(const XMLNode& node, bool withRanges, std::string& out) {
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    out += testing::PrintToString(child->type()) + " " + child->tagName().toString() + " " +
           testing::PrintToString(child->value());
    for (const XMLQualifiedNameRef& name : child->attributes()) {
      out += " " + name.toString() + "=" + testing::PrintToString(child->getAttribute(name));
    }
    if (const std::optional<SourceRange> range = child->getNodeLocation(); range && withRanges) {
      out += " " + testing::PrintToString(range->start.offset) + "-" +
             testing::PrintToString(range->end.offset);
    }
    out += "\n";
    AppendTree(*child, withRanges, out);
    out += "end\n";
  }
}

std::string DescribeTree(const XMLDocument& document, bool withRanges = true) {
  std::string result;
  AppendTree(document.root(), withRanges, result);
  return result;
}

/// All views refer to string literals.
struct InsertionBehindOpeningTagCase {
  std::string_view before;    ///< Source in front of the insertion.
  std::string_view inserted;  ///< Inserted source.
  std::string_view after;     ///< Source behind the insertion.
};

class XMLDocumentInsertionBehindOpeningTagTest
    : public testing::TestWithParam<InsertionBehindOpeningTagCase> {};

TEST_P(XMLDocumentInsertionBehindOpeningTagTest, MatchesFreshParseAndCanBeUndone) {
  const auto [before, inserted, after] = GetParam();
  const std::string source = std::string(before) + std::string(after);
  XMLDocument doc = ParseDocument(source);
  const auto replace = [&doc](std::size_t start, std::size_t end, std::string_view text) {
    return doc.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(end)},
        .replacement = std::string(text),
        .sourceVersion = doc.sourceVersion(),
    });
  };

  const ApplySourceEditResult insertion = replace(before.size(), before.size(), inserted);
  EXPECT_THAT(insertion.applied, testing::IsTrue());
  EXPECT_THAT(insertion.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(doc.source(), Eq(std::string(before) + std::string(inserted) + std::string(after)));
  EXPECT_THAT(DescribeTree(doc), Eq(DescribeTree(ParseDocument(doc.source()))));

  const ApplySourceEditResult undo = replace(before.size(), before.size() + inserted.size(), "");
  EXPECT_THAT(doc.source(), Eq(source));
  EXPECT_THAT(undo.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(DescribeTree(doc), Eq(DescribeTree(ParseDocument(source))));
}

INSTANTIATE_TEST_SUITE_P(
    Contents, XMLDocumentInsertionBehindOpeningTagTest,
    testing::Values(InsertionBehindOpeningTagCase{"<svg>", "<a x='1'/>", "</svg>"},
                    InsertionBehindOpeningTagCase{"<svg>", "a", "</svg>"},
                    InsertionBehindOpeningTagCase{"<svg>", " ", "</svg>"},
                    InsertionBehindOpeningTagCase{"<svg>", "a<b/>c", "</svg>"},
                    InsertionBehindOpeningTagCase{"<svg>", "<![CDATA[a]]>", "</svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g i='1'>", "<a><b/></a>",
                                                  "</g><h/></svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g i='1'>", "a", "</g><h/></svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g i='>'>", "<a/>", "</g></svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g i='1'>", "<a/>", "<b/></g></svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g i='1'/>", "<a/>", "</svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g i='1'/>", "<a/>", "<h/></svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g>", "a", " </g></svg>"},
                    // In front of the `>`, the insertion belongs to the tag.
                    InsertionBehindOpeningTagCase{"<svg><g i='1'", " j='2'", "></g></svg>"},
                    InsertionBehindOpeningTagCase{"<svg", " j='2'", "></svg>"},
                    InsertionBehindOpeningTagCase{"<svg><g", " j='2'", "/></svg>"}));

TEST_F(XMLDocumentTests, InsertionsBehindOpeningTagFollowEachOther) {
  XMLDocument doc = ParseDocument("<svg></svg>");
  for (const std::string_view text : {"<b/>", "<a/>"}) {
    const ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(5)},
        .replacement = std::string(text),
        .sourceVersion = doc.sourceVersion(),
    });
    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_THAT(DescribeTree(doc), Eq(DescribeTree(ParseDocument(doc.source()))));
  }
  EXPECT_THAT(doc.source(), Eq("<svg><a/><b/></svg>"));
}

TEST_F(XMLDocumentTests, ParsedNodeLimitRejectsSubtreeGrowthTransactionally) {
  XMLParser::Options options;
  options.maxElements = 4;
  options.maxNestingDepth = 4;
  XMLDocument doc = ParseDocument(R"(<root><host/></root>)", options);

  const std::string_view initialHost = R"(<host/>)";
  std::size_t editStart = doc.source().find(initialHost);
  ASSERT_NE(editStart, std::string_view::npos);
  ApplySourceEditResult accepted = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + initialHost.size())},
      .replacement = R"(<host><child/></host>)",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));

  const std::size_t insertion = doc.source().find("</host>");
  ASSERT_NE(insertion, std::string_view::npos);
  const std::string sourceBefore = std::string(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  ApplySourceEditResult rejected = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = "<extra/><too/>",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains("tree-node limit"));
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  XMLNode host = doc.root().firstChild()->firstChild().value();
  ASSERT_TRUE(host.firstChild().has_value());
  EXPECT_EQ(host.firstChild()->tagName(), XMLQualifiedNameRef("child"));
  EXPECT_THAT(host.firstChild()->nextSibling(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, ParsedDepthLimitRejectsSubtreeGrowthTransactionally) {
  XMLParser::Options options;
  options.maxElements = 8;
  options.maxNestingDepth = 3;
  XMLDocument doc = ParseDocument(R"(<root><host/></root>)", options);

  const std::string_view initialHost = R"(<host/>)";
  std::size_t editStart = doc.source().find(initialHost);
  ASSERT_NE(editStart, std::string_view::npos);
  ApplySourceEditResult accepted = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + initialHost.size())},
      .replacement = R"(<host><level/></host>)",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));

  const std::string_view currentLevel = R"(<level/>)";
  editStart = doc.source().find(currentLevel);
  ASSERT_NE(editStart, std::string_view::npos);
  const std::string sourceBefore = std::string(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  ApplySourceEditResult rejected = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + currentLevel.size())},
      .replacement = R"(<level><too/></level>)",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains("tree-depth limit"));
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  XMLNode level = doc.root().firstChild()->firstChild()->firstChild().value();
  EXPECT_EQ(level.tagName(), XMLQualifiedNameRef("level"));
  EXPECT_THAT(level.firstChild(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, SubtreeReparseUsesRaisedDocumentNodeLimit) {
  XMLParser::Options options;
  options.maxElements = XMLParser::Options::kDefaultMaximumElements + 800;
  const std::string_view initialGroup = R"(<g id="group"/>)";
  XMLDocument doc = ParseDocument("<svg>" + std::string(initialGroup) + "</svg>", options);
  XMLNode group = doc.root().firstChild()->firstChild().value();
  std::string replacement = R"(<g id="group">)";
  for (std::size_t i = 0; i < XMLParser::Options::kDefaultMaximumElements; ++i) {
    replacement += "<leaf/>";
  }
  replacement += "</g>";

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(5 + initialGroup.size())},
      .replacement = replacement,
      .sourceVersion = doc.sourceVersion(),
  });

  ASSERT_TRUE(result.applied);
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_EQ(doc.source(), "<svg>" + replacement + "</svg>");
  ASSERT_THAT(doc.root().firstChild()->firstChild(), Optional(Eq(group)));
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::SubtreeReplaced));
  const std::size_t firstLeafOffset = doc.source().find("<leaf/>");
  std::size_t count = 0;
  for (std::optional<XMLNode> child = group.firstChild(); child; child = child->nextSibling()) {
    const auto location = child->getNodeLocation();
    ASSERT_THAT(location, testing::Ne(std::nullopt)) << "leaf " << count;
    ExpectSourceRangeOffsets(*location, firstLeafOffset + 7 * count,
                             firstLeafOffset + 7 * (count + 1));
    ++count;
  }
  EXPECT_EQ(count, XMLParser::Options::kDefaultMaximumElements);

  const std::string sourceBefore(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  std::string excess;
  for (std::size_t i = 0; i < 900; ++i) {
    excess += "<extra/>";
  }
  const std::size_t insertion = doc.source().find("</g>");
  ApplySourceEditResult rejected = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertion), FileOffset::Offset(insertion)},
      .replacement = excess,
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains("tree-node limit"));
  EXPECT_THAT(rejected.mutations, IsEmpty());
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  ASSERT_THAT(group.lastChild(), testing::Ne(std::nullopt));
  EXPECT_THAT(group.lastChild()->tagName(), Eq(XMLQualifiedNameRef("leaf")));
}

TEST_F(XMLDocumentTests, SubtreeReparseUsesRaisedDocumentDepthLimit) {
  XMLParser::Options options;
  options.maxNestingDepth = 300;
  XMLDocument doc = ParseDocument("<svg><g/></svg>", options);
  std::string replacement = "<g>";
  for (int i = 0; i < 256; ++i) {
    replacement += "<n>";
  }
  for (int i = 0; i < 256; ++i) {
    replacement += "</n>";
  }
  replacement += "</g>";
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(9)},
      .replacement = replacement,
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  std::size_t depth = 0;
  for (std::optional<XMLNode> node = doc.root().firstChild(); node; node = node->firstChild()) {
    ++depth;
  }
  EXPECT_EQ(depth, 258u);
}

TEST_F(XMLDocumentTests, SubtreeReparsePreservesCommentsInSourceOrder) {
  XMLDocument doc = ParseDocument("<svg><g><old/></g></svg>");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(8), FileOffset::Offset(14)},
      .replacement = "<!--before--><new/><!--after-->",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_THAT(group.firstChild(), testing::Ne(std::nullopt));
  XMLNode before = *group.firstChild();
  EXPECT_EQ(before.type(), XMLNode::Type::Comment);
  EXPECT_THAT(before.value(), Optional(Eq("before")));
  ASSERT_THAT(before.nextSibling(), testing::Ne(std::nullopt));
  XMLNode element = *before.nextSibling();
  EXPECT_EQ(element.tagName(), XMLQualifiedNameRef("new"));
  ASSERT_THAT(element.nextSibling(), testing::Ne(std::nullopt));
  XMLNode after = *element.nextSibling();
  EXPECT_EQ(after.type(), XMLNode::Type::Comment);
  EXPECT_THAT(after.value(), Optional(Eq("after")));
  EXPECT_THAT(after.nextSibling(), Eq(std::nullopt));
  ASSERT_THAT(before.getNodeLocation(), testing::Ne(std::nullopt));
  ASSERT_THAT(after.getNodeLocation(), testing::Ne(std::nullopt));
  ExpectSourceRangeOffsets(*before.getNodeLocation(), 8, 21);
  ExpectSourceRangeOffsets(*after.getNodeLocation(), 27, 39);
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::SubtreeReplaced));
}

TEST_F(XMLDocumentTests, SubtreeCommentGrowthRespectsDocumentNodeLimit) {
  XMLParser::Options options;
  options.maxElements = 4;
  XMLDocument doc = ParseDocument("<svg><g/></svg>", options);
  XMLNode group = doc.root().firstChild()->firstChild().value();
  const std::string sourceBefore(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(9)},
      .replacement = "<g><!--one--><!--two--><!--three--></g>",
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("tree-node limit"));
  EXPECT_THAT(result.mutations, IsEmpty());
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_THAT(group.firstChild(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, SubtreeReparsePreservesProcessingInstructionsInSourceOrder) {
  XMLDocument doc = ParseDocument("<svg><g><old/></g></svg>");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(8), FileOffset::Offset(14)},
      .replacement = "<?before x?><new/><?after x?>",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_THAT(group.firstChild(), testing::Ne(std::nullopt));
  XMLNode before = *group.firstChild();
  EXPECT_EQ(before.type(), XMLNode::Type::ProcessingInstruction);
  EXPECT_THAT(before.value(), Optional(Eq("x")));
  ASSERT_THAT(before.nextSibling(), testing::Ne(std::nullopt));
  XMLNode element = *before.nextSibling();
  EXPECT_EQ(element.tagName(), XMLQualifiedNameRef("new"));
  ASSERT_THAT(element.nextSibling(), testing::Ne(std::nullopt));
  XMLNode after = *element.nextSibling();
  EXPECT_EQ(after.type(), XMLNode::Type::ProcessingInstruction);
  EXPECT_THAT(after.value(), Optional(Eq("x")));
  EXPECT_THAT(after.nextSibling(), Eq(std::nullopt));
  ASSERT_THAT(before.getNodeLocation(), testing::Ne(std::nullopt));
  ASSERT_THAT(after.getNodeLocation(), testing::Ne(std::nullopt));
  ExpectSourceRangeOffsets(*before.getNodeLocation(), 8, 20);
  ExpectSourceRangeOffsets(*after.getNodeLocation(), 26, 37);
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::SubtreeReplaced));
}

TEST_F(XMLDocumentTests, SubtreeProcessingInstructionGrowthRespectsDocumentNodeLimit) {
  XMLParser::Options options;
  options.maxElements = 4;
  XMLDocument doc = ParseDocument("<svg><g/></svg>", options);
  XMLNode group = doc.root().firstChild()->firstChild().value();
  const std::string sourceBefore(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(9)},
      .replacement = "<g><?one x?><?two x?><?three x?></g>",
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("tree-node limit"));
  EXPECT_THAT(result.mutations, IsEmpty());
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_THAT(group.firstChild(), Eq(std::nullopt));
}

// Renaming a self-closing element's opening tag replaces it with an element of the new name at the
// opening-tag scope, keeping its attributes and its siblings.
TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagRenameReplacesElement) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/><g id="sibling"/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = svg.firstChild().value();
  XMLNode sibling = rect.nextSibling().value();
  const std::size_t tagOffset = doc.source().find("rect");
  ASSERT_NE(tagOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(tagOffset), FileOffset::Offset(tagOffset + 4)},
      .replacement = "circle",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeInserted,
                                                          XMLMutation::Kind::NodeRemoved));
  EXPECT_EQ(doc.source(), R"(<svg><circle fill="red"/><g id="sibling"/></svg>)");
  std::optional<XMLNode> renamed = svg.firstChild();
  ASSERT_TRUE(renamed.has_value());
  EXPECT_EQ(renamed->tagName(), XMLQualifiedNameRef("circle"));
  EXPECT_THAT(renamed->getAttribute("fill"), Optional(Eq("red")));
  EXPECT_EQ(renamed->nextSibling(), std::optional<XMLNode>(sibling));
  EXPECT_THAT(rect.parentElement(), Eq(std::nullopt)) << "the old element is detached";
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

// Typing into a tag name and then undoing the keystroke round-trips through the incremental path.
TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagRenameRoundTrips) {
  XMLDocument doc = ParseDocument(R"(<svg><ellipse id="e" rx="3"/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  const std::size_t insertOffset = doc.source().find("lipse");
  ASSERT_NE(insertOffset, std::string_view::npos);

  ApplySourceEditResult typed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertOffset), FileOffset::Offset(insertOffset)},
      .replacement = "X",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(typed.applied);
  ASSERT_THAT(typed.diagnostic, Eq(std::nullopt));
  ASSERT_EQ(svg.firstChild()->tagName(), XMLQualifiedNameRef("elXlipse"));

  ApplySourceEditResult undone = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertOffset), FileOffset::Offset(insertOffset + 1)},
      .replacement = "",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(undone.applied);
  EXPECT_THAT(undone.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><ellipse id="e" rx="3"/></svg>)");
  std::optional<XMLNode> restored = svg.firstChild();
  ASSERT_TRUE(restored.has_value());
  EXPECT_EQ(restored->tagName(), XMLQualifiedNameRef("ellipse"));
  EXPECT_THAT(restored->getAttribute("id"), Optional(Eq("e")));
  EXPECT_THAT(restored->getAttribute("rx"), Optional(Eq("3")));
  EXPECT_THAT(restored->nextSibling(), Eq(std::nullopt));
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

// Renaming the closing tag first records a failure over the enclosing element. Completing the
// rename at the opening tag replaces the element, keeps its child, and clears that failure, so the
// document is in sync and later edits land on the right bytes.
TEST_F(XMLDocumentTests, ApplySourceEditRenamingClosingTagFirstReconcilesDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><g id="group"><rect id="child" x="1"/></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode child = svg.firstChild()->firstChild().value();
  const std::size_t closeOffset = doc.source().find("</g>") + 2;

  ApplySourceEditResult closing = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(closeOffset), FileOffset::Offset(closeOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(closing.applied);
  ASSERT_TRUE(doc.sourceDiagnostic().has_value()) << "<g ...></a> is malformed";

  const std::size_t openOffset = doc.source().find("<g") + 1;
  ApplySourceEditResult opening = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(openOffset), FileOffset::Offset(openOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(opening.applied);
  EXPECT_THAT(opening.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
  std::optional<XMLNode> renamed = svg.firstChild();
  ASSERT_TRUE(renamed.has_value());
  EXPECT_EQ(renamed->tagName(), XMLQualifiedNameRef("a"));
  EXPECT_EQ(renamed->firstChild(), std::optional<XMLNode>(child)) << "the child keeps its node";

  const std::size_t valueOffset = doc.source().find(R"(x="1")") + 3;
  ApplySourceEditResult attribute = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 1)},
      .replacement = "7",
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_THAT(attribute.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(attribute.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(child.getAttribute("x"), Optional(Eq("7")));
  EXPECT_EQ(doc.source(), R"(<svg><a id="group"><rect id="child" x="7"/></a></svg>)");
}

ApplySourceEditResult CompleteClosingFirstGroupRename(XMLDocument& doc) {
  const std::size_t closeOffset = doc.source().find("</g>") + 2;
  const auto closing = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(closeOffset), FileOffset::Offset(closeOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_TRUE(closing.applied);
  EXPECT_THAT(doc.sourceDiagnostic(), Optional(testing::_));
  const std::size_t openOffset = doc.source().find("<g") + 1;
  return doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(openOffset), FileOffset::Offset(openOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });
}

TEST_F(XMLDocumentTests, RenameReconcilesFilteredAncestorCommentsAndInstructions) {
  for (const std::string_view omitted : {"<!--note-->", "<?note value?>"}) {
    SCOPED_TRACE(omitted);
    const std::string prefix = "<svg>" + std::string(omitted);
    const std::string suffix = std::string(omitted) + "<rect id='sibling'/></svg>";
    XMLDocument doc = ParseDocument(prefix + "<g><rect id='child' x='1'/></g>" + suffix);
    const XMLNode svg = doc.root().firstChild().value();
    const XMLNode child = svg.firstChild()->firstChild().value();
    const XMLNode sibling = svg.lastChild().value();

    const auto opening = CompleteClosingFirstGroupRename(doc);
    EXPECT_TRUE(opening.applied);
    EXPECT_THAT(opening.diagnostic, Eq(std::nullopt));
    EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
    ASSERT_THAT(svg.firstChild(), Optional(testing::_));
    EXPECT_EQ(svg.firstChild()->tagName(), XMLQualifiedNameRef("a"));
    EXPECT_THAT(svg.firstChild()->firstChild(), Optional(child));
    EXPECT_THAT(svg.firstChild()->nextSibling(), Optional(sibling));
    EXPECT_THAT(sibling.nextSibling(), Eq(std::nullopt));
    EXPECT_EQ(doc.source(), prefix + "<a><rect id='child' x='1'/></a>" + suffix);

    const std::size_t valueOffset = doc.source().find("x='1'") + 3;
    const auto changed = doc.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 1)},
        .replacement = "7",
        .sourceVersion = doc.sourceVersion(),
    });
    EXPECT_THAT(changed.diagnostic, Eq(std::nullopt));
    EXPECT_EQ(changed.scope, ReparseScope::AttributeValue);
    EXPECT_THAT(child.getAttribute("x"), Optional(Eq("7")));
  }
}

TEST_F(XMLDocumentTests, RenameDoesNotIgnoreChangedRetainedCommentsOrInstructions) {
  for (const std::string_view retained : {"<!--same-->", "<?note same?>"}) {
    SCOPED_TRACE(retained);
    XMLDocument doc = ParseDocument(
        "<svg>" + std::string(retained) + std::string(retained) + "<g><rect/></g></svg>",
        XMLParser::Options::ParseAll());
    XMLNode svg = doc.root().firstChild().value();
    XMLNode first = svg.firstChild().value();
    XMLNode second = first.nextSibling().value();
    first.remove();
    second.setValue("changed");

    const auto opening = CompleteClosingFirstGroupRename(doc);
    EXPECT_TRUE(opening.applied);
    EXPECT_THAT(doc.sourceDiagnostic(), Optional(testing::_));
    EXPECT_THAT(svg.firstChild(), Optional(second));
    EXPECT_EQ(second.value(), "changed");
  }
}

TEST_F(XMLDocumentTests, RenameDoesNotIgnoreChangedRetainedText) {
  for (const bool cdata : {false, true}) {
    SCOPED_TRACE(cdata ? "CDATA" : "text");
    const std::string first = cdata ? "<![CDATA[first]]>" : "first";
    const std::string second = cdata ? "<![CDATA[second]]>" : "second";
    XMLDocument doc = ParseDocument("<svg>" + first + "<peer/>" + second + "<g><rect/></g></svg>",
                                    XMLParser::Options::ParseAll());
    XMLNode svg = doc.root().firstChild().value();
    XMLNode removed = svg.firstChild().value();
    XMLNode retained = removed.nextSibling()->nextSibling().value();
    ASSERT_THAT(retained.value(), Optional(Eq("second")));
    removed.remove();
    retained.setValue("changed");

    const auto opening = CompleteClosingFirstGroupRename(doc);
    EXPECT_THAT(opening.applied, testing::IsTrue());
    EXPECT_THAT(doc.sourceDiagnostic(), Optional(testing::_));
    EXPECT_THAT(retained.value(), Optional(Eq("changed")));
  }
}
TEST_F(XMLDocumentTests, RenameUsesOnlyCurrentParentTextProjectionProvenance) {
  for (const bool cdata : {false, true}) {
    for (const std::string_view action : {"projected", "removed", "reattached", "changed"}) {
      SCOPED_TRACE(action);
      SCOPED_TRACE(cdata ? "CDATA" : "text");
      const std::string text = cdata ? "<![CDATA[first]]>" : "first";
      XMLDocument doc = ParseDocument("<svg>" + text + "<peer/><g><rect/></g></svg>",
                                      XMLParser::Options::ParseAll());
      XMLNode svg = doc.root().firstChild().value();
      XMLNode omitted = svg.firstChild().value();
      omitted.removeForProjection();
      ASSERT_THAT(svg.projectedTextChildren(), testing::SizeIs(1));
      EXPECT_THAT(svg.projectedTextChildren().front().value, Eq("first"));
      if (action == "removed") {
        omitted.remove();
      } else if (action == "reattached") {
        svg.insertBefore(omitted, svg.firstChild());
        omitted.remove();
      } else if (action == "changed") {
        omitted.setValue("changed");
      }
      const auto opening = CompleteClosingFirstGroupRename(doc);
      EXPECT_THAT(opening.applied, testing::IsTrue());
      if (action == "projected") {
        EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
      } else {
        EXPECT_THAT(doc.sourceDiagnostic(), Optional(testing::_));
        EXPECT_THAT(svg.projectedTextChildren(), testing::IsEmpty());
      }
    }
  }
}

TEST_F(XMLDocumentTests, RenameDoesNotReuseProjectionForANewRetainedTextNode) {
  for (const bool cdata : {false, true}) {
    SCOPED_TRACE(cdata ? "CDATA" : "text");
    const std::string text = cdata ? "<![CDATA[first]]>" : "first";
    XMLDocument doc = ParseDocument("<svg>" + text + "<peer/><g><rect/></g></svg>",
                                    XMLParser::Options::ParseAll());
    XMLNode svg = doc.root().firstChild().value();
    XMLNode projected = svg.firstChild().value();
    const SourceRange span = *projected.getNodeLocation();
    projected.removeForProjection();
    XMLNode retained =
        cdata ? XMLNode::CreateCDataNode(doc, "first") : XMLNode::CreateDataNode(doc, "first");
    retained.setSourceStartOffset(span.start);
    retained.setSourceEndOffset(span.end);
    svg.insertBefore(retained, svg.firstChild());
    retained.remove();

    const auto opening = CompleteClosingFirstGroupRename(doc);
    EXPECT_THAT(opening.applied, testing::IsTrue());
    EXPECT_THAT(doc.sourceDiagnostic(), Optional(testing::_));
    EXPECT_THAT(svg.projectedTextChildren(), testing::IsEmpty());
  }
}

TEST_F(XMLDocumentTests, ProjectedTextIndexHandlesReverseCaptureAndMiddleReplacement) {
  XMLDocument doc =
      ParseDocument("<svg>first<peer/>second<g><rect/></g></svg>", XMLParser::Options::ParseAll());
  XMLNode svg = doc.root().firstChild().value();
  XMLNode first = svg.firstChild().value();
  XMLNode second = first.nextSibling()->nextSibling().value();
  const SourceRange firstSpan = *first.getNodeLocation();
  second.removeForProjection();
  first.removeForProjection();
  const auto snapshots = svg.projectedTextChildren();
  ASSERT_THAT(snapshots, testing::SizeIs(2));
  EXPECT_THAT(snapshots[0].value, Eq("first"));
  EXPECT_THAT(snapshots[1].value, Eq("second"));
  XMLNode replacement = XMLNode::CreateDataNode(doc, "first");
  replacement.setSourceStartOffset(firstSpan.start);
  replacement.setSourceEndOffset(firstSpan.end);
  svg.insertBefore(replacement, svg.firstChild());
  replacement.remove();
  const auto remaining = svg.projectedTextChildren();
  ASSERT_THAT(remaining, testing::SizeIs(1));
  EXPECT_THAT(remaining.front().value, Eq("second"));
}

TEST_F(XMLDocumentTests, ProjectedTextReusesAnchorsAndReleasesThemOnInvalidation) {
  XMLDocument doc =
      ParseDocument("<svg>first<peer/><g><rect/></g></svg>", XMLParser::Options::ParseAll());
  XMLNode svg = doc.root().firstChild().value();
  XMLNode text = svg.firstChild().value();
  const auto before = doc.sourceStore()->resourceStats();
  text.removeForProjection();
  EXPECT_THAT(svg.projectedTextChildren(), testing::SizeIs(1));
  const auto captured = doc.sourceStore()->resourceStats();
  EXPECT_EQ(captured.totalCreatedAnchors, before.totalCreatedAnchors);
  EXPECT_LT(captured.liveAnchorCount, before.liveAnchorCount);
  text.remove();
  EXPECT_THAT(svg.projectedTextChildren(), testing::IsEmpty());
  EXPECT_EQ(doc.sourceStore()->resourceStats().liveAnchorCount + 2, captured.liveAnchorCount);
}

TEST_F(XMLDocumentTests, ProjectedTextRecordsRespectTreeLimitAndSourceReset) {
  XMLDocument doc =
      ParseDocument("<svg>first<peer/>second<g><rect/></g></svg>", XMLParser::Options::ParseAll());
  XMLNode svg = doc.root().firstChild().value();
  XMLNode first = svg.firstChild().value();
  XMLNode second = first.nextSibling()->nextSibling().value();
  doc.setSourceEditTreeLimits(1, 256);
  const auto store =
      doc.registry().ctx().get<components::XMLDocumentContext>().sourceStoreHolder->store;
  const auto created = store->resourceStats().totalCreatedAnchors;
  first.removeForProjection();
  second.removeForProjection();
  EXPECT_THAT(svg.projectedTextChildren(), testing::SizeIs(1));
  EXPECT_EQ(store->resourceStats().totalCreatedAnchors, created);
  doc.setSource("<svg/>");
  EXPECT_THAT(svg.projectedTextChildren(), testing::IsEmpty());
  EXPECT_EQ(store->resourceStats().liveAnchorCount, 0u);
}

TEST_F(XMLDocumentTests, ProjectedTextAggregateBytesAreBoundedAndReleasedAcrossParents) {
  for (const std::string_view release : {"remove", "destroy", "reset"}) {
    SCOPED_TRACE(release);
    const std::string source = std::string("<!DOCTYPE svg [<!ENTITY e \"") + std::string(128, 'x') +
                               "\">]><svg><g>&e;</g><g>&e;</g><g>&e;</g></svg>";
    XMLDocument doc = ParseDocument(source, XMLParser::Options::ParseAll());
    XMLNode firstGroup = doc.root().firstChild()->nextSibling()->firstChild().value();
    XMLNode secondGroup = firstGroup.nextSibling().value();
    XMLNode thirdGroup = secondGroup.nextSibling().value();
    XMLNode first = firstGroup.firstChild().value();
    XMLNode second = secondGroup.firstChild().value();
    XMLNode third = thirdGroup.firstChild().value();
    const SourceRange thirdSpan = *third.getNodeLocation();
    ASSERT_THAT(first.value(), Optional(testing::SizeIs(128)));
    auto limits = doc.sourceStore()->resourceLimits();
    limits.maximumSourceSize = source.size();
    ASSERT_THAT(doc.sourceStore()->setResourceLimits(limits), testing::IsTrue());
    const auto created = doc.sourceStore()->resourceStats().totalCreatedAnchors;
    first.removeForProjection();
    second.removeForProjection();
    EXPECT_THAT(firstGroup.projectedTextChildren(), testing::SizeIs(1));
    EXPECT_THAT(secondGroup.projectedTextChildren(), testing::IsEmpty());
    EXPECT_EQ(doc.sourceStore()->resourceStats().totalCreatedAnchors, created);
    if (release == "remove") {
      first.remove();
    } else if (release == "destroy") {
      firstGroup.remove();
      doc.registry().destroy(firstGroup.entityHandle().entity());
    } else {
      doc.setSource(source, source.size());
      third.setSourceStartOffset(thirdSpan.start);
      third.setSourceEndOffset(thirdSpan.end);
    }
    third.removeForProjection();
    EXPECT_THAT(thirdGroup.projectedTextChildren(), testing::SizeIs(1));
  }
}

TEST_F(XMLDocumentTests, ProjectedTextRecordsRetireAnchorsWhenParentIsDestroyed) {
  XMLDocument doc = ParseDocument("<svg><g>first</g></svg>", XMLParser::Options::ParseAll());
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode text = group.firstChild().value();
  text.removeForProjection();
  ASSERT_THAT(group.projectedTextChildren(), testing::SizeIs(1));
  group.remove();
  const auto count = doc.sourceStore()->resourceStats().liveAnchorCount;
  doc.registry().destroy(group.entityHandle().entity());
  EXPECT_EQ(doc.sourceStore()->resourceStats().liveAnchorCount + 2, count);
}

TEST_F(XMLDocumentTests, RenameDoesNotIgnoreRemovedRetainedText) {
  for (const bool cdata : {false, true}) {
    SCOPED_TRACE(cdata ? "CDATA" : "text");
    const std::string first = cdata ? "<![CDATA[first]]>" : "first";
    const std::string second = cdata ? "<![CDATA[second]]>" : "second";
    XMLDocument doc = ParseDocument("<svg>" + first + "<peer/>" + second + "<g><rect/></g></svg>",
                                    XMLParser::Options::ParseAll());
    XMLNode svg = doc.root().firstChild().value();
    XMLNode removed = svg.firstChild().value();
    XMLNode retained = removed.nextSibling()->nextSibling().value();
    ASSERT_THAT(retained.value(), Optional(Eq("second")));
    removed.remove();
    // Removal alone must not be mistaken for parser/projection filtering.

    const auto opening = CompleteClosingFirstGroupRename(doc);
    EXPECT_THAT(opening.applied, testing::IsTrue());
    EXPECT_THAT(doc.sourceDiagnostic(), Optional(testing::_));
    EXPECT_THAT(retained.value(), Optional(Eq("second")));
  }
}

// The incremental reparse keeps comments that the initial parse dropped, so a renamed element's
// children can differ in shape from its reparse. Children with matching ids still keep their nodes.
TEST_F(XMLDocumentTests, ApplySourceEditRenameKeepsIdentifiedChildrenWhenReparseAddsComment) {
  XMLDocument doc = ParseDocument(R"(<svg><g><!--note--><rect id="child"/></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode child = svg.firstChild()->firstChild().value();
  ASSERT_EQ(child.tagName(), XMLQualifiedNameRef("rect"));
  const std::size_t closeOffset = doc.source().find("</g>") + 2;
  ASSERT_TRUE(doc.applySourceEdit(XMLEditIntent{
                                      .range = SourceRange{FileOffset::Offset(closeOffset),
                                                           FileOffset::Offset(closeOffset + 1)},
                                      .replacement = "a",
                                      .sourceVersion = doc.sourceVersion(),
                                  })
                  .applied);
  const std::size_t openOffset = doc.source().find("<g") + 1;

  ApplySourceEditResult opening = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(openOffset), FileOffset::Offset(openOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_THAT(opening.diagnostic, Eq(std::nullopt));
  std::optional<XMLNode> renamed = svg.firstChild();
  ASSERT_TRUE(renamed.has_value());
  EXPECT_EQ(renamed->tagName(), XMLQualifiedNameRef("a"));
  EXPECT_EQ(child.parentElement(), renamed) << "the identified child keeps its node";
  EXPECT_EQ(renamed->lastChild(), std::optional<XMLNode>(child));
  ASSERT_TRUE(renamed->firstChild().has_value());
  EXPECT_EQ(renamed->firstChild()->type(), XMLNode::Type::Comment);
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));

  const std::size_t idOffset = doc.source().find("child");
  ApplySourceEditResult attribute = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(idOffset), FileOffset::Offset(idOffset + 5)},
      .replacement = "kept",
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_THAT(attribute.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(attribute.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(child.getAttribute("id"), Optional(Eq("kept")));
  EXPECT_EQ(doc.source(), R"(<svg><a><!--note--><rect id="kept"/></a></svg>)");
}

// A child kept across the rename is counted once, so a document at its attribute limit can still
// complete a two-step rename whose reparse adds a comment.
TEST_F(XMLDocumentTests, ApplySourceEditRenameCountsReusedChildAttributesOnce) {
  XMLParser::Options options;
  options.maxTotalAttributes = 1;
  XMLDocument doc = ParseDocument(R"(<svg><g><!--note--><rect id="child"/></g></svg>)", options);
  const std::size_t closeOffset = doc.source().find("</g>") + 2;
  ASSERT_TRUE(doc.applySourceEdit(XMLEditIntent{
                                      .range = SourceRange{FileOffset::Offset(closeOffset),
                                                           FileOffset::Offset(closeOffset + 1)},
                                      .replacement = "a",
                                      .sourceVersion = doc.sourceVersion(),
                                  })
                  .applied);
  const std::size_t openOffset = doc.source().find("<g") + 1;

  ApplySourceEditResult opening = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(openOffset), FileOffset::Offset(openOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(opening.applied);
  EXPECT_THAT(opening.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.root().firstChild()->firstChild()->tagName(), XMLQualifiedNameRef("a"));
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

// A rename adds an element while the replaced one stays live, so it is refused before any bytes
// change when the document is at its node or attribute limit.
TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagRenameRespectsTreeLimits) {
  struct LimitCase {
    std::string_view name;
    XMLParser::Options options;
    std::string_view reason;
  };
  XMLParser::Options nodeLimit;
  nodeLimit.maxElements = 2;
  XMLParser::Options attributeLimit;
  attributeLimit.maxTotalAttributes = 2;
  for (const LimitCase& limitCase :
       {LimitCase{"nodes", nodeLimit, "tree-node limit"},
        LimitCase{"attributes", attributeLimit, "total-attribute limit"}}) {
    SCOPED_TRACE(limitCase.name);
    XMLDocument doc = ParseDocument(R"(<svg><rect a="1" b="2"/></svg>)", limitCase.options);
    const std::string sourceBefore(doc.source());
    const std::uint64_t versionBefore = doc.sourceVersion();
    const std::size_t tagOffset = doc.source().find("rect");

    ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(tagOffset), FileOffset::Offset(tagOffset + 4)},
        .replacement = "circle",
        .sourceVersion = doc.sourceVersion(),
    });

    EXPECT_FALSE(result.applied);
    EXPECT_THAT(result, DiagnosticReasonContains(limitCase.reason));
    EXPECT_EQ(doc.source(), sourceBefore);
    EXPECT_EQ(doc.sourceVersion(), versionBefore);
    EXPECT_EQ(doc.root().firstChild()->firstChild()->tagName(), XMLQualifiedNameRef("rect"));
  }
}

// The document element is not replaced by a source edit: renaming it is reported, and undoing the
// keystroke clears the report.
TEST_F(XMLDocumentTests, EntityRenameKeepsDraftAndDecodedTreeUntilOriginalParserRecovery) {
  const std::string source =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg><rect fill="&paint;"/></svg>)";
  XMLDocument doc = ParseDocument(source, XMLParser::Options::ParseAll());
  const XMLNode svg = ElementChild(doc.root(), 0);
  const XMLNode rect = ElementChild(svg, 0);
  const std::size_t offset = source.find("<rect") + 1;
  const auto edited = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 4)},
      .replacement = "circle",
      .sourceVersion = doc.sourceVersion()});
  EXPECT_TRUE(edited.applied);
  EXPECT_THAT(edited.scope, Eq(ReparseScope::Document));
  EXPECT_THAT(edited, DiagnosticReasonContains("entity context"));
  EXPECT_THAT(ElementChild(svg, 0), Eq(rect));
  EXPECT_THAT(rect.tagName(), Eq(XMLQualifiedNameRef("rect")));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_THAT(doc.source(), testing::HasSubstr("<circle fill=\"&paint;\""));
  const auto policy = XMLParser::SourceOptions(doc);
  ASSERT_THAT(policy, testing::Ne(std::nullopt));
  XMLDocument recovered = ParseDocument(doc.source(), *policy);
  EXPECT_THAT(ElementChild(ElementChild(recovered.root(), 0), 0).tagName(),
              Eq(XMLQualifiedNameRef("circle")));
  EXPECT_THAT(ElementChild(ElementChild(recovered.root(), 0), 0).getAttribute("fill"),
              Optional(Eq("red")));
}

TEST_F(XMLDocumentTests, EntityContainerRenameDoesNotPartiallyOverwriteDescendantValues) {
  for (const bool keepComments : {false, true}) {
    auto options = XMLParser::Options::ParseAll();
    options.parseComments = keepComments;
    XMLDocument doc = ParseDocument(
        R"(<!DOCTYPE svg [<!ENTITY paint "red"><!ENTITY label "Hi">]><svg><g fill="&paint;"><!--note--><rect id="child" fill="&paint;"/><text id="label">&label;</text></g></svg>)",
        options);
    XMLNode svg = ElementChild(doc.root(), 0);
    const XMLNode group = ElementChild(svg, 0);
    const XMLNode child = ElementChild(group, 0);
    const XMLNode label = ElementChild(group, 1);
    const std::size_t close = doc.source().find("</g>") + 2;
    ASSERT_TRUE(
        doc.applySourceEdit(XMLEditIntent{.range = SourceRange{FileOffset::Offset(close),
                                                               FileOffset::Offset(close + 1)},
                                          .replacement = "a",
                                          .sourceVersion = doc.sourceVersion()})
            .applied);
    const std::size_t open = doc.source().find("<g") + 1;
    const auto renamed = doc.applySourceEdit(
        XMLEditIntent{.range = SourceRange{FileOffset::Offset(open), FileOffset::Offset(open + 1)},
                      .replacement = "a",
                      .sourceVersion = doc.sourceVersion()});
    EXPECT_THAT(renamed.scope, Eq(ReparseScope::Document));
    EXPECT_THAT(renamed, DiagnosticReasonContains("entity context"));
    EXPECT_THAT(ElementChild(svg, 0), Eq(group));
    EXPECT_THAT(ElementChild(group, 0), Eq(child));
    EXPECT_THAT(ElementChild(group, 1), Eq(label));
    EXPECT_THAT(child.getAttribute("fill"), Optional(Eq("red")));
    EXPECT_THAT(label.firstChild()->value(), Optional(Eq("Hi")));
    const auto policy = XMLParser::SourceOptions(doc);
    ASSERT_THAT(policy, testing::Ne(std::nullopt));
    XMLDocument recovered = ParseDocument(doc.source(), *policy);
    const XMLNode recoveredGroup = ElementChild(ElementChild(recovered.root(), 0), 0);
    EXPECT_THAT(recoveredGroup.tagName(), Eq(XMLQualifiedNameRef("a")));
    EXPECT_THAT(ElementChild(recoveredGroup, 0).getAttribute("fill"), Optional(Eq("red")));
    EXPECT_THAT(ElementChild(recoveredGroup, 1).firstChild()->value(), Optional(Eq("Hi")));
  }
}

TEST_F(XMLDocumentTests, EntityRecoveryRetainsDisabledTranslationAndRestrictivePolicy) {
  for (int mode = 0; mode < 3; ++mode) {
    auto options = XMLParser::Options::ParseAll();
    if (mode == 0) {
      options.parseCustomEntities = false;
    }
    if (mode == 1) {
      options.disableEntityTranslation = true;
    }
    if (mode == 2) {
      options.maxEntityDepth = 0;
    }
    const std::string source =
        mode == 1 ? R"(<svg><rect fill="&amp;"/></svg>)"
                  : R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg><rect fill="&paint;"/></svg>)";
    XMLDocument doc = ParseDocument(source, options);
    const XMLNode svg = ElementChild(doc.root(), 0);
    const auto fill = ElementChild(svg, 0).getAttribute("fill");
    const std::size_t offset = doc.source().find("<rect") + 1;
    const auto edited = doc.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 4)},
        .replacement = "circle",
        .sourceVersion = doc.sourceVersion()});
    EXPECT_THAT(edited.scope, Eq(ReparseScope::Document));
    EXPECT_THAT(edited, DiagnosticReasonContains("entity context"));
    EXPECT_THAT(ElementChild(svg, 0).getAttribute("fill"), Eq(fill));
    const auto policy = XMLParser::SourceOptions(doc);
    ASSERT_THAT(policy, testing::Ne(std::nullopt));
    EXPECT_THAT(*policy, Eq(options));
    XMLDocument recovered = ParseDocument(doc.source(), *policy);
    EXPECT_THAT(ElementChild(ElementChild(recovered.root(), 0), 0).getAttribute("fill"), Eq(fill));
  }
}

TEST_F(XMLDocumentTests, EntityBudgetRemainsGlobalAtOriginalPolicyRecovery) {
  auto options = XMLParser::Options::ParseAll();
  options.maxEntitySubstitutions = 1;
  const std::string source =
      R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg><rect fill="&paint;"/></svg>)";
  XMLDocument doc = ParseDocument(source, options);
  const XMLNode oldRect = ElementChild(ElementChild(doc.root(), 0), 0);
  const std::size_t offset = source.find("<rect") + 1;
  const auto edited = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 4)},
      .replacement = "circle stroke='&paint;'",
      .sourceVersion = doc.sourceVersion()});
  EXPECT_THAT(edited.scope, Eq(ReparseScope::Document));
  EXPECT_THAT(edited, DiagnosticReasonContains("entity context"));
  EXPECT_THAT(oldRect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_THAT(oldRect.getAttribute("stroke"), Eq(std::nullopt));
  const auto policy = XMLParser::SourceOptions(doc);
  ASSERT_THAT(policy, testing::Ne(std::nullopt));
  auto refused = XMLParser::Parse(doc.source(), *policy);
  ASSERT_TRUE(refused.hasError());
  EXPECT_THAT(refused.error().reason, testing::HasSubstr("Entity substitution limit"));
  const std::size_t remove = doc.source().find(" stroke=");
  ASSERT_TRUE(
      doc.applySourceEdit(XMLEditIntent{.range = SourceRange{FileOffset::Offset(remove),
                                                             FileOffset::Offset(remove + 17)},
                                        .replacement = "",
                                        .sourceVersion = doc.sourceVersion()})
          .applied);
  XMLDocument recovered = ParseDocument(doc.source(), *policy);
  EXPECT_THAT(ElementChild(ElementChild(recovered.root(), 0), 0).getAttribute("fill"),
              Optional(Eq("red")));
}

TEST_F(XMLDocumentTests, SourceParserPolicyTracksStoreIdentityAndTightenedCeilings) {
  XMLDocument doc = ParseDocument("<svg><rect/></svg>");
  ASSERT_THAT(XMLParser::SourceOptions(doc), testing::Ne(std::nullopt));
  doc.setSourceEditTreeLimits(5, 4);
  auto limits = doc.sourceStore()->resourceLimits();
  limits.maximumSourceSize = doc.source().size();
  ASSERT_TRUE(doc.sourceStore()->setResourceLimits(limits));
  const auto policy = XMLParser::SourceOptions(doc);
  ASSERT_THAT(policy, testing::Ne(std::nullopt));
  EXPECT_THAT(policy->maxElements, Eq(5));
  EXPECT_THAT(policy->maxNestingDepth, Eq(4));
  EXPECT_THAT(policy->maximumInputSize, Eq(doc.source().size()));
  doc.setSource("<svg/>");
  EXPECT_THAT(XMLParser::SourceOptions(doc), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, OriginalEntityRecoveryKeepsUnknownAndExternalReferencesLiteral) {
  auto options = XMLParser::Options::ParseAll();
  XMLDocument doc = ParseDocument(
      R"(<!DOCTYPE svg [<!ENTITY external SYSTEM "not-opened.svg">]><svg><rect fill="&external;" title="&unknown;"/></svg>)",
      options);
  const auto offset = doc.source().find("<rect") + 1;
  const auto edited = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 4)},
      .replacement = "circle",
      .sourceVersion = doc.sourceVersion()});
  EXPECT_THAT(edited.scope, Eq(ReparseScope::Document));
  EXPECT_THAT(edited, DiagnosticReasonContains("entity context"));
  const auto policy = XMLParser::SourceOptions(doc);
  ASSERT_THAT(policy, testing::Ne(std::nullopt));
  XMLDocument recovered = ParseDocument(doc.source(), *policy);
  const XMLNode circle = ElementChild(ElementChild(recovered.root(), 0), 0);
  EXPECT_THAT(circle.getAttribute("fill"), Optional(Eq("&external;")));
  EXPECT_THAT(circle.getAttribute("title"), Optional(Eq("&unknown;")));
}

TEST_F(XMLDocumentTests, SourceReplacementCannotReusePriorOrGuessedEntityPolicy) {
  auto options = XMLParser::Options::ParseAll();
  options.disableEntityTranslation = true;
  for (const std::string_view newSource :
       {R"(<svg><rect fill="&amp;"/></svg>)",
        R"(<!DOCTYPE svg [<!ENTITY paint "blue">]><svg><rect fill="&paint;"/></svg>)"}) {
    XMLDocument doc = ParseDocument(R"(<svg><rect fill="&amp;"/></svg>)", options);
    const XMLNode rect = ElementChild(ElementChild(doc.root(), 0), 0);
    doc.setSource(std::string(newSource));
    const auto offset = newSource.find("<rect") + 1;
    const auto edited = doc.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 4)},
        .replacement = "circle",
        .sourceVersion = doc.sourceVersion()});
    EXPECT_THAT(edited.scope, Eq(ReparseScope::Document));
    EXPECT_THAT(edited, DiagnosticReasonContains("parser policy is unavailable"));
    EXPECT_THAT(XMLParser::SourceOptions(doc), Eq(std::nullopt));
    EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("&amp;")));
    EXPECT_THAT(rect.tagName(), Eq(XMLQualifiedNameRef("rect")));
  }
}

TEST_F(XMLDocumentTests, UnacceptedPrologPreventsLaterContextFreeFragmentTranslation) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  const auto rect = ElementChild(ElementChild(doc.root(), 0), 0);
  ASSERT_TRUE(
      doc.applySourceEdit(
             XMLEditIntent{.range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)},
                           .replacement = R"(<!DOCTYPE svg [<!ENTITY paint "blue">)",
                           .sourceVersion = doc.sourceVersion()})
          .applied);
  const auto offset = doc.source().find("red");
  const auto edited = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(offset), FileOffset::Offset(offset + 3)},
      .replacement = "&paint;",
      .sourceVersion = doc.sourceVersion()});
  EXPECT_THAT(edited.scope, Eq(ReparseScope::Document));
  EXPECT_THAT(edited, DiagnosticReasonContains("entity context"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
}

TEST_F(XMLDocumentTests, SameStoreDoctypeEditNeverReusesOldDeclarationsForFragmentSync) {
  XMLDocument doc =
      ParseDocument(R"(<!DOCTYPE svg [<!ENTITY paint "red">]><svg><rect fill="&paint;"/></svg>)",
                    XMLParser::Options::ParseAll());
  const auto* store = doc.sourceStore();
  const XMLNode rect = ElementChild(ElementChild(doc.root(), 0), 0);
  const auto color = doc.source().find("red");
  ASSERT_TRUE(doc.applySourceEdit(XMLEditIntent{.range = SourceRange{FileOffset::Offset(color),
                                                                     FileOffset::Offset(color + 3)},
                                                .replacement = "blue",
                                                .sourceVersion = doc.sourceVersion()})
                  .applied);
  EXPECT_THAT(doc.sourceStore(), Eq(store));
  const auto tag = doc.source().find("<rect") + 1;
  const auto renamed = doc.applySourceEdit(
      XMLEditIntent{.range = SourceRange{FileOffset::Offset(tag), FileOffset::Offset(tag + 4)},
                    .replacement = "circle",
                    .sourceVersion = doc.sourceVersion()});
  EXPECT_THAT(renamed, DiagnosticReasonContains("entity context"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  const auto policy = XMLParser::SourceOptions(doc);
  ASSERT_THAT(policy, testing::Ne(std::nullopt));
  XMLDocument recovered = ParseDocument(doc.source(), *policy);
  EXPECT_THAT(ElementChild(ElementChild(recovered.root(), 0), 0).getAttribute("fill"),
              Optional(Eq("blue")));
}

TEST_F(XMLDocumentTests, ApplySourceEditDocumentElementRenameIsReportedAndUndoable) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  const std::size_t insertOffset = std::string_view("<svg").size();

  ApplySourceEditResult typed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertOffset), FileOffset::Offset(insertOffset)},
      .replacement = "X",
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_TRUE(typed.applied);
  EXPECT_THAT(typed, DiagnosticReasonContains("document element cannot be renamed"));
  EXPECT_EQ(doc.root().firstChild(), std::optional<XMLNode>(svg));
  EXPECT_EQ(svg.tagName(), XMLQualifiedNameRef("svg"));

  ApplySourceEditResult undone = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(insertOffset), FileOffset::Offset(insertOffset + 1)},
      .replacement = "",
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_TRUE(undone.applied);
  EXPECT_THAT(undone.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><rect/></svg>)");
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

// An element with content needs both tags renamed. The opening-tag edit alone leaves mismatched
// tags, which is reported; renaming the closing tag to match then replaces the element with its
// content intact.
TEST_F(XMLDocumentTests, ApplySourceEditRenamingBothTagsReplacesElementWithContent) {
  XMLDocument doc = ParseDocument(R"(<svg><g id="group"><rect id="child"/></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode group = svg.firstChild().value();
  const std::size_t openOffset = doc.source().find("<g") + 1;

  ApplySourceEditResult opening = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(openOffset), FileOffset::Offset(openOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_TRUE(opening.applied);
  EXPECT_TRUE(opening.diagnostic.has_value()) << "<a ...></g> is malformed";
  EXPECT_EQ(svg.firstChild(), std::optional<XMLNode>(group)) << "the tree keeps the last valid DOM";

  const std::size_t closeOffset = doc.source().find("</g>") + 2;
  ApplySourceEditResult closing = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(closeOffset), FileOffset::Offset(closeOffset + 1)},
      .replacement = "a",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(closing.applied);
  EXPECT_THAT(closing.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><a id="group"><rect id="child"/></a></svg>)");
  std::optional<XMLNode> renamed = svg.firstChild();
  ASSERT_TRUE(renamed.has_value());
  EXPECT_EQ(renamed->tagName(), XMLQualifiedNameRef("a"));
  ASSERT_TRUE(renamed->firstChild().has_value());
  EXPECT_EQ(renamed->firstChild()->tagName(), XMLQualifiedNameRef("rect"));
  EXPECT_THAT(renamed->firstChild()->getAttribute("id"), Optional(Eq("child")));
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagMalformedAttributeReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t strokeOffset = doc.source().find(R"(stroke="blue")");
  ASSERT_NE(strokeOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(strokeOffset), FileOffset::Offset(strokeOffset + 13)},
      .replacement = "stroke=",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result, DiagnosticReasonContains("not enclosed in quotes"));
  EXPECT_THAT(rect.getAttribute("stroke"), Optional(Eq("blue")));
}

TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagMissingTerminatorReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t terminatorOffset = doc.source().find("/>");
  ASSERT_NE(terminatorOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(terminatorOffset),
                           FileOffset::Offset(terminatorOffset + 2)},
      .replacement = "",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result, DiagnosticReasonContains("opening tag malformed"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
}

TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagIgnoresGreaterThanInSingleQuotedValue) {
  XMLDocument doc = ParseDocument(R"(<svg><rect data='a>b' fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t editStart = doc.source().find(R"( fill="red")");
  const std::size_t editEnd = doc.source().find("/>", editStart);
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"( stroke="blue")",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getAttribute("data"), Optional(Eq("a>b")));
  EXPECT_FALSE(rect.hasAttribute("fill"));
  EXPECT_THAT(rect.getAttribute("stroke"), Optional(Eq("blue")));
}

TEST_F(XMLDocumentTests, ApplySourceEditOpeningTagIgnoresGreaterThanInDoubleQuotedValue) {
  XMLDocument doc = ParseDocument(R"(<svg><rect data="a>b" fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t editStart = doc.source().find(R"( fill="red")");
  const std::size_t editEnd = doc.source().find("/>", editStart);
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"( stroke="blue")",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getAttribute("data"), Optional(Eq("a>b")));
  EXPECT_FALSE(rect.hasAttribute("fill"));
  EXPECT_THAT(rect.getAttribute("stroke"), Optional(Eq("blue")));
}

TEST_F(XMLDocumentTests, ApplySourceEditDirtyOpeningTagUsesNodeRangeForDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t fillOffset = doc.source().find("fill");
  ASSERT_NE(fillOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()->replace(fillOffset, 1, "<").has_value());
  rect.clearAttributeSourceLocation("fill");
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "blue",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result, DiagnosticReasonContains("opening tag malformed"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
}

TEST_F(XMLDocumentTests, ApplySourceEditWithStaleElementStartFallsBackToParentSubtreeScope) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t rectNameOffset = doc.source().find("rect");
  ASSERT_NE(rectNameOffset, std::string_view::npos);
  rect.setSourceStartOffset(FileOffset::Offset(rectNameOffset));

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range =
          SourceRange{FileOffset::Offset(rectNameOffset), FileOffset::Offset(rectNameOffset + 4)},
      .replacement = "rect",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(rect.tagName(), XMLQualifiedNameRef("rect"));
}

TEST_F(XMLDocumentTests, ApplySourceEditAtOpeningTagStartUsesElementSubtreeScope) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  const std::size_t rectStart = doc.source().find("<rect");
  ASSERT_NE(rectStart, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(rectStart), FileOffset::Offset(rectStart)},
      .replacement = "<!-- marker -->",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr("marker"));
}

TEST_F(XMLDocumentTests, ApplySourceEditTextNodeScopeUpdatesValue) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode data = doc.root().firstChild()->firstChild()->firstChild().value();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "world",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><text>world</text></svg>)");
  const std::optional<SourceRange> nodeLocation = data.getNodeLocation();
  ASSERT_TRUE(nodeLocation.has_value());
  EXPECT_EQ(nodeLocation->start.offset, std::optional(textOffset));
  EXPECT_EQ(nodeLocation->end.offset, std::optional(textOffset + 5));
  const std::optional<SourceRange> valueLocation = data.getValueLocation();
  ASSERT_TRUE(valueLocation.has_value());
  EXPECT_EQ(valueLocation->start.offset, std::optional(textOffset));
  EXPECT_EQ(valueLocation->end.offset, std::optional(textOffset + 5));
}

TEST_F(XMLDocumentTests, ApplySourceEditDataNodeWithoutValueLocationUsesNodeRange) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode data = text.firstChild().value();
  data.clearValueLocation();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "world",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(data.value(), Optional(Eq("world")));
  EXPECT_THAT(text.value(), Optional(Eq("world")));
}

TEST_F(XMLDocumentTests, ApplySourceEditElementTextContentFallbackUpdatesValue) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode textChild = text.firstChild().value();
  textChild.clearSourceLocation();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "world",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(text.value(), Optional(Eq("world")));
  EXPECT_EQ(doc.source(), R"(<svg><text>world</text></svg>)");
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::NodeValueChanged));
}

TEST_F(XMLDocumentTests, ApplySourceEditChildTextValueLocationUpdatesChildWithoutNodeRange) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode textChild = text.firstChild().value();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  textChild.clearSourceLocation();
  textChild.setValueLocation(
      SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)});

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "world",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(textChild.value(), Optional(Eq("world")));
  EXPECT_THAT(text.value(), Optional(Eq("world")));
  EXPECT_EQ(doc.source(), R"(<svg><text>world</text></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditElementTextFallbackUsesTagBoundaries) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode textChild = text.firstChild().value();
  textChild.clearSourceLocation();
  text.clearValueLocation();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "world",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(text.value(), Optional(Eq("world")));
}

TEST_F(XMLDocumentTests,
       ApplySourceEditElementTextWithStaleClosingTagFallsBackToElementSubtreeScope) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode textChild = text.firstChild().value();
  textChild.clearSourceLocation();
  text.clearValueLocation();
  const std::size_t closingOffset = doc.source().find("</text>");
  ASSERT_NE(closingOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()
                  ->replace(closingOffset, std::string_view("</text>").size(), "")
                  .has_value());

  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "world",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result, DiagnosticReasonContains("Mismatched closing tag"));
  EXPECT_THAT(text.value(), Optional(Eq("hello")));
}

TEST_F(XMLDocumentTests, ApplySourceEditElementTextWithElementChildUsesSubtreeScope) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello<tspan/>world</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode textChild = text.firstChild().value();
  textChild.clearSourceLocation();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "hi",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(text.firstChild()->value(), Optional(Eq("hi")));
}

TEST_F(XMLDocumentTests, ApplySourceEditCDataTextNodeScopeUpdatesRawText) {
  XMLDocument doc = ParseDocument(R"(<svg><![CDATA[hello < world]]></svg>)");
  const std::size_t textOffset = doc.source().find("hello < world");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 13)},
      .replacement = "goodbye & ok",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  XMLNode cdata = doc.root().firstChild()->firstChild().value();
  EXPECT_EQ(cdata.type(), XMLNode::Type::CData);
  EXPECT_THAT(cdata.value(), Optional(Eq("goodbye & ok")));
  EXPECT_EQ(doc.source(), R"(<svg><![CDATA[goodbye & ok]]></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditParsedCommentTextNodeScopeUpdatesRawText) {
  ParseResult<XMLDocument> maybeDocument =
      XMLParser::Parse(R"(<svg><!--hello--></svg>)", XMLParser::Options::ParseAll());
  ASSERT_THAT(maybeDocument, NoParseError());
  XMLDocument doc = std::move(maybeDocument.result());
  XMLNode comment = doc.root().firstChild()->firstChild().value();
  ASSERT_EQ(comment.type(), XMLNode::Type::Comment);
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "goodbye",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(comment.value(), Optional(Eq("goodbye")));
  EXPECT_EQ(doc.source(), R"(<svg><!--goodbye--></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditCommentTextNodeScopeUpdatesRawText) {
  XMLDocument doc = ParseDocument(R"(<svg><!--hello--></svg>)");
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "goodbye",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><!--goodbye--></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditParsedCommentRejectsSplitCommentStructure) {
  ParseResult<XMLDocument> maybeDocument =
      XMLParser::Parse(R"(<svg><!--hello--></svg>)", XMLParser::Options::ParseAll());
  ASSERT_THAT(maybeDocument, NoParseError());
  XMLDocument doc = std::move(maybeDocument.result());
  XMLNode comment = doc.root().firstChild()->firstChild().value();
  ASSERT_EQ(comment.type(), XMLNode::Type::Comment);
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "goodbye--><!--again",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result, DiagnosticReasonContains("changed the local XML structure"));
  EXPECT_THAT(comment.value(), Optional(Eq("hello")));
  EXPECT_EQ(doc.source(), R"(<svg><!--goodbye--><!--again--></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditTextNodeAcceptsInsertedMarkup) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode textNode = text.firstChild().value();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "<tspan/>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(textNode.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(DescribeTree(doc), Eq(DescribeTree(ParseDocument(doc.source()))));
}

TEST_F(XMLDocumentTests, ApplySourceEditTextNodeAcceptsEmptyReplacement) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode textNode = text.firstChild().value();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(textNode.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(text.firstChild(), Eq(std::nullopt));
  EXPECT_THAT(DescribeTree(doc), Eq(DescribeTree(ParseDocument(doc.source()))));
}

ApplySourceEditResult ReplaceSource(XMLDocument& document, std::size_t start, std::size_t end,
                                    std::string_view replacement) {
  return document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(end)},
      .replacement = std::string(replacement),
      .sourceVersion = document.sourceVersion(),
  });
}

/// Replaces source and expects that the document then matches it. If the source is not well formed,
/// the edit is reported and the document stays as it was.
void ReplaceAndCompare(XMLDocument& document, std::size_t start, std::size_t end,
                       std::string_view replacement) {
  const std::string treeBefore = DescribeTree(document, /*withRanges=*/false);
  const ApplySourceEditResult edit = ReplaceSource(document, start, end, replacement);
  SCOPED_TRACE(std::string(document.source()));
  EXPECT_THAT(edit.applied, testing::IsTrue());
  ParseResult<XMLDocument> fresh =
      XMLParser::Parse(document.source(), XMLParser::Options::ParseAll());
  if (fresh.hasError()) {
    EXPECT_THAT(edit.diagnostic, testing::Ne(std::nullopt));
    EXPECT_THAT(DescribeTree(document, /*withRanges=*/false), Eq(treeBefore));
    return;
  }
  EXPECT_THAT(edit.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(document.sourceDiagnostic(), Eq(std::nullopt));
  EXPECT_THAT(DescribeTree(document), Eq(DescribeTree(fresh.result())));
}

/// All views refer to string literals.
struct TypedInTextCase {
  std::string_view before;  ///< Source in front of the cursor.
  std::string_view typed;   ///< Source that is typed, one character at a time.
  std::string_view after;   ///< Source behind the cursor.
};

class XMLDocumentTypedInTextTest : public testing::TestWithParam<TypedInTextCase> {};

TEST_P(XMLDocumentTypedInTextTest, FollowsTheSourceWhileTypingAndDeleting) {
  const auto [before, typed, after] = GetParam();
  XMLDocument doc =
      ParseDocument(std::string(before) + std::string(after), XMLParser::Options::ParseAll());
  const auto type = [&doc, &before, &typed](std::size_t from) {
    for (std::size_t i = from; i < typed.size(); ++i) {
      ReplaceAndCompare(doc, before.size() + i, before.size() + i, typed.substr(i, 1));
    }
  };

  type(0);
  for (std::size_t kept = typed.size(); kept > 0; --kept) {
    SCOPED_TRACE(kept - 1);
    for (std::size_t i = typed.size(); i >= kept; --i) {
      ReplaceAndCompare(doc, before.size() + i - 1, before.size() + i, "");
    }
    type(kept - 1);
  }
  EXPECT_THAT(doc.source(), Eq(std::string(before) + std::string(typed) + std::string(after)));
}

INSTANTIATE_TEST_SUITE_P(
    Contents, XMLDocumentTypedInTextTest,
    testing::Values(TypedInTextCase{"<svg><g>", "<rect/>", "\n  </g></svg>"},
                    TypedInTextCase{"<svg><g>\n  ", "<rect x='1'/>", "\n</g></svg>"},
                    TypedInTextCase{"<svg><g>\n  ", "<rect/>", "</g></svg>"},
                    TypedInTextCase{"<svg><text>a", "<b i='>'>c</b>", "d</text></svg>"},
                    TypedInTextCase{"<svg><text>a", "<![CDATA[<b/>]]>", "d</text></svg>"},
                    TypedInTextCase{"<svg><text>a", "<!--c-->", "d</text></svg>"},
                    TypedInTextCase{"<svg><text>a", "&amp;<b/>&lt;", "d</text></svg>"},
                    TypedInTextCase{"<svg><text>a<b/>", "c<d/>", "<e/>f</text></svg>"},
                    TypedInTextCase{"<svg>\n", "<rect/>", "\n<g/>\n</svg>"},
                    TypedInTextCase{"<svg><text>", "hello", "</text></svg>"}));

TEST_F(XMLDocumentTests, DeletedTextCanBeTypedAgain) {
  for (const std::string_view after : {"</text></svg>", "<b/></text></svg>"}) {
    XMLDocument doc = ParseDocument("<svg><text>hello" + std::string(after));

    ReplaceAndCompare(doc, 11, 16, "");
    EXPECT_THAT(doc.source(), Eq("<svg><text>" + std::string(after)));
    for (const std::string_view character : {"o", "l", "l", "e", "h"}) {
      ReplaceAndCompare(doc, 11, 11, character);
    }
    EXPECT_THAT(doc.source(), Eq("<svg><text>hello" + std::string(after)));
  }
}

TEST_F(XMLDocumentTests, TagsTypedInTwoTextsWrapTheElementBetweenThem) {
  XMLDocument doc = ParseDocument("<svg><g>a<b/>c</g></svg>");
  const std::string_view source = doc.source();
  ASSERT_THAT(source.substr(9, 4), Eq("<b/>"));

  EXPECT_THAT(ReplaceSource(doc, 9, 9, "<w>").diagnostic, testing::Ne(std::nullopt));
  ReplaceAndCompare(doc, 16, 16, "</w>");

  EXPECT_THAT(doc.source(), Eq("<svg><g>a<w><b/></w>c</g></svg>"));
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, TextThatDoesNotParseClearsItsDiagnosticWhenFixed) {
  XMLDocument doc = ParseDocument("<svg><g>ab</g></svg>");

  EXPECT_THAT(ReplaceSource(doc, 8, 8, "&#;").diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(ReplaceSource(doc, 13, 13, "<").diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(ReplaceSource(doc, 13, 14, "").diagnostic, testing::Ne(std::nullopt));
  ReplaceAndCompare(doc, 8, 11, "");

  EXPECT_THAT(doc.source(), Eq("<svg><g>ab</g></svg>"));
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, TextNextToABrokenTagCanBeEdited) {
  XMLDocument doc = ParseDocument("<svg><g>a<b x='1'/>ce</g></svg>");

  EXPECT_THAT(ReplaceSource(doc, 16, 17, "").diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(ReplaceSource(doc, 8, 8, "z").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(ReplaceSource(doc, 20, 20, "d").diagnostic, Eq(std::nullopt));
  ReplaceAndCompare(doc, 17, 17, "'");

  EXPECT_THAT(doc.source(), Eq("<svg><g>za<b x='1'/>cde</g></svg>"));
}

TEST_F(XMLDocumentTests, MarkupTypedInTextMovesTheValueOfTheElement) {
  XMLDocument doc = ParseDocument("<svg><text>ab</text></svg>");
  const XMLNode text = doc.root().firstChild()->firstChild().value();

  ReplaceAndCompare(doc, 12, 12, "<c/>");

  const XMLDocument fresh = ParseDocument(doc.source());
  const XMLNode freshText = fresh.root().firstChild()->firstChild().value();
  EXPECT_THAT(text.value(), Eq(freshText.value()));
  EXPECT_THAT(text.getValueLocation(), Eq(freshText.getValueLocation()));
}

TEST_F(XMLDocumentTests, MarkupTypedInTextKeepsTheOtherNodes) {
  XMLDocument doc = ParseDocument("<svg><g i='1'>a<b/>c<d/></g></svg>");
  const XMLNode element = doc.root().firstChild()->firstChild().value();
  std::vector<XMLNode> children;
  for (auto child = element.firstChild(); child; child = child->nextSibling()) {
    children.push_back(*child);
  }
  ASSERT_THAT(children, testing::SizeIs(4));
  const std::size_t offset = doc.source().find("c<d/>");

  ReplaceAndCompare(doc, offset, offset + 1, "c<e/>f");

  EXPECT_THAT(doc.root().firstChild()->firstChild(), Eq(element));
  EXPECT_THAT(element.getAttribute("i"), Optional(Eq("1")));
  EXPECT_THAT(element.firstChild(), Eq(children[0]));
  EXPECT_THAT(children[0].nextSibling(), Eq(children[1]));
  EXPECT_THAT(element.lastChild(), Eq(children[3]));
  // The text that the edit changed is a new node. The old one is out of the tree.
  EXPECT_THAT(children[2].parentElement(), Eq(std::nullopt));
  EXPECT_THAT(children[2].value(), Optional(Eq("c")));
}

TEST_F(XMLDocumentTests, ApplySourceEditTextNodePreservesLiteralAmpersand) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode textNode = doc.root().firstChild()->firstChild()->firstChild().value();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "&",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(textNode.value(), Optional(Eq("&")));
}

TEST_F(XMLDocumentTests, ApplySourceEditRejectsInvalidReplacementText) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);
  const std::string invalidText("bad\001", 4);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = invalidText,
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_FALSE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result, DiagnosticReasonContains("Invalid source replacement"));
  EXPECT_EQ(doc.source(), R"(<svg><text>hello</text></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditElementSubtreeReusesAndReplacesChildren) {
  XMLDocument doc =
      ParseDocument(R"(<svg><g><rect id="keep" fill="red"/><circle id="drop"/></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode rect = group.firstChild().value();
  const std::size_t editStart = doc.source().find("<rect");
  const std::size_t editEnd = doc.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"(<rect id="keep" fill="blue"/><path id="new"/>)",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_TRUE(group.firstChild().has_value());
  EXPECT_EQ(*group.firstChild(), rect);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  ASSERT_TRUE(rect.nextSibling().has_value());
  EXPECT_EQ(rect.nextSibling()->tagName(), XMLQualifiedNameRef("path"));
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::SubtreeReplaced));
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::NodeInserted));
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::NodeRemoved));
}

TEST_F(XMLDocumentTests, RepeatedSubtreeEditsEnforceLiveTotalAttributeLimitTransactionally) {
  XMLParser::Options options;
  options.maxTotalAttributes = 6;
  XMLDocument doc =
      ParseDocument(R"(<root a="1"><host id="h"><child id="c" x="1"/></host></root>)", options);

  const std::string_view initialChild = R"(<child id="c" x="1"/>)";
  std::size_t editStart = doc.source().find(initialChild);
  ASSERT_NE(editStart, std::string_view::npos);
  ApplySourceEditResult accepted = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + initialChild.size())},
      .replacement = R"(<child id="c" x="1"/><new id="n" y="1"/>)",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(accepted.applied);
  ASSERT_THAT(accepted.diagnostic, Eq(std::nullopt));

  const std::string_view currentChildren = R"(<child id="c" x="1"/><new id="n" y="1"/>)";
  editStart = doc.source().find(currentChildren);
  ASSERT_NE(editStart, std::string_view::npos);
  const std::string sourceBefore = std::string(doc.source());
  const std::uint64_t versionBefore = doc.sourceVersion();
  ApplySourceEditResult rejected = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart),
                           FileOffset::Offset(editStart + currentChildren.size())},
      .replacement = R"(<child id="c" x="1"/><new id="n" y="1"/><extra id="e"/>)",
      .sourceVersion = versionBefore,
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_EQ(rejected.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(rejected, DiagnosticReasonContains("total-attribute limit"));
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  XMLNode host = doc.root().firstChild()->firstChild().value();
  ASSERT_TRUE(host.firstChild().has_value());
  EXPECT_EQ(host.firstChild()->tagName(), XMLQualifiedNameRef("child"));
  ASSERT_TRUE(host.firstChild()->nextSibling().has_value());
  EXPECT_EQ(host.firstChild()->nextSibling()->tagName(), XMLQualifiedNameRef("new"));
  EXPECT_THAT(host.firstChild()->nextSibling()->nextSibling(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, RepeatedElementSubtreeEditsRetireHistoricalSourceAnchors) {
  constexpr std::size_t kChildCount = 32;
  constexpr std::size_t kEditCount = 16;
  std::string children;
  for (std::size_t index = 0; index < kChildCount; ++index) {
    children += "<item id='" + std::to_string(index) + "'/>";
  }

  XMLDocument document = ParseDocument("<root>" + children + "</root>");
  XMLSourceStore* store = document.sourceStore();
  ASSERT_NE(store, nullptr);
  XMLNode root = document.root().firstChild().value();
  const std::size_t editStart = document.source().find("<item");
  const std::size_t editEnd = document.source().find("</root>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  const XMLSourceStore::ResourceStats initialStats = store->resourceStats();
  ASSERT_GT(initialStats.liveAnchorCount, 0u);
  XMLSourceStore::ResourceLimits limits = store->resourceLimits();
  limits.maximumAnchorUpdateWorkPerEdit = initialStats.liveAnchorCount;
  ASSERT_TRUE(store->setResourceLimits(limits));

  for (std::size_t edit = 0; edit < kEditCount; ++edit) {
    ApplySourceEditResult result = document.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
        .replacement = children,
        .sourceVersion = document.sourceVersion(),
    });
    ASSERT_TRUE(result.applied) << "edit " << edit;
    ASSERT_EQ(result.scope, ReparseScope::ElementSubtree) << "edit " << edit;
    ASSERT_EQ(result.diagnostic, std::nullopt) << "edit " << edit;
    EXPECT_EQ(store->resourceStats().liveAnchorCount, initialStats.liveAnchorCount);
  }

  const XMLSourceStore::ResourceStats repeatedEditStats = store->resourceStats();
  EXPECT_EQ(repeatedEditStats.liveAnchorCount, initialStats.liveAnchorCount);
  EXPECT_LE(repeatedEditStats.peakLiveAnchorCount, initialStats.liveAnchorCount + 4);
  EXPECT_GT(repeatedEditStats.totalCreatedAnchors, initialStats.totalCreatedAnchors);
  EXPECT_GT(repeatedEditStats.totalRetiredAnchors, initialStats.totalRetiredAnchors);
  EXPECT_EQ(repeatedEditStats.lastAnchorUpdateWork, initialStats.liveAnchorCount);
  EXPECT_EQ(repeatedEditStats.totalAnchorUpdateWork,
            initialStats.totalAnchorUpdateWork + kEditCount * initialStats.liveAnchorCount);

  std::vector<XMLNode> childrenBeforeRejection;
  for (std::optional<XMLNode> child = root.firstChild(); child.has_value();
       child = child->nextSibling()) {
    childrenBeforeRejection.push_back(*child);
  }
  ASSERT_EQ(childrenBeforeRejection.size(), kChildCount);
  limits.maximumAnchorUpdateWorkPerEdit = initialStats.liveAnchorCount - 1;
  ASSERT_TRUE(store->setResourceLimits(limits));
  const std::string sourceBeforeRejection(document.source());
  const std::string treeBeforeRejection = WriteXmlNode(root).value();
  const std::uint64_t versionBeforeRejection = document.sourceVersion();

  ApplySourceEditResult rejected = document.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = children,
      .sourceVersion = document.sourceVersion(),
  });

  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains("Invalid source replacement"));
  EXPECT_EQ(document.source(), sourceBeforeRejection);
  EXPECT_EQ(WriteXmlNode(root).value(), treeBeforeRejection);
  EXPECT_EQ(document.sourceVersion(), versionBeforeRejection);
  std::vector<XMLNode> childrenAfterRejection;
  for (std::optional<XMLNode> child = root.firstChild(); child.has_value();
       child = child->nextSibling()) {
    childrenAfterRejection.push_back(*child);
  }
  EXPECT_EQ(childrenAfterRejection, childrenBeforeRejection);

  const XMLSourceStore::ResourceStats rejectedStats = store->resourceStats();
  EXPECT_EQ(rejectedStats.liveAnchorCount, repeatedEditStats.liveAnchorCount);
  EXPECT_EQ(rejectedStats.totalCreatedAnchors, repeatedEditStats.totalCreatedAnchors);
  EXPECT_EQ(rejectedStats.totalRetiredAnchors, repeatedEditStats.totalRetiredAnchors);
  EXPECT_EQ(rejectedStats.totalAnchorUpdateWork, repeatedEditStats.totalAnchorUpdateWork);
  EXPECT_EQ(rejectedStats.lastAnchorUpdateWork, 0u);
  EXPECT_EQ(rejectedStats.anchorUpdateWorkRejections,
            repeatedEditStats.anchorUpdateWorkRejections + 1);
}

TEST_F(XMLDocumentTests, ApplySourceEditElementSubtreeReusedChildRemovesAttribute) {
  XMLDocument doc = ParseDocument(R"(<svg><g><rect id="keep" fill="red"/></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode rect = group.firstChild().value();
  const std::size_t editStart = doc.source().find("<rect");
  const std::size_t editEnd = doc.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"(<rect id="keep"/>)",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_TRUE(group.firstChild().has_value());
  EXPECT_EQ(*group.firstChild(), rect);
  EXPECT_FALSE(rect.hasAttribute("fill"));
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::AttributeRemoved));
}

TEST_F(XMLDocumentTests, ApplySourceEditElementSubtreeClonesCDataAndElementChildren) {
  XMLDocument doc = ParseDocument(R"(<svg><g><old/></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  const std::size_t editStart = doc.source().find("<old");
  const std::size_t editEnd = doc.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = "<![CDATA[raw]]><child/>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));

  XMLNode child = group.firstChild().value();
  EXPECT_EQ(child.type(), XMLNode::Type::CData);
  EXPECT_THAT(child.value(), Optional(Eq("raw")));
  child = child.nextSibling().value();
  EXPECT_EQ(child.tagName(), XMLQualifiedNameRef("child"));
  EXPECT_FALSE(child.nextSibling().has_value());
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::NodeInserted));
}

TEST_F(XMLDocumentTests, ApplySourceEditElementSubtreeReusesOnlyOneDuplicateId) {
  XMLDocument doc = ParseDocument(R"(<svg><g><rect id="keep"/><circle id="drop"/></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode originalRect = group.firstChild().value();
  const std::size_t editStart = doc.source().find("<rect");
  const std::size_t editEnd = doc.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"(<rect id="keep" data-order="first"/><rect id="keep" data-order="second"/>)",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_TRUE(group.firstChild().has_value());
  EXPECT_EQ(*group.firstChild(), originalRect);
  EXPECT_THAT(originalRect.getAttribute("data-order"), Optional(Eq("first")));
  ASSERT_TRUE(originalRect.nextSibling().has_value());
  XMLNode clonedRect = originalRect.nextSibling().value();
  EXPECT_NE(clonedRect, originalRect);
  EXPECT_THAT(clonedRect.getAttribute("data-order"), Optional(Eq("second")));
}

TEST_F(XMLDocumentTests, ApplySourceEditWholeSelfClosingElementUsesParentSubtreeScope) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  std::optional<SourceRange> rectLocation = rect.getNodeLocation();
  ASSERT_TRUE(rectLocation.has_value());

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = *rectLocation,
      .replacement = "<circle/>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><circle/></svg>)");
  EXPECT_EQ(doc.root().firstChild()->firstChild()->tagName(), XMLQualifiedNameRef("circle"));
}

TEST_F(XMLDocumentTests, ApplySourceEditAtDocumentEndUsesDocumentFallback) {
  XMLDocument doc = ParseDocument(R"(<svg/>)");

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(doc.source().size()),
                           FileOffset::Offset(doc.source().size())},
      .replacement = "\n<!-- trailing -->",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::Document);
  EXPECT_THAT(result, DiagnosticReasonContains("Only attribute-value"));
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr("trailing"));
}

TEST_F(XMLDocumentTests, ApplySourceEditProcessingInstructionUpdatesRawText) {
  ParseResult<XMLDocument> maybeDocument =
      XMLParser::Parse(R"(<svg><?target old?></svg>)", XMLParser::Options::ParseAll());
  ASSERT_THAT(maybeDocument, NoParseError());
  XMLDocument doc = std::move(maybeDocument.result());
  XMLNode instruction = doc.root().firstChild()->firstChild().value();
  ASSERT_EQ(instruction.type(), XMLNode::Type::ProcessingInstruction);
  const std::size_t valueOffset = doc.source().find("old");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "new-value",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(instruction.value(), Optional(Eq("new-value")));
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::NodeValueChanged));
}

TEST_F(XMLDocumentTests, ApplySourceEditProcessingInstructionTargetRenameReportsDiagnostic) {
  ParseResult<XMLDocument> maybeDocument =
      XMLParser::Parse(R"(<svg><?target old?></svg>)", XMLParser::Options::ParseAll());
  ASSERT_THAT(maybeDocument, NoParseError());
  XMLDocument doc = std::move(maybeDocument.result());
  XMLNode instruction = doc.root().firstChild()->firstChild().value();
  ASSERT_EQ(instruction.type(), XMLNode::Type::ProcessingInstruction);
  const std::size_t targetOffset = doc.source().find("target");
  const std::size_t valueOffset = doc.source().find("old");
  ASSERT_NE(targetOffset, std::string_view::npos);
  ASSERT_NE(valueOffset, std::string_view::npos);
  instruction.setValueLocation(
      SourceRange{FileOffset::Offset(targetOffset), FileOffset::Offset(valueOffset + 3)});

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(targetOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "renamed old",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result, DiagnosticReasonContains("target rename"));
  EXPECT_EQ(instruction.tagName(), XMLQualifiedNameRef("target"));
}

TEST_F(XMLDocumentTests, ApplySourceEditMalformedCDataReportsScopedDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><![CDATA[hello]]></svg>)");
  XMLNode cdata = doc.root().firstChild()->firstChild().value();
  ASSERT_EQ(cdata.type(), XMLNode::Type::CData);
  const std::size_t valueOffset = doc.source().find("hello");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 5)},
      .replacement = "bad]]>tail",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(cdata.value(), Optional(Eq("hello")));
}

TEST_F(XMLDocumentTests, ApplySourceEditRawTextWithInvalidatedNodeRangeReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><![CDATA[hello]]></svg>)");
  XMLNode cdata = doc.root().firstChild()->firstChild().value();
  ASSERT_EQ(cdata.type(), XMLNode::Type::CData);
  std::optional<SourceRange> nodeLocation = cdata.getNodeLocation();
  ASSERT_TRUE(nodeLocation.has_value());
  cdata.setValueLocation(*nodeLocation);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = *nodeLocation,
      .replacement = "<![CDATA[world]]>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result, DiagnosticReasonContains("node source range unavailable"));
  EXPECT_THAT(cdata.value(), Optional(Eq("hello")));
}

TEST_F(XMLDocumentTests, ApplySourceEditElementSubtreeMalformedReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><g><rect/></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  const std::size_t editStart = doc.source().find("<rect");
  const std::size_t editEnd = doc.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = "<broken>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  ASSERT_TRUE(result.diagnostic.has_value());
  ASSERT_TRUE(group.firstChild().has_value());
  EXPECT_EQ(group.firstChild()->tagName(), XMLQualifiedNameRef("rect"));
  EXPECT_THAT(MutationKinds(result),
              testing::ElementsAre(XMLMutation::Kind::SourceDiagnosticChanged));
}

TEST_F(XMLDocumentTests, ApplySourceEditElementSubtreeRenamedSourceReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><g><rect/></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  const std::size_t openingTagOffset = doc.source().find("<g");
  const std::size_t closingTagOffset = doc.source().find("</g>");
  ASSERT_NE(openingTagOffset, std::string_view::npos);
  ASSERT_NE(closingTagOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()->replace(openingTagOffset + 1, 1, "h").has_value());
  ASSERT_TRUE(doc.sourceStore()->replace(closingTagOffset + 2, 1, "h").has_value());
  const std::size_t editStart = doc.source().find("<rect");
  ASSERT_NE(editStart, std::string_view::npos);
  const std::size_t editEnd = editStart + std::string_view("<rect/>").size();

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = "<circle/>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result, DiagnosticReasonContains("renamed the target element"));
  EXPECT_EQ(group.tagName(), XMLQualifiedNameRef("g"));
  ASSERT_TRUE(group.firstChild().has_value());
  EXPECT_EQ(group.firstChild()->tagName(), XMLQualifiedNameRef("rect"));
}

TEST_F(XMLDocumentTests, ApplySourceEditSuccessClearsPreviousScopedDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  const std::size_t valueOffset = doc.source().find("red");
  ASSERT_NE(valueOffset, std::string_view::npos);

  ApplySourceEditResult malformed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(valueOffset), FileOffset::Offset(valueOffset + 3)},
      .replacement = "bad\"",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(malformed.applied);
  ASSERT_TRUE(malformed.diagnostic.has_value());

  const std::size_t updatedValueOffset = doc.source().find("bad");
  ASSERT_NE(updatedValueOffset, std::string_view::npos);
  ApplySourceEditResult fixed = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(updatedValueOffset),
                           FileOffset::Offset(updatedValueOffset + 4)},
      .replacement = "blue",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(fixed.applied);
  EXPECT_EQ(fixed.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(fixed.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(MutationKinds(fixed),
              testing::ElementsAre(XMLMutation::Kind::AttributeSet,
                                   XMLMutation::Kind::SourceDiagnosticChanged));
}

//
// setAttribute - DOM-side structured edit.
//

TEST_F(XMLDocumentTests, SetAttributeUpdatesExistingValue) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="blue"/></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeFallsBackToOpeningTagScanWhenCachedRangeIsMissing) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill = 'red' /></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_EQ(doc.source(), R"(<svg><rect fill = 'blue' /></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeFallsBackWhenCachedValueRangeIsMissing) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  std::optional<XMLAttributeSourceLocation> sourceLocation =
      rect.getAttributeSourceLocation("fill");
  ASSERT_TRUE(sourceLocation.has_value());
  rect.setAttributeSourceLocation("fill", sourceLocation->fullRange,
                                  SourceRange{FileOffset::EndOfString(), FileOffset::EndOfString()},
                                  sourceLocation->quote);

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="blue"/></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributePreservesSingleQuoteStyleAndEscapesValue) {
  XMLDocument doc = ParseDocument(R"(<svg><rect label='old'/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setAttribute(rect, "label", "Tom's <rect>");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(rect.getAttribute("label"), Optional(Eq("Tom's <rect>")));
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr("Tom&apos;s &lt;rect&gt;"));
}

TEST_F(XMLDocumentTests, SetAttributeRejectsInvalidXmlAttributeValue) {
  XMLDocument doc = ParseDocument(R"(<svg><rect label="old"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::string invalidValue("bad\001value", 9);

  ApplySourceEditResult result = doc.setAttribute(rect, "label", invalidValue);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("cannot be represented"));
  EXPECT_THAT(rect.getAttribute("label"), Optional(Eq("old")));
}

TEST_F(XMLDocumentTests, SetAttributeRejectsInvalidXmlAttributeValueForNewAttribute) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::string invalidValue("bad\001value", 9);

  ApplySourceEditResult result = doc.setAttribute(rect, "label", invalidValue);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("cannot be represented"));
  EXPECT_FALSE(rect.hasAttribute("label"));
}

TEST_F(XMLDocumentTests, SetAttributeInsertsNewAttribute) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "green");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("green")));
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr(R"(fill="green")"));
}

TEST_F(XMLDocumentTests, SetAttributeInsertsQualifiedNameWithPrefix) {
  XMLDocument doc = ParseDocument(R"(<svg><use/></svg>)");
  XMLNode use = doc.root().firstChild()->firstChild().value();
  const XMLQualifiedName hrefName(RcString("xlink"), RcString("href"));

  ApplySourceEditResult result = doc.setAttribute(use, hrefName, "#symbol");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(use.getAttribute(hrefName), Optional(Eq("#symbol")));
  EXPECT_EQ(doc.source(), R"(<svg><use xlink:href="#symbol"/></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeInsertsOnNonSelfClosingOpeningTag) {
  XMLDocument doc = ParseDocument(R"(<svg><rect></rect></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "green");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="green"></rect></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeInsertsWithoutDoubleSpaceBeforeSelfCloseSlash) {
  XMLDocument doc = ParseDocument(R"(<svg><rect /></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "green");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="green"/></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeReusesExistingWhitespaceBeforeTagClose) {
  XMLDocument doc = ParseDocument(R"(<svg><rect ></rect></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "green");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="green"></rect></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeWithStaleOpeningTagStartFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t tagNameOffset = doc.source().find("rect");
  ASSERT_NE(tagNameOffset, std::string_view::npos);
  rect.setSourceStartOffset(FileOffset::Offset(tagNameOffset));

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("opening tag source range"));
}

TEST_F(XMLDocumentTests, SetAttributeOnNodeFromOtherDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLDocument other;
  XMLNode foreign = XMLNode::CreateElementNode(other, "rect");

  ApplySourceEditResult result = doc.setAttribute(foreign, "fill", "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("another document"));
}

TEST_F(XMLDocumentTests, SetAttributeWithoutSourceStoreFails) {
  XMLDocument doc;
  XMLNode element = XMLNode::CreateElementNode(doc, "rect");
  doc.root().appendChild(element);

  ApplySourceEditResult result = doc.setAttribute(element, "fill", "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without source text"));
}

TEST_F(XMLDocumentTests, SetAttributeOnNonElementNodeFails) {
  XMLDocument doc = ParseDocument(R"(<svg>text</svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode text = svg.firstChild().value();
  ASSERT_EQ(text.type(), XMLNode::Type::Data);

  ApplySourceEditResult result = doc.setAttribute(text, "fill", "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("does not support attributes"));
}

TEST_F(XMLDocumentTests, SetAttributeUpdatesXmlDeclarationAttribute) {
  XMLDocument doc = ParseDocument(R"(<?xml version="1.0"?><svg/>)");
  XMLNode declaration = doc.root().firstChild().value();
  ASSERT_EQ(declaration.type(), XMLNode::Type::XMLDeclaration);

  ApplySourceEditResult result = doc.setAttribute(declaration, "version", "1.1");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::AttributeValue);
  EXPECT_THAT(declaration.getAttribute("version"), Optional(Eq("1.1")));
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr(R"(version="1.1")"));
}

TEST_F(XMLDocumentTests, SetAttributeInsertsXmlDeclarationAttribute) {
  XMLDocument doc = ParseDocument(R"(<?xml version="1.0"?><svg/>)");
  XMLNode declaration = doc.root().firstChild().value();
  ASSERT_EQ(declaration.type(), XMLNode::Type::XMLDeclaration);

  ApplySourceEditResult result = doc.setAttribute(declaration, "encoding", "UTF-8");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(declaration.getAttribute("encoding"), Optional(Eq("UTF-8")));
  EXPECT_EQ(doc.source(), R"(<?xml version="1.0" encoding="UTF-8"?><svg/>)");
}

TEST_F(XMLDocumentTests, SetAttributeInsertsDomOnlyAttributeIntoSource) {
  XMLDocument doc = ParseDocument(R"(<svg><rect x="1"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.setAttribute("fill", "red");

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_THAT(result, WasApplied());
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result.sourceDeltas, testing::SizeIs(1));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_EQ(doc.source(), R"(<svg><rect x="1" fill="blue"/></svg>)");

  EXPECT_THAT(doc.setAttribute(rect, "fill", "lime"), WasApplied());
  EXPECT_EQ(doc.source(), R"(<svg><rect x="1" fill="lime"/></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeMissingFromDomReplacesSourceValue) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" x="1"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.removeAttribute("fill");

  EXPECT_THAT(doc.setAttribute(rect, "fill", "blue"), WasApplied());

  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("blue")));
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="blue" x="1"/></svg>)");
}

// The source of `fill` may be in the malformed text, so an insertion could duplicate it.
TEST_F(XMLDocumentTests, DomOnlyAttributeWithMalformedOpeningTagIsRefused) {
  for (const std::string_view tag :
       {R"(<rect x= fill="red"/>)", R"(<rect x="1/>)", R"(<rect x="1" fill/>)"}) {
    SCOPED_TRACE(tag);
    XMLDocument doc = ParseDocument(R"(<svg><rect x="1"/></svg>)");
    XMLNode rect = doc.root().firstChild()->firstChild().value();
    rect.setAttribute("fill", "red");
    // The final `>` is kept, so the recorded end of the tag stays after it.
    ASSERT_THAT(doc.sourceStore()->replace(6, std::string_view(R"(rect x="1"/)").size(),
                                           tag.substr(1, tag.size() - 2)),
                testing::Ne(std::nullopt));
    ASSERT_THAT(doc.source(), testing::HasSubstr(tag));
    const std::string source(doc.source());

    EXPECT_THAT(doc.setAttribute(rect, "fill", "blue"),
                DiagnosticReasonContains("without a source range"));
    EXPECT_THAT(doc.removeAttribute(rect, "fill"),
                DiagnosticReasonContains("without a source range"));
    EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
    EXPECT_EQ(doc.source(), source);
  }
}

TEST_F(XMLDocumentTests, DomOnlyAttributeNamesIncludeTheNamespacePrefix) {
  XMLDocument doc = ParseDocument(R"(<svg><use href="#a"/></svg>)");
  XMLNode use = doc.root().firstChild()->firstChild().value();
  const XMLQualifiedNameRef xlinkHref("xlink", "href");
  use.setAttribute(xlinkHref, "#b");

  EXPECT_THAT(doc.setAttribute(use, xlinkHref, "#c"), WasApplied());
  EXPECT_EQ(doc.source(), R"(<svg><use href="#a" xlink:href="#c"/></svg>)");
  EXPECT_THAT(use.getAttribute("href"), Optional(Eq("#a")));
}

TEST_F(XMLDocumentTests, SetAttributeExistingAttributeWithMalformedFallbackRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");
  const std::size_t fillOffset = doc.source().find("fill");
  ASSERT_NE(fillOffset, std::string_view::npos);
  ASSERT_TRUE(doc.sourceStore()
                  ->replace(fillOffset, std::string_view(R"(fill="red")").size(), "fill=")
                  .has_value());

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without a source range"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
}

TEST_F(XMLDocumentTests, SetAttributeAfterSetSourceCannotUseOldAttributeRange) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  constexpr std::string_view kReplacement = R"(<svg><rect fill="tan"/></svg>)";
  doc.setSource(std::string(kReplacement));

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without a source range"));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_EQ(doc.source(), kReplacement);
}

TEST_F(XMLDocumentTests, SetNewAttributeAfterFailedParseKeepsNeighbor) {
  constexpr std::string_view kRect = R"(<rect fill="red"/>)";
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/><circle r="1"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t start = doc.source().find(kRect);
  const ApplySourceEditResult broken = doc.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + kRect.size())},
      .replacement = R"(<rect fill="blue">)",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_THAT(broken.sourceDeltas, testing::SizeIs(1));
  ASSERT_TRUE(doc.sourceDiagnostic().has_value());

  EXPECT_FALSE(doc.setAttribute(rect, "stroke", "lime").applied);
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr(R"(<circle r="1"/>)"));
}

TEST_F(XMLDocumentTests, SetSharedAttributeAfterFailedParseKeepsNeighbor) {
  constexpr std::string_view kRect = R"(<rect fill="red"/>)";
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/><circle fill="tan"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t start = doc.source().find(kRect);
  const ApplySourceEditResult broken = doc.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + kRect.size())},
      .replacement = R"(<rect fill="blue">)",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_THAT(broken.sourceDeltas, testing::SizeIs(1));
  ASSERT_TRUE(doc.sourceDiagnostic().has_value());

  EXPECT_FALSE(doc.setAttribute(rect, "fill", "lime").applied);
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr(R"(<circle fill="tan"/>)"));
}

TEST_F(XMLDocumentTests, RemoveSharedAttributeAfterFailedParseKeepsNeighbor) {
  constexpr std::string_view kRect = R"(<rect fill="red"/>)";
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/><circle fill="tan"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t start = doc.source().find(kRect);
  const ApplySourceEditResult broken = doc.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + kRect.size())},
      .replacement = R"(<rect fill="blue">)",
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_THAT(broken.sourceDeltas, testing::SizeIs(1));
  ASSERT_TRUE(doc.sourceDiagnostic().has_value());

  EXPECT_FALSE(doc.removeAttribute(rect, "fill").applied);
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr(R"(<circle fill="tan"/>)"));
}

TEST_F(XMLDocumentTests, SetNewAttributeOnExpandedParentKeepsNeighbor) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/><g/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = svg.firstChild().value();
  XMLNode group = rect.nextSibling().value();
  ASSERT_TRUE(doc.insertNode(svg, XMLNode::CreateElementNode(doc, "rect"), rect).applied);
  ASSERT_TRUE(doc.insertNode(group, XMLNode::CreateElementNode(doc, "a")).applied);

  EXPECT_TRUE(doc.setAttribute(group, "id", "target").applied);
  EXPECT_EQ(doc.source(), R"(<svg><rect/><rect/><g id="target"><a/></g></svg>)");
}

/// Replaces the first `rect` of a document with text that does not parse, which leaves the node in
/// the tree without a tag of its own in the source.
XMLNode BreakFirstRect(XMLDocument& doc, std::string_view rectSource) {
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t start = doc.source().find(rectSource);
  const ApplySourceEditResult broken = doc.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + rectSource.size())},
      .replacement = "<rect>",
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_THAT(broken.diagnostic, testing::Ne(std::nullopt));
  return rect;
}

TEST_F(XMLDocumentTests, AttributeEditsAfterFailedParseKeepIdenticalNeighbor) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/><rect fill="tan"/></svg>)");
  XMLNode rect = BreakFirstRect(doc, R"(<rect fill="red"/>)");
  const std::string source(doc.source());

  EXPECT_THAT(doc.setAttribute(rect, "fill", "lime"),
              DiagnosticReasonContains("without a source range"));
  EXPECT_THAT(doc.removeAttribute(rect, "fill"),
              DiagnosticReasonContains("without a source range"));
  EXPECT_THAT(doc.setAttribute(rect, "stroke", "lime"),
              DiagnosticReasonContains("opening tag source range"));

  EXPECT_EQ(doc.source(), source);
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_THAT(rect.getAttribute("stroke"), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeEditsAfterLaterEditsKeepIdenticalNeighbor) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/><rect fill="tan"/></svg>)");
  XMLNode rect = BreakFirstRect(doc, R"(<rect fill="red"/>)");
  XMLNode neighbor = rect.nextSibling().value();
  ASSERT_TRUE(doc.setAttribute(neighbor, "fill", "a longer value").applied);
  ASSERT_TRUE(doc.setAttribute(neighbor, "stroke", "blue").applied);
  const std::string source(doc.source());

  EXPECT_FALSE(doc.setAttribute(rect, "fill", "lime").applied);
  EXPECT_FALSE(doc.removeAttribute(rect, "fill").applied);
  EXPECT_FALSE(doc.setAttribute(rect, "stroke", "lime").applied);
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, AttributeEditsOnExpandedParentKeepIdenticalNeighbor) {
  XMLDocument doc = ParseDocument(R"(<svg><g id="x"/><g id="y"/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode first = svg.firstChild().value();
  XMLNode second = first.nextSibling().value();
  ASSERT_TRUE(doc.insertNode(svg, XMLNode::CreateElementNode(doc, "rect"), first).applied);
  ASSERT_TRUE(doc.insertNode(second, XMLNode::CreateElementNode(doc, "a")).applied);

  EXPECT_TRUE(doc.setAttribute(second, "id", "z").applied);
  EXPECT_EQ(doc.source(), R"(<svg><rect/><g id="x"/><g id="z"><a/></g></svg>)");
  second.clearAttributeSourceLocation("id");
  EXPECT_TRUE(doc.removeAttribute(second, "id").applied);
  EXPECT_EQ(doc.source(), R"(<svg><rect/><g id="x"/><g><a/></g></svg>)");
}

/// Replaces \p length bytes at \p start in the source of a document.
ApplySourceEditResult ReplaceRange(XMLDocument& doc, std::size_t start, std::size_t length,
                                   std::string_view replacement) {
  return doc.applySourceEdit(XMLEditIntent{
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + length)},
      .replacement = std::string(replacement),
      .sourceVersion = doc.sourceVersion(),
  });
}

/// Replaces the only occurrence of \p text in the source of a document.
ApplySourceEditResult ReplaceText(XMLDocument& doc, std::string_view text,
                                  std::string_view replacement) {
  const std::size_t start = doc.source().find(text);
  EXPECT_NE(start, std::string_view::npos);
  return ReplaceRange(doc, start, text.size(), replacement);
}

/// Expects that `x`, `y` and a new attribute cannot be edited on the first `rect`.
void ExpectAttributeEditsRefused(XMLDocument& doc) {
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::string source(doc.source());
  EXPECT_FALSE(doc.setAttribute(rect, "y", "9").applied);
  EXPECT_FALSE(doc.removeAttribute(rect, "y").applied);
  EXPECT_FALSE(doc.setAttribute(rect, "z", "9").applied);
  EXPECT_EQ(doc.source(), source);
  EXPECT_THAT(rect.getAttribute("y"), Optional(Eq("2")));
  EXPECT_THAT(rect.getAttribute("z"), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, AttributeEditsAfterValueEditSplitsTagFail) {
  XMLDocument doc = ParseDocument(R"(<svg><rect x="1" y="2"/></svg>)");
  EXPECT_THAT(ReplaceText(doc, "1", R"(1"/><rect x="3)"),
              DiagnosticReasonContains("ended the opening tag"));
  ASSERT_EQ(doc.source(), R"(<svg><rect x="1"/><rect x="3" y="2"/></svg>)");

  ExpectAttributeEditsRefused(doc);
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  EXPECT_FALSE(doc.setAttribute(rect, "x", "9").applied);
  EXPECT_FALSE(doc.removeAttribute(rect, "x").applied);
  EXPECT_EQ(doc.source(), R"(<svg><rect x="1"/><rect x="3" y="2"/></svg>)");
}

TEST_F(XMLDocumentTests, AttributeEditsAfterOpeningTagEditSplitsTagFail) {
  XMLDocument doc = ParseDocument(R"(<svg><rect x="1" y="2"/></svg>)");
  EXPECT_THAT(ReplaceText(doc, R"(" )", R"(" bad/><rect )").diagnostic, testing::Ne(std::nullopt));
  ASSERT_EQ(doc.source(), R"(<svg><rect x="1" bad/><rect y="2"/></svg>)");

  ExpectAttributeEditsRefused(doc);
}

TEST_F(XMLDocumentTests, SetAttributeAfterMalformedTagEndEdit) {
  XMLDocument doc = ParseDocument(R"(<svg><rect x="1"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  EXPECT_THAT(ReplaceText(doc, "/>", " foo/>").diagnostic, testing::Ne(std::nullopt));

  EXPECT_TRUE(doc.setAttribute(rect, "x", "2").applied);
  EXPECT_EQ(doc.source(), R"(<svg><rect x="2" foo/></svg>)");
}

TEST_F(XMLDocumentTests, SetNewAttributeAfterEditsMoveTheTag) {
  XMLDocument doc = ParseDocument(R"(<svg><a/><b/><g id="g"><c/></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode first = svg.firstChild().value();
  XMLNode group = svg.lastChild().value();
  ASSERT_TRUE(doc.removeNodes(std::vector{first, first.nextSibling().value()}).applied);
  EXPECT_TRUE(doc.setAttribute(group, "x", "1").applied);
  EXPECT_THAT(ReplaceText(doc, "<c/>", "<d/><e/>").diagnostic, Eq(std::nullopt));
  EXPECT_TRUE(doc.setAttribute(group, "y", "2").applied);
  EXPECT_THAT(ReplaceText(doc, R"("2"><d)", R"("2" z="3"><d)").diagnostic, Eq(std::nullopt));
  EXPECT_TRUE(doc.setAttribute(group, "w", "4").applied);

  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr(R"( w="4"><d/><e/></g></svg>)"));
}

TEST_F(XMLDocumentTests, AttributeEditsAfterExtraTagEndIsRemovedSucceed) {
  for (std::string_view content : {"/>", "><a/></r>", "></r>", ">text</r>"}) {
    SCOPED_TRACE(content);
    const std::string source = "<svg><r x=\"1\" y=\"2\"" + std::string(content) + "</svg>";
    XMLDocument doc = ParseDocument(source);
    XMLNode element = doc.root().firstChild()->firstChild().value();
    const std::size_t offset = source.find(" y");
    (void)ReplaceRange(doc, offset, 0, ">");
    EXPECT_THAT(ReplaceRange(doc, offset, 1, "").diagnostic, Eq(std::nullopt));
    ASSERT_EQ(doc.source(), source);

    EXPECT_THAT(element.getAttribute("y"), Optional(Eq("2")));
    EXPECT_TRUE(doc.setAttribute(element, "y", "3").applied);
    EXPECT_EQ(doc.source(), "<svg><r x=\"1\" y=\"3\"" + std::string(content) + "</svg>");
  }
}

TEST_F(XMLDocumentTests, AttributeEditsAfterTagEndIsRetypedSucceed) {
  XMLDocument doc = ParseDocument(R"(<svg><r x="1" y="2">text</r></svg>)");
  const std::string source(doc.source());
  XMLNode element = doc.root().firstChild()->firstChild().value();
  const std::size_t tagEnd = source.find(">text");
  (void)ReplaceRange(doc, tagEnd, 1, "");
  (void)ReplaceRange(doc, tagEnd, 0, ">");
  const std::size_t offset = source.find(" y");
  (void)ReplaceRange(doc, offset, 0, ">");
  EXPECT_THAT(ReplaceRange(doc, offset, 1, "").diagnostic, Eq(std::nullopt));
  ASSERT_EQ(doc.source(), source);

  EXPECT_TRUE(doc.setAttribute(element, "y", "3").applied);
  EXPECT_EQ(doc.source(), R"(<svg><r x="1" y="3">text</r></svg>)");
}

TEST_F(XMLDocumentTests, ContentAddedWithTheEndOfTheTagReachesTheElement) {
  /// All views refer to string literals.
  struct Case {
    std::string_view source;
    std::string_view from;
    std::string_view to;
  };
  for (const Case& test : {
           Case{"<svg><g/></svg>", "/>", "><rect/></g>"},
           Case{"<svg><g a='1'/><b/></svg>", "/>", " c='2'><rect/>text</g>"},
           Case{"<svg><g a='1'/><b/></svg>", "/>", "/><rect/>"},
           Case{"<svg><g><a/></g></svg>", "><a", "><rect/><a"},
           Case{"<svg><g>text</g></svg>", ">text", "><rect/>text"},
           Case{"<svg><g>text</g></svg>", ">text", ">more text"},
           Case{"<svg><a/></svg>", ">", "><rect/>"},
           Case{"<svg/>", "/>", "><rect/></svg>"},
           Case{"<svg><g/></svg>", "/>", "><rect/>"},
           Case{"<svg><g x='1'/></svg>", " x='1'/>", "/> "},
           Case{"<svg><g/></svg>", "/>", "/>text"},
       }) {
    for (const bool onlyDifference : {false, true}) {
      SCOPED_TRACE(testing::Message() << test.to << " " << onlyDifference);
      XMLDocument doc = ParseDocument(test.source, XMLParser::Options::ParseAll());
      std::string_view from = test.from;
      std::string_view to = test.to;
      while (onlyDifference && from.size() > 1 && from.back() == to.back()) {
        from.remove_suffix(1);
        to.remove_suffix(1);
      }
      const std::size_t offset = test.source.find(test.from);
      ReplaceAndCompare(doc, offset, offset + from.size(), to);
    }
  }
}

TEST_F(XMLDocumentTests, ContentAddedWithTheEndOfTheTagCanBeEdited) {
  XMLDocument doc = ParseDocument("<svg><g a='1'/></svg>", XMLParser::Options::ParseAll());
  XMLNode group = doc.root().firstChild()->firstChild().value();
  ReplaceAndCompare(doc, 13, 15, "><rect/></g>");
  ASSERT_THAT(group.firstChild(), testing::Ne(std::nullopt));
  EXPECT_THAT(group.firstChild()->parentElement(), Optional(Eq(group)));

  EXPECT_THAT(doc.setAttribute(group, "a", "2").applied, testing::IsTrue());
  ReplaceAndCompare(doc, 14, 14, "text");
  ReplaceAndCompare(doc, doc.source().find("</g>"), doc.source().find("</g>"), "<b/>");
}

TEST_F(XMLDocumentTests, ContentAddedWithTheEndOfTheTagCanBeCompletedLater) {
  XMLDocument doc = ParseDocument("<svg><g/></svg>", XMLParser::Options::ParseAll());
  ReplaceAndCompare(doc, 7, 9, "><rect/>");
  ReplaceAndCompare(doc, 15, 15, "</g>");
}

TEST_F(XMLDocumentTests, ContentAddedWithTheEndOfTheTagKeepsTheLimits) {
  XMLDocument doc = ParseDocument("<svg><g/></svg>");
  doc.setSourceEditTreeLimits(1000, 2);
  const ApplySourceEditResult edit = ReplaceSource(doc, 7, 9, "><a><b/></a></g>");
  EXPECT_THAT(edit.applied, testing::IsFalse());
  EXPECT_THAT(edit.diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(doc.source(), Eq("<svg><g/></svg>"));
}

TEST_F(XMLDocumentTests, ContentAddedWithTheEndOfTheTagKeepsTheAttributeLimit) {
  /// All views refer to string literals.
  struct Case {
    std::string_view source;
    std::string_view from;
    std::string_view to;
    std::size_t limit;
    bool applied;
  };
  for (const Case& test : {
           Case{"<svg a='1' b='2'><g/></svg>", "/>", " c='1' d='2'><r e='1' f='2'/></g>", 5, false},
           Case{"<svg a='1' b='2'><g/></svg>", "/>", " c='1' d='2'><r e='1' f='2'/></g>", 6, true},
           Case{"<svg><g a='1' b='2'/></svg>", " a='1' b='2'/>", "><r x='1'/></g>", 2, true},
           Case{"<svg z='0'><g a='1'> b='2' c='3'></g></svg>", "'1'>", "'1'", 3, false},
           Case{"<svg z='0'><g a='1'> b='2' c='3'></g></svg>", "'1'>", "'1'", 4, true},
       }) {
    SCOPED_TRACE(testing::Message() << test.to << " " << test.limit);
    XMLParser::Options options = XMLParser::Options::ParseAll();
    options.maxTotalAttributes = test.limit;
    XMLDocument doc = ParseDocument(test.source, options);
    const std::size_t offset = test.source.find(test.from);
    const ApplySourceEditResult edit =
        ReplaceSource(doc, offset, offset + test.from.size(), test.to);
    EXPECT_THAT(edit.applied, Eq(test.applied));
    EXPECT_THAT(edit.diagnostic.has_value(), Eq(!test.applied));
  }
}

TEST_F(XMLDocumentTests, ContentEditCountsAttributesThatOnlyTheTreeHas) {
  for (const std::size_t limit : {2u, 3u}) {
    SCOPED_TRACE(limit);
    XMLParser::Options options = XMLParser::Options::ParseAll();
    options.maxTotalAttributes = limit;
    XMLDocument doc = ParseDocument("<svg><g><a/></g></svg>", options);
    doc.root().firstChild()->firstChild()->setAttribute("x", "1");

    const ApplySourceEditResult edit = ReplaceSource(doc, 8, 12, "<b/><c y='1' z='1'/>");

    EXPECT_THAT(edit.scope, Eq(ReparseScope::ElementSubtree));
    EXPECT_THAT(edit.applied, Eq(limit == 3));
    EXPECT_THAT(edit.diagnostic.has_value(), Eq(limit == 2));
  }
}

TEST_F(XMLDocumentTests, ContentIsReadWhenTheTagInFrontOfItIsRepaired) {
  XMLDocument doc = ParseDocument("<svg><g/></svg>", XMLParser::Options::ParseAll());
  EXPECT_THAT(ReplaceSource(doc, 7, 9, " a><rect/></g>").diagnostic, testing::Ne(std::nullopt));
  ReplaceAndCompare(doc, 9, 9, "='1'");
}

TEST_F(XMLDocumentTests, ElementRenamedWhileItGetsContentKeepsItsChildren) {
  XMLDocument doc =
      ParseDocument("<svg><g><c id='c'/></g><b/></svg>", XMLParser::Options::ParseAll());
  const XMLNode child = doc.root().firstChild()->firstChild()->firstChild().value();
  EXPECT_THAT(ReplaceSource(doc, 21, 22, "a").diagnostic, testing::Ne(std::nullopt));
  ReplaceAndCompare(doc, 6, 8, "a>text");
  EXPECT_THAT(child.parentElement(), Optional(Eq(doc.root().firstChild()->firstChild())));
}

TEST_F(XMLDocumentTests, SelfClosingElementCanBeRenamedAndGetContent) {
  XMLDocument doc = ParseDocument("<svg><g/><b/></svg>", XMLParser::Options::ParseAll());
  ReplaceAndCompare(doc, 6, 9, "a><rect/></a>");
}

TEST_F(XMLDocumentTests, AttributeEditsAfterQuoteIsRestoredSucceed) {
  struct Case {
    std::string_view source;
    std::string_view beforeQuote;
    std::string_view expected;
  };
  for (const Case& test : {
           Case{R"(<svg><r b="1" a="x>y"/></svg>)", R"(b="1)", R"(<svg><r b="1" a="z"/></svg>)"},
           Case{R"(<svg><r a="x>"/></svg>)", "x>", R"(<svg><r a="z"/></svg>)"},
       }) {
    SCOPED_TRACE(test.source);
    XMLDocument doc = ParseDocument(test.source);
    XMLNode element = doc.root().firstChild()->firstChild().value();
    const std::size_t offset = test.source.find(test.beforeQuote) + test.beforeQuote.size();
    (void)ReplaceRange(doc, offset, 1, "");
    EXPECT_THAT(ReplaceRange(doc, offset, 0, R"(")").diagnostic, Eq(std::nullopt));
    ASSERT_EQ(doc.source(), test.source);

    EXPECT_TRUE(doc.setAttribute(element, "a", "z").applied);
    EXPECT_EQ(doc.source(), test.expected);
  }
}

TEST_F(XMLDocumentTests, RemoveNodeAfterQuoteIsRepairedKeepsNeighbor) {
  XMLDocument doc = ParseDocument(R"(<svg><r a="1"/><r b="2>"/></svg>)");
  const std::string source(doc.source());
  XMLNode first = doc.root().firstChild()->firstChild().value();
  EXPECT_THAT(ReplaceText(doc, R"(1")", "1"),
              DiagnosticReasonContains("runs into the source after the tag"));
  EXPECT_THAT(ReplaceText(doc, R"("1)", R"("1")").diagnostic, Eq(std::nullopt));
  ASSERT_EQ(doc.source(), source);

  EXPECT_TRUE(doc.removeNode(first).applied);
  EXPECT_EQ(doc.source(), R"(<svg><r b="2>"/></svg>)");
}

TEST_F(XMLDocumentTests, SetNewAttributeOnSplitTagFails) {
  XMLDocument doc = ParseDocument(R"(<svg><circle/></svg>)");
  XMLNode circle = doc.root().firstChild()->firstChild().value();
  const std::size_t nameOffset = doc.source().find("circle");
  ASSERT_TRUE(doc.sourceStore()->replace(nameOffset, 0, "circle/><").has_value());

  EXPECT_THAT(doc.setAttribute(circle, "r", "1"),
              DiagnosticReasonContains("opening tag source range"));
  EXPECT_EQ(doc.source(), R"(<svg><circle/><circle/></svg>)");
}

TEST_F(XMLDocumentTests, SetNewAttributeInMalformedTagFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect a="1"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t valueOffset = doc.source().find(R"("1")");
  ASSERT_TRUE(doc.sourceStore()->replace(valueOffset, 3, R"( fill="red")").has_value());

  EXPECT_THAT(doc.setAttribute(rect, "fill", "blue"),
              DiagnosticReasonContains("opening tag source range"));
  EXPECT_EQ(doc.source(), R"(<svg><rect a= fill="red"/></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeWithRecordedRangeIgnoresOtherMalformedAttribute) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" a="1"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t valueOffset = doc.source().find(R"("1")");
  ASSERT_TRUE(doc.sourceStore()->replace(valueOffset, 3, "").has_value());

  EXPECT_TRUE(doc.setAttribute(rect, "fill", "blue").applied);
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="blue" a=/></svg>)");
}

TEST_F(XMLDocumentTests, SetNewAttributeAfterOpeningTagEnds) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/><circle/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t start = doc.source().find("<rect");
  const auto edit = [&doc](std::size_t offset, std::size_t length, std::string_view text) {
    return doc.applySourceEdit(XMLEditIntent{
        .range = {FileOffset::Offset(offset), FileOffset::Offset(offset + length)},
        .replacement = std::string(text),
        .sourceVersion = doc.sourceVersion(),
    });
  };
  ASSERT_THAT(edit(start + 5, 2, R"( a="1"/>)").diagnostic, Eq(std::nullopt));
  ASSERT_THAT(edit(start, 5, "<rect ").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(rect.sourceEndOffset(),
              Optional(testing::Field(&FileOffset::offset, doc.source().find("<circle"))));
  EXPECT_TRUE(doc.setAttribute(rect, "b", "2").applied);
  EXPECT_EQ(doc.source(), R"(<svg><rect  a="1" b="2"/><circle/></svg>)");
}

TEST_F(XMLDocumentTests, SetAttributeUpdatesInsertedXmlDeclarationAttribute) {
  XMLDocument doc = ParseDocument(R"(<?xml version="1.0"?><svg/>)");
  XMLNode declaration = doc.root().firstChild().value();
  ASSERT_TRUE(doc.setAttribute(declaration, "encoding", "UTF-8").applied);

  EXPECT_TRUE(doc.setAttribute(declaration, "encoding", "utf-8").applied);
  EXPECT_EQ(doc.source(), R"(<?xml version="1.0" encoding="utf-8"?><svg/>)");
}

TEST_F(XMLDocumentTests, SetSourceEndOffsetKeepsCurrentStart) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  ASSERT_TRUE(doc.sourceStore()->replace(5, 0, "  ").has_value());

  rect.setSourceEndOffset(FileOffset::Offset(14));
  EXPECT_THAT(rect.sourceStartOffset(),
              Optional(testing::Field(&FileOffset::offset, Optional(Eq(7u)))));

  ASSERT_TRUE(doc.sourceStore()->replace(5, 2, "").has_value());
  rect.setSourceStartOffset(FileOffset::Offset(5));
  EXPECT_THAT(rect.sourceEndOffset(),
              Optional(testing::Field(&FileOffset::offset, Optional(Eq(12u)))));
}

TEST_F(XMLDocumentTests, SetAttributeOnSourcelessNodeInSourceDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  svg.appendChild(rect);

  ApplySourceEditResult result = doc.setAttribute(rect, "fill", "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("opening tag source range"));
}

//
// removeAttribute.
//

TEST_F(XMLDocumentTests, RemoveAttributeRemovesFromSourceAndDom) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_FALSE(rect.hasAttribute("fill"));
  EXPECT_THAT(std::string(doc.source()), testing::Not(testing::HasSubstr("fill")));
}

TEST_F(XMLDocumentTests, RemoveAttributeFallsBackToOpeningTagScanWhenCachedRangeIsMissing) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill = 'red' stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.clearAttributeSourceLocation("fill");

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_FALSE(rect.hasAttribute("fill"));
  EXPECT_EQ(doc.source(), R"(<svg><rect stroke="blue"/></svg>)");
}

TEST_F(XMLDocumentTests, RemoveAttributeNotPresentIsNoOp) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  // No attribute to remove: not applied, but not an error either.
  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><rect/></svg>)");
}

TEST_F(XMLDocumentTests, RemoveAttributeOnNodeFromOtherDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLDocument other;
  XMLNode foreign = XMLNode::CreateElementNode(other, "rect");

  ApplySourceEditResult result = doc.removeAttribute(foreign, "fill");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("another document"));
}

TEST_F(XMLDocumentTests, RemoveAttributeWithoutSourceStoreFails) {
  XMLDocument doc;
  XMLNode element = XMLNode::CreateElementNode(doc, "rect");
  element.setAttribute("fill", "red");
  doc.root().appendChild(element);

  ApplySourceEditResult result = doc.removeAttribute(element, "fill");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without source text"));
}

TEST_F(XMLDocumentTests, RemoveDomOnlyAttributeLeavesSourceUnchanged) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.setAttribute("fill", "red");

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  EXPECT_THAT(result, WasApplied());
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(result.sourceDeltas, testing::IsEmpty());
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::AttributeRemoved));
  EXPECT_THAT(rect.getAttribute("fill"), Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><rect/></svg>)");
}

TEST_F(XMLDocumentTests, RemoveAttributeMissingFromDomRemovesItFromSource) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" x="1"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.removeAttribute("fill");

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  EXPECT_THAT(result, WasApplied());
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getAttribute("fill"), Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><rect x="1"/></svg>)");
}

TEST_F(XMLDocumentTests, RemoveAttributeFromXmlDeclaration) {
  XMLDocument doc = ParseDocument(R"(<?xml version="1.0" encoding="UTF-8"?><svg/>)");
  XMLNode declaration = doc.root().firstChild().value();
  ASSERT_EQ(declaration.type(), XMLNode::Type::XMLDeclaration);

  ApplySourceEditResult result = doc.removeAttribute(declaration, "encoding");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_FALSE(declaration.hasAttribute("encoding"));
  EXPECT_EQ(doc.source(), R"(<?xml version="1.0"?><svg/>)");
}

//
// insertNode.
//

TEST_F(XMLDocumentTests, InsertNodeAppendsSourcelessChild) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr("<rect"));
  ASSERT_TRUE(svg.firstChild().has_value());
  EXPECT_EQ(svg.firstChild()->tagName(), XMLQualifiedNameRef("rect"));
}

TEST_F(XMLDocumentTests, RevertNodeInsertionsRestoresIndentedSourceExactly) {
  constexpr std::string_view kSource = "<svg>\n  <rect/>\n  <circle/>\n</svg>";
  XMLDocument doc = ParseDocument(kSource);
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = ElementChild(svg, 0);
  XMLNode circle = ElementChild(svg, 1);
  XMLNode first = XMLNode::CreateElementNode(doc, "g");
  XMLNode second = XMLNode::CreateElementNode(doc, "path");
  // Compare byte offsets only: locations resolved after an edit carry no line information.
  const auto offsetsOf = [](const XMLNode& node) {
    const std::optional<SourceRange> location = node.getNodeLocation();
    return location.has_value()
               ? std::optional(std::pair(location->start.offset, location->end.offset))
               : std::nullopt;
  };
  const auto circleOffsetsBefore = offsetsOf(circle);
  ASSERT_THAT(circleOffsetsBefore, testing::Ne(std::nullopt));

  ApplySourceEditResult insertedFirst = doc.insertNode(svg, first, rect);
  ApplySourceEditResult insertedSecond = doc.insertNode(svg, second, circle);
  ASSERT_THAT(insertedFirst.sourceDeltas, testing::SizeIs(1));
  ASSERT_THAT(insertedSecond.sourceDeltas, testing::SizeIs(1));
  ASSERT_THAT(std::string(doc.source()),
              testing::Eq("<svg>\n  <g/>\n  <rect/>\n  <path/>\n  <circle/>\n</svg>"));

  const std::array insertions{
      XMLDocument::NodeInsertion{.node = first, .insertion = insertedFirst.sourceDeltas[0]},
      XMLDocument::NodeInsertion{.node = second, .insertion = insertedSecond.sourceDeltas[0]},
  };
  ApplySourceEditResult reverted = doc.revertNodeInsertions(insertions);

  EXPECT_THAT(reverted.applied, testing::Eq(true));
  EXPECT_THAT(reverted.diagnostic, testing::Eq(std::nullopt));
  EXPECT_THAT(std::string(doc.source()), testing::Eq(std::string(kSource)));
  EXPECT_THAT(first.parentElement(), testing::Eq(std::nullopt));
  EXPECT_THAT(second.parentElement(), testing::Eq(std::nullopt));
  EXPECT_THAT(ElementChild(svg, 0), testing::Eq(rect));
  EXPECT_THAT(ElementChild(svg, 1), testing::Eq(circle));
  EXPECT_THAT(offsetsOf(circle), testing::Eq(circleOffsetsBefore));
}

TEST_F(XMLDocumentTests, RevertNodeInsertionsRefusesInsertionThatIsNotTheLatestEdit) {
  XMLDocument doc = ParseDocument("<svg>\n  <rect/>\n</svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = ElementChild(svg, 0);
  XMLNode group = XMLNode::CreateElementNode(doc, "g");
  ApplySourceEditResult inserted = doc.insertNode(svg, group, rect);
  ASSERT_THAT(inserted.sourceDeltas, testing::SizeIs(1));
  ASSERT_THAT(doc.setAttribute(rect, "x", "1").applied, testing::Eq(true));
  const std::string sourceBefore(doc.source());

  const std::array insertions{
      XMLDocument::NodeInsertion{.node = group, .insertion = inserted.sourceDeltas[0]}};
  ApplySourceEditResult reverted = doc.revertNodeInsertions(insertions);

  EXPECT_THAT(reverted.applied, testing::Eq(false));
  EXPECT_THAT(reverted.diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(std::string(doc.source()), testing::Eq(sourceBefore));
  EXPECT_THAT(group.parentElement(), testing::Optional(testing::Eq(svg)));
}

TEST_F(XMLDocumentTests, RevertNodeInsertionsRefusesSelfClosingParentExpansion) {
  XMLDocument doc = ParseDocument("<svg><g/></svg>");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  ApplySourceEditResult inserted = doc.insertNode(group, rect);
  ASSERT_THAT(inserted.sourceDeltas, testing::SizeIs(1));
  const std::string sourceBefore(doc.source());

  const std::array insertions{
      XMLDocument::NodeInsertion{.node = rect, .insertion = inserted.sourceDeltas[0]}};
  ApplySourceEditResult reverted = doc.revertNodeInsertions(insertions);

  EXPECT_THAT(reverted.applied, testing::Eq(false));
  EXPECT_THAT(reverted.diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(std::string(doc.source()), testing::Eq(sourceBefore));
}

TEST_F(XMLDocumentTests, InsertNodeUsesClosingTagScanWhenCachedClosingTagRangeIsMissing) {
  XMLDocument doc = ParseDocument(R"(<svg><g></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode group = svg.firstChild().value();
  svg.clearClosingTagLocation();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  ASSERT_TRUE(group.nextSibling().has_value());
  EXPECT_EQ(*group.nextSibling(), rect);
  EXPECT_EQ(doc.source(), R"(<svg><g></g><rect/></svg>)");
}

TEST_F(XMLDocumentTests, InsertNodeUsesClosingTagScanWhenCachedClosingTagRangeIsStale) {
  XMLDocument doc = ParseDocument(R"(<svg><g></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode group = svg.firstChild().value();
  svg.setClosingTagLocation(SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)});
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  ASSERT_TRUE(group.nextSibling().has_value());
  EXPECT_EQ(*group.nextSibling(), rect);
  EXPECT_EQ(doc.source(), R"(<svg><g></g><rect/></svg>)");
}

TEST_F(XMLDocumentTests, InsertNodeExpandsSelfClosingParent) {
  XMLDocument doc = ParseDocument(R"(<svg><g /></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(group, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_EQ(group.firstChild(), rect);
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr("<g><rect"));
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr("</g>"));
}

TEST_F(XMLDocumentTests, InsertNodeExpandsTightSelfClosingParent) {
  XMLDocument doc = ParseDocument(R"(<svg><g/></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(group, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_EQ(doc.source(), R"(<svg><g><rect/></g></svg>)");
}

TEST_F(XMLDocumentTests, InsertNodeBeforeReferenceChild) {
  XMLDocument doc = ParseDocument(R"(<svg><circle/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode circle = svg.firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect, circle);

  EXPECT_TRUE(result.applied);
  ASSERT_TRUE(svg.firstChild().has_value());
  EXPECT_EQ(svg.firstChild()->tagName(), XMLQualifiedNameRef("rect"));
  const std::size_t rectPos = doc.source().find("<rect");
  const std::size_t circlePos = doc.source().find("<circle");
  ASSERT_NE(rectPos, std::string_view::npos);
  ASSERT_NE(circlePos, std::string_view::npos);
  EXPECT_LT(rectPos, circlePos);
}

TEST_F(XMLDocumentTests, InsertNodeFromOtherDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLDocument other;
  XMLNode foreign = XMLNode::CreateElementNode(other, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, foreign);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("another document"));
}

TEST_F(XMLDocumentTests, InsertNodeWithReferenceFromOtherDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  XMLDocument other = ParseDocument(R"(<svg><ref/></svg>)");
  XMLNode foreignReference = other.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.insertNode(svg, rect, foreignReference);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("another document"));
}

TEST_F(XMLDocumentTests, InsertNodeWithoutSourceStoreFails) {
  XMLDocument doc;
  XMLNode svg = XMLNode::CreateElementNode(doc, "svg");
  doc.root().appendChild(svg);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without source text"));
}

TEST_F(XMLDocumentTests, InsertNodeUnderNonElementParentFails) {
  XMLDocument doc = ParseDocument(R"(<svg/>)");
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  // The document root is not an element.
  ApplySourceEditResult result = doc.insertNode(doc.root(), rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("non-element"));
}

TEST_F(XMLDocumentTests, InsertNodeRejectsDocumentRootAsChild) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();

  ApplySourceEditResult result = doc.insertNode(svg, doc.root());

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("document root"));
}

TEST_F(XMLDocumentTests, InsertNodeBeforeReferenceWithoutSourceRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg><circle/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode circle = svg.firstChild().value();
  circle.clearSourceLocation();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect, circle);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source insertion point"));
}

TEST_F(XMLDocumentTests, InsertNodeIntoOwnDescendantFails) {
  XMLDocument doc = ParseDocument(R"(<svg><g><inner/></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode g = svg.firstChild().value();
  XMLNode inner = g.firstChild().value();

  // Try to move `g` under its descendant `inner`.
  ApplySourceEditResult result = doc.insertNode(inner, g);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("descendant"));
}

TEST_F(XMLDocumentTests, InsertNodeMovesSourceBackedElement) {
  XMLDocument doc = ParseDocument(R"(<svg><a></a><b><moved/></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode moved = b.firstChild().value();
  ASSERT_EQ(moved.tagName(), XMLQualifiedNameRef("moved"));

  // Move <moved> from <b> into <a>.
  ApplySourceEditResult result = doc.insertNode(a, moved);

  EXPECT_TRUE(result.applied);
  ASSERT_TRUE(a.firstChild().has_value());
  EXPECT_EQ(a.firstChild()->tagName(), XMLQualifiedNameRef("moved"));
  EXPECT_FALSE(b.firstChild().has_value());
}

TEST_F(XMLDocumentTests, InsertNodeMovesSourceBackedElementForward) {
  XMLDocument doc = ParseDocument(R"(<svg><a><moved/></a><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode moved = a.firstChild().value();

  ApplySourceEditResult result = doc.insertNode(b, moved);

  EXPECT_TRUE(result.applied);
  EXPECT_FALSE(a.firstChild().has_value());
  ASSERT_TRUE(b.firstChild().has_value());
  EXPECT_EQ(*b.firstChild(), moved);
  EXPECT_THAT(std::string(doc.source()), testing::HasSubstr("<a></a><b><moved/>"));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                          XMLMutation::Kind::NodeInserted));
}

TEST_F(XMLDocumentTests, InsertNodeMovesSourceBackedElementForwardIntoSelfClosingParent) {
  XMLDocument doc = ParseDocument(R"(<svg><a><moved/></a><b /></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode moved = a.firstChild().value();

  ApplySourceEditResult result = doc.insertNode(b, moved);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_FALSE(a.firstChild().has_value());
  ASSERT_TRUE(b.firstChild().has_value());
  EXPECT_EQ(*b.firstChild(), moved);
  EXPECT_EQ(doc.source(), R"(<svg><a></a><b><moved/></b></svg>)");
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                          XMLMutation::Kind::NodeInserted));
}

TEST_F(XMLDocumentTests, InsertNodeMovesSourceBackedElementForwardBeforeReference) {
  XMLDocument doc = ParseDocument(R"(<svg><a><moved/></a><b><ref/></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode moved = a.firstChild().value();
  XMLNode ref = b.firstChild().value();

  ApplySourceEditResult result = doc.insertNode(b, moved, ref);

  EXPECT_TRUE(result.applied);
  EXPECT_FALSE(a.firstChild().has_value());
  ASSERT_TRUE(b.firstChild().has_value());
  EXPECT_EQ(*b.firstChild(), moved);
  ASSERT_TRUE(moved.nextSibling().has_value());
  EXPECT_EQ(*moved.nextSibling(), ref);
  EXPECT_EQ(doc.source(), R"(<svg><a></a><b><moved/><ref/></b></svg>)");
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                          XMLMutation::Kind::NodeInserted));
}

TEST_F(XMLDocumentTests, InsertNodeMovesSourceBackedElementBackwardBeforeReference) {
  XMLDocument doc = ParseDocument(R"(<svg><a><ref/></a><b><moved/></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode ref = a.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode moved = b.firstChild().value();

  ApplySourceEditResult result = doc.insertNode(a, moved, ref);

  EXPECT_TRUE(result.applied);
  ASSERT_TRUE(a.firstChild().has_value());
  EXPECT_EQ(*a.firstChild(), moved);
  ASSERT_TRUE(moved.nextSibling().has_value());
  EXPECT_EQ(*moved.nextSibling(), ref);
  EXPECT_FALSE(b.firstChild().has_value());
  EXPECT_EQ(doc.source(), R"(<svg><a><moved/><ref/></a><b></b></svg>)");
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                          XMLMutation::Kind::NodeInserted));
}

namespace {

/// Attach an entity to \p parent that carries a \ref donner::components::TreeComponent but no XML
/// node type, the shape the renderer produces when it instantiates `<use>` content into the tree.
/// Inserted before \p referenceNode when given, appended otherwise.
void InsertNonXmlTreeChild(XMLDocument& document, const XMLNode& parent,
                           const XMLQualifiedNameRef& tagName,
                           std::optional<XMLNode> referenceNode = std::nullopt) {
  Registry& registry = document.registry();
  const Entity entity = registry.create();
  registry.emplace<donner::components::TreeComponent>(entity, tagName);
  registry.get<donner::components::TreeComponent>(parent.entityHandle().entity())
      .insertBefore(
          registry, entity,
          referenceNode.has_value() ? referenceNode->entityHandle().entity() : entt::null);
}

}  // namespace

TEST_F(XMLDocumentTests, InsertNodeTreatsNonXmlTreeSiblingAsAbsentWhenAppending) {
  XMLDocument doc = ParseDocument(R"(<svg><a><moved/></a><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode moved = a.firstChild().value();
  InsertNonXmlTreeChild(doc, a, "generated");
  const std::string sourceBefore(doc.source());

  // <moved/> is already the last XML child of <a>, so appending it again must change nothing.
  ApplySourceEditResult result = doc.insertNode(a, moved);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(MutationKinds(result), IsEmpty());
  EXPECT_THAT(std::string(doc.source()), Eq(sourceBefore));
}

TEST_F(XMLDocumentTests, InsertNodeTreatsNonXmlTreeSiblingAsAbsentBeforeReference) {
  XMLDocument doc = ParseDocument(R"(<svg><a><moved/><ref/></a></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode moved = a.firstChild().value();
  XMLNode ref = moved.nextSibling().value();
  InsertNonXmlTreeChild(doc, a, "generated", ref);
  const std::string sourceBefore(doc.source());

  // <moved/> already precedes <ref/> in the XML tree, so the move must change nothing.
  ApplySourceEditResult result = doc.insertNode(a, moved, ref);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(MutationKinds(result), IsEmpty());
  EXPECT_THAT(std::string(doc.source()), Eq(sourceBefore));
}

TEST_F(XMLDocumentTests, InsertNodeSerializesWithoutNonXmlTreeChildren) {
  XMLDocument doc = ParseDocument(R"(<svg><a></a></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  InsertNonXmlTreeChild(doc, rect, "generated");

  ApplySourceEditResult result = doc.insertNode(a, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(std::string(doc.source()), Eq(R"(<svg><a><rect/></a></svg>)"));
}

TEST_F(XMLDocumentTests, InsertNodeRejectsReferenceFromDifferentParent) {
  XMLDocument doc = ParseDocument(R"(<svg><a></a><b><ref/></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode ref = b.firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(a, rect, ref);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source insertion point"));
}

TEST_F(XMLDocumentTests, InsertNodeNoOpWhenAlreadyAtTargetPosition) {
  XMLDocument doc = ParseDocument(R"(<svg><a><child/></a></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode child = a.firstChild().value();

  // child is already the last child of `a`; appending it again is a no-op.
  ApplySourceEditResult result = doc.insertNode(a, child);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, InsertNodeNoOpsWhenReferenceIsSameNode) {
  XMLDocument doc = ParseDocument(R"(<svg><a><first/><second/></a></svg>)");
  XMLNode a = doc.root().firstChild()->firstChild().value();
  XMLNode first = a.firstChild().value();

  ApplySourceEditResult result = doc.insertNode(a, first, first);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_TRUE(a.firstChild().has_value());
  EXPECT_EQ(*a.firstChild(), first);
}

TEST_F(XMLDocumentTests, InsertNodeNoOpsWhenAlreadyBeforeReference) {
  XMLDocument doc = ParseDocument(R"(<svg><a><first/><second/></a></svg>)");
  XMLNode a = doc.root().firstChild()->firstChild().value();
  XMLNode first = a.firstChild().value();
  XMLNode second = first.nextSibling().value();

  ApplySourceEditResult result = doc.insertNode(a, first, second);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_TRUE(a.firstChild().has_value());
  EXPECT_EQ(*a.firstChild(), first);
  ASSERT_TRUE(first.nextSibling().has_value());
  EXPECT_EQ(*first.nextSibling(), second);
}

TEST_F(XMLDocumentTests, InsertNodeRejectsPartiallySourceBackedMove) {
  XMLDocument doc = ParseDocument(R"(<svg><a></a><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  a.appendChild(rect);

  ApplySourceEditResult result = doc.insertNode(b, rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("partially source-backed"));
}

TEST_F(XMLDocumentTests, InsertNodeRejectsDetachedNodeWithSourceRangeOnly) {
  XMLDocument doc = ParseDocument(R"(<svg><a></a></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode detached = XMLNode::CreateElementNode(doc, "detached");
  detached.setSourceStartOffset(FileOffset::Offset(0));
  detached.setSourceEndOffset(FileOffset::Offset(5));

  ApplySourceEditResult result = doc.insertNode(svg, detached);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("partially source-backed"));
}

TEST_F(XMLDocumentTests, InsertNodeRejectsMovingSourceBackedTextNode) {
  XMLDocument doc = ParseDocument(R"(<svg><a>text</a><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode text = a.firstChild().value();
  ASSERT_EQ(text.type(), XMLNode::Type::Data);

  ApplySourceEditResult result = doc.insertNode(b, text);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Moving non-element nodes"));
}

TEST_F(XMLDocumentTests, InsertNodeRejectsMoveWithInvalidSourceRange) {
  XMLDocument doc = ParseDocument(R"(<svg><a><moved/></a><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode moved = a.firstChild().value();
  moved.setSourceEndOffset(FileOffset::Offset(doc.source().size() + 1));

  ApplySourceEditResult result = doc.insertNode(b, moved);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source range"));
}

TEST_F(XMLDocumentTests, InsertNodeMoveReconcilesLiveChildrenNotPresentInSource) {
  XMLDocument doc = ParseDocument(R"(<svg><a><moved/></a><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode moved = a.firstChild().value();
  XMLNode extra = XMLNode::CreateElementNode(doc, "extra");
  moved.appendChild(extra);

  ApplySourceEditResult result = doc.insertNode(b, moved);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_FALSE(a.firstChild().has_value());
  ASSERT_TRUE(b.firstChild().has_value());
  EXPECT_EQ(*b.firstChild(), moved);
  EXPECT_FALSE(moved.firstChild().has_value());
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                          XMLMutation::Kind::NodeInserted));
}

TEST_F(XMLDocumentTests, InsertNodeRejectsSourcelessNonElementSerialization) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode comment = XMLNode::CreateCommentNode(doc, "note");

  ApplySourceEditResult result = doc.insertNode(svg, comment);

  EXPECT_FALSE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
}

TEST_F(XMLDocumentTests, InsertNodeRejectsParentWithStaleSourceRange) {
  XMLDocument doc = ParseDocument(R"(<svg><g></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  svg.clearClosingTagLocation();
  svg.setSourceEndOffset(FileOffset::Offset(doc.source().size() + 10));
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source insertion point"));
}

TEST_F(XMLDocumentTests, InsertNodeRejectsParentWithTooShortSourceRange) {
  XMLDocument doc = ParseDocument(R"(<svg><g></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  svg.clearClosingTagLocation();
  svg.setSourceEndOffset(FileOffset::Offset(3));
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source insertion point"));
}

TEST_F(XMLDocumentTests, InsertNodeAfterFailedParseKeepsNeighbor) {
  XMLDocument doc = ParseDocument(R"(<svg><rect></rect><rect fill="red"/></svg>)");
  XMLNode second = doc.root().firstChild()->lastChild().value();
  ASSERT_THAT(ReplaceText(doc, R"(<rect fill="red"/>)", "<rect>").diagnostic,
              testing::Ne(std::nullopt));
  const std::string source(doc.source());

  EXPECT_THAT(doc.insertNode(second, XMLNode::CreateElementNode(doc, "a")),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
  EXPECT_THAT(second.firstChild(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, SetElementTextAfterFailedParseFails) {
  XMLDocument doc = ParseDocument(R"(<svg width="10"><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  ASSERT_THAT(ReplaceText(doc, R"(<rect fill="red"/>)", "<rect>").diagnostic,
              testing::Ne(std::nullopt));
  const std::string source(doc.source());

  EXPECT_THAT(doc.setElementText(rect, "t"), DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
  EXPECT_THAT(rect.value(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, ContentEditsAfterOpeningTagIsSplitFail) {
  XMLDocument doc = ParseDocument(R"(<svg><text x="1" y="2">hi</text><g x="3" z="4"/></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  XMLNode group = text.nextSibling().value();
  (void)ReplaceText(doc, R"(" y)", R"("/><text y)");
  (void)ReplaceText(doc, R"(" z)", R"("/><g z)");
  const std::string source(doc.source());
  ASSERT_EQ(source, R"(<svg><text x="1"/><text y="2">hi</text><g x="3"/><g z="4"/></svg>)");

  // The tree has all four elements, and the nodes that were split are no longer in it.
  EXPECT_THAT(DescribeTree(doc), Eq(DescribeTree(ParseDocument(source))));
  EXPECT_THAT(text.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(group.parentElement(), Eq(std::nullopt));

  EXPECT_THAT(doc.setElementText(text, "new"), DiagnosticReasonContains("source insertion point"));
  const XMLTextSpanEdit span{.startOffset = 0, .endOffset = 4, .replacement = "new"};
  EXPECT_THAT(doc.replaceElementTextSpans(text, std::span(&span, 1)),
              DiagnosticReasonContains("Invalid text span edit range"));
  for (XMLNode parent : {text, group}) {
    EXPECT_THAT(doc.insertNode(parent, XMLNode::CreateElementNode(doc, "a")),
                DiagnosticReasonContains("source insertion point"));
  }
  EXPECT_EQ(doc.source(), source);
  EXPECT_THAT(text.value(), Optional(Eq("hi")));
}

TEST_F(XMLDocumentTests, InsertNodeAfterOpeningTagIsSplitInTwoOpeningTagsFails) {
  XMLDocument doc = ParseDocument(R"(<svg><g x="1" y="2"></g></svg>)");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  (void)ReplaceText(doc, R"(" y)", R"("><g y)");
  const std::string source(doc.source());
  ASSERT_EQ(source, R"(<svg><g x="1"><g y="2"></g></svg>)");

  EXPECT_THAT(doc.insertNode(group, XMLNode::CreateElementNode(doc, "a")),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, InsertNodeAfterClosingTagIsBrokenIgnoresNewElement) {
  for (const std::string_view content : {"", "<r/>"}) {
    XMLDocument doc = ParseDocument("<svg><g>" + std::string(content) + "</g></svg>");
    XMLNode group = doc.root().firstChild()->firstChild().value();
    (void)ReplaceRange(doc, doc.source().rfind("g></svg>"), 1, "h");
    (void)ReplaceRange(doc, doc.source().rfind("</h>"), 0, "<g></g>");
    const std::string source(doc.source());
    ASSERT_EQ(source, "<svg><g>" + std::string(content) + "<g></g></h></svg>");

    EXPECT_FALSE(doc.insertNode(group, XMLNode::CreateElementNode(doc, "a")).applied);
    EXPECT_EQ(doc.source(), source);
  }
}

TEST_F(XMLDocumentTests, InsertNodeBeforeReplacedSiblingFails) {
  XMLDocument doc = ParseDocument("<svg><r/><c/></svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode sibling = svg.firstChild().value();
  (void)ReplaceText(doc, "<r/>", "<b>");
  const std::string source(doc.source());
  ASSERT_EQ(source, "<svg><b><c/></svg>");

  EXPECT_THAT(doc.insertNode(svg, XMLNode::CreateElementNode(doc, "a"), sibling),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, InsertNodeAfterSiblingWithoutPositionFails) {
  XMLDocument doc = ParseDocument("<svg><q/><r/><s/></svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode sibling = svg.lastChild().value();
  (void)ReplaceText(doc, "><r/", "><b");
  const std::string source(doc.source());
  ASSERT_EQ(source, "<svg><q/><b><s/></svg>");

  EXPECT_THAT(doc.insertNode(svg, XMLNode::CreateElementNode(doc, "a"), sibling),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, InsertNodeBeforeSiblingReplacedByCommentStartFails) {
  XMLDocument doc = ParseDocument("<svg><r/><c/></svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode sibling = svg.firstChild().value();
  (void)ReplaceText(doc, "<r/>", "<!--");
  const std::string source(doc.source());
  ASSERT_EQ(source, "<svg><!--<c/></svg>");

  EXPECT_THAT(doc.insertNode(svg, XMLNode::CreateElementNode(doc, "a"), sibling),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, InsertNodeAfterUnclosedTagIsTypedFails) {
  XMLDocument doc = ParseDocument("<svg><g><r/></g><c/></svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode group = svg.firstChild().value();
  XMLNode sibling = group.nextSibling().value();
  (void)ReplaceRange(doc, doc.source().find("</g>"), 0, "<g>");
  (void)ReplaceRange(doc, doc.source().find("<c/>"), 0, "<b>");
  const std::string source(doc.source());
  ASSERT_EQ(source, "<svg><g><r/><g></g><b><c/></svg>");

  EXPECT_THAT(doc.insertNode(group, XMLNode::CreateElementNode(doc, "a")),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_THAT(doc.insertNode(svg, XMLNode::CreateElementNode(doc, "a"), sibling),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, EditsAfterTagBecomesProcessingInstructionFail) {
  XMLDocument doc = ParseDocument(R"(<svg><r x="1"/></svg>)");
  XMLNode element = doc.root().firstChild()->firstChild().value();
  (void)ReplaceRange(doc, doc.source().find("r x"), 0, "?");
  const std::string source(doc.source());
  ASSERT_EQ(source, R"(<svg><?r x="1"/></svg>)");

  EXPECT_FALSE(doc.setAttribute(element, "x", "2").applied);
  EXPECT_FALSE(doc.insertNode(element, XMLNode::CreateElementNode(doc, "a")).applied);
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, InsertNodeAfterClosingTagIsBrokenIgnoresComment) {
  XMLDocument doc = ParseDocument("<svg><g><!-- </g> --></g></svg>");
  XMLNode group = doc.root().firstChild()->firstChild().value();
  (void)ReplaceRange(doc, doc.source().rfind("g></svg>"), 1, "h");
  const std::string source(doc.source());
  ASSERT_EQ(source, "<svg><g><!-- </g> --></h></svg>");

  EXPECT_THAT(doc.insertNode(group, XMLNode::CreateElementNode(doc, "a")),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
}

TEST_F(XMLDocumentTests, InsertNodeAfterClosingTagIsBrokenKeepsNestedElement) {
  XMLDocument doc = ParseDocument(R"(<svg><g><g id="i"></g></g></svg>)");
  XMLNode outer = doc.root().firstChild()->firstChild().value();
  (void)ReplaceRange(doc, doc.source().rfind("g></svg>"), 1, "h");
  const std::string source(doc.source());
  ASSERT_EQ(source, R"(<svg><g><g id="i"></g></h></svg>)");

  EXPECT_THAT(doc.insertNode(outer, XMLNode::CreateElementNode(doc, "a")),
              DiagnosticReasonContains("source insertion point"));
  EXPECT_EQ(doc.source(), source);
}

//
// removeNode.
//

TEST_F(XMLDocumentTests, RemoveNodeDetachesAndUpdatesSource) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = svg.firstChild().value();

  ApplySourceEditResult result = doc.removeNode(rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_FALSE(svg.firstChild().has_value());
  EXPECT_THAT(std::string(doc.source()), testing::Not(testing::HasSubstr("<rect")));
  ASSERT_EQ(result.mutations.size(), 1u);
  EXPECT_EQ(result.mutations[0].kind, XMLMutation::Kind::NodeRemoved);
}

TEST_F(XMLDocumentTests, RemoveNodeClearsDescendantSourceLocations) {
  XMLDocument doc = ParseDocument(R"(<svg><g><rect fill="red"/></g></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode group = svg.firstChild().value();
  XMLNode rect = group.firstChild().value();
  ASSERT_TRUE(rect.getNodeLocation().has_value());
  ASSERT_TRUE(rect.getAttributeSourceLocation("fill").has_value());

  ApplySourceEditResult result = doc.removeNode(group);

  EXPECT_TRUE(result.applied);
  EXPECT_FALSE(svg.firstChild().has_value());
  EXPECT_FALSE(group.getNodeLocation().has_value());
  EXPECT_FALSE(rect.getNodeLocation().has_value());
  EXPECT_FALSE(rect.getAttributeSourceLocation("fill").has_value());
}

TEST_F(XMLDocumentTests, RemoveAttributeRemovesLeadingWhitespaceBeforeAttribute) {
  XMLDocument doc = ParseDocument("<svg><rect\n  fill=\"red\" stroke=\"blue\"/></svg>");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_EQ(doc.source(), R"(<svg><rect stroke="blue"/></svg>)");
}

TEST_F(XMLDocumentTests, RemoveAttributeRemovesCarriageReturnAndTabBeforeAttribute) {
  XMLDocument doc = ParseDocument("<svg><rect\r\tfill=\"red\" stroke=\"blue\"/></svg>");
  XMLNode rect = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_EQ(doc.source(), R"(<svg><rect stroke="blue"/></svg>)");
}

TEST_F(XMLDocumentTests, RemoveNodeFromOtherDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLDocument other;
  XMLNode foreign = XMLNode::CreateElementNode(other, "rect");

  ApplySourceEditResult result = doc.removeNode(foreign);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("another document"));
}

TEST_F(XMLDocumentTests, RemoveNodeWithoutSourceStoreFails) {
  XMLDocument doc;
  XMLNode svg = XMLNode::CreateElementNode(doc, "svg");
  doc.root().appendChild(svg);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  svg.appendChild(rect);

  ApplySourceEditResult result = doc.removeNode(rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without source text"));
}

TEST_F(XMLDocumentTests, RemoveDocumentRootFails) {
  XMLDocument doc = ParseDocument(R"(<svg/>)");

  ApplySourceEditResult result = doc.removeNode(doc.root());

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("document root"));
}

TEST_F(XMLDocumentTests, RemoveNodeWithoutSourceRangeFails) {
  // A source-backed document, but a freshly created node that was never serialized into source
  // has no source range, so removeNode() cannot find a span to delete.
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  svg.appendChild(rect);

  ApplySourceEditResult result = doc.removeNode(rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without a source range"));
}

TEST_F(XMLDocumentTests, RemoveNodeWithStaleSourceRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  rect.setSourceEndOffset(FileOffset::Offset(doc.source().size() + 1));

  ApplySourceEditResult result = doc.removeNode(rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without a source range"));
}

//
// Structural source-formatting fidelity.
//
// These assert the exact source bytes produced by each structural mutation kind when the
// document is already laid out across indented lines. The fidelity standard mirrors
// attribute writeback: a mutation must leave the surrounding whitespace as a human would.
//

TEST_F(XMLDocumentTests, InsertNodeIntoEmptyParentIndentsChildOnItsOwnLine) {
  XMLDocument doc = ParseDocument("<svg>\n  <g/>\n</svg>");
  XMLNode g = ElementChild(doc.root().firstChild().value(), 0);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(g, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n  <g>\n    <rect/>\n  </g>\n</svg>");
}

TEST_F(XMLDocumentTests, InsertNodeBetweenSiblingsMatchesSiblingIndent) {
  XMLDocument doc = ParseDocument("<svg>\n  <a/>\n  <b/>\n</svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode b = ElementChild(svg, 1);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect, b);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n  <a/>\n  <rect/>\n  <b/>\n</svg>");
}

TEST_F(XMLDocumentTests, InsertNodeAppendsAtSiblingIndentBeforeClosingTag) {
  XMLDocument doc = ParseDocument("<svg>\n  <a/>\n  <b/>\n</svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n  <a/>\n  <b/>\n  <rect/>\n</svg>");
}

TEST_F(XMLDocumentTests, InsertNodeDetectsTabIndentUnit) {
  XMLDocument doc = ParseDocument("<svg>\n\t<g/>\n</svg>");
  XMLNode g = ElementChild(doc.root().firstChild().value(), 0);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(g, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n\t<g>\n\t\t<rect/>\n\t</g>\n</svg>");
}

TEST_F(XMLDocumentTests, InsertNodeStaysCompactForSingleLineSource) {
  XMLDocument doc = ParseDocument(R"(<svg><g/></svg>)");
  XMLNode g = ElementChild(doc.root().firstChild().value(), 0);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(g, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), R"(<svg><g><rect/></g></svg>)");
}

TEST_F(XMLDocumentTests, MoveNodeToEndCarriesWhitespaceWithoutOrphaningOldLine) {
  XMLDocument doc = ParseDocument("<svg>\n  <a/>\n  <b/>\n  <c/>\n</svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = ElementChild(svg, 0);

  // Move <a> to the end of its parent. The old line must not be left orphaned.
  ApplySourceEditResult result = doc.insertNode(svg, a);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n  <b/>\n  <c/>\n  <a/>\n</svg>");
}

TEST_F(XMLDocumentTests, MoveNodeBeforeSiblingCarriesWhitespace) {
  XMLDocument doc = ParseDocument("<svg>\n  <a/>\n  <b/>\n  <c/>\n</svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = ElementChild(svg, 0);
  XMLNode c = ElementChild(svg, 2);
  ASSERT_EQ(c.tagName(), XMLQualifiedNameRef("c"));

  // Move <c> to before <a>. The old <c> line must collapse cleanly.
  ApplySourceEditResult result = doc.insertNode(svg, c, a);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n  <c/>\n  <a/>\n  <b/>\n</svg>");
}

//
// setElementText.
//

TEST_F(XMLDocumentTests, SetElementTextReplacesExistingTextAndEscapesSource) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setElementText(text, "Tom & <Jerry>");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(text.value(), Optional(Eq("Tom & <Jerry>")));
  EXPECT_EQ(doc.source(), R"(<svg><text>Tom &amp; &lt;Jerry&gt;</text></svg>)");
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeValueChanged));
}

TEST_F(XMLDocumentTests, SetElementTextReplacesAllTextOnlyContent) {
  for (const std::string_view content :
       {"one<![CDATA[two]]>", "<![CDATA[one]]>", "one<!-- comment -->two"}) {
    for (const std::string_view value : {"new & <text>", ""}) {
      SCOPED_TRACE(content);
      SCOPED_TRACE(value);
      XMLDocument doc = ParseDocument("<svg><text>" + std::string(content) + "</text></svg>");
      XMLNode text = doc.root().firstChild()->firstChild().value();
      auto result = doc.setElementText(text, value);
      ASSERT_TRUE(result.applied);
      ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
      EXPECT_THAT(text.value(), Optional(Eq(value)));
      EXPECT_THAT(NodeType(text.firstChild()),
                  Eq(value.empty() ? std::nullopt : std::optional(XMLNode::Type::Data)));
      if (!value.empty()) {
        EXPECT_THAT(text.firstChild()->value(), Optional(Eq(value)));
        EXPECT_THAT(text.firstChild()->nextSibling(), Eq(std::nullopt));
      }
      EXPECT_EQ(doc.source(), value.empty() ? "<svg><text></text></svg>"
                                            : "<svg><text>new &amp; &lt;text&gt;</text></svg>");
      EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeValueChanged));
    }
  }
}

TEST_F(XMLDocumentTests, SetElementTextOwnsSourceViewAndClearsSourcelessText) {
  XMLDocument doc = ParseDocument("<svg><text>source-backed text</text></svg>");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  const std::string_view value = doc.source().substr(doc.source().find("source-backed"), 18);
  auto replaced = doc.setElementText(text, value);
  ASSERT_TRUE(replaced.applied);
  EXPECT_THAT(text.value(), Optional(Eq("source-backed text")));
  EXPECT_EQ(doc.source(), "<svg><text>source-backed text</text></svg>");

  XMLDocument emptyDoc = ParseDocument("<svg><text/></svg>");
  XMLNode empty = emptyDoc.root().firstChild()->firstChild().value();
  empty.appendChild(XMLNode::CreateDataNode(emptyDoc, "word"));
  auto cleared = emptyDoc.setElementText(empty, "");
  ASSERT_TRUE(cleared.applied);
  EXPECT_THAT(NodeType(empty.firstChild()), Eq(std::nullopt));
  EXPECT_EQ(emptyDoc.source(), "<svg><text/></svg>");
}

TEST_F(XMLDocumentTests, SetElementTextClearsExistingText) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setElementText(text, "");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(text.value(), Optional(Eq("")));
  EXPECT_FALSE(text.getValueLocation().has_value());
  EXPECT_EQ(doc.source(), R"(<svg><text></text></svg>)");
}

TEST_F(XMLDocumentTests, SetElementTextInsertsIntoEmptyElement) {
  XMLDocument doc = ParseDocument(R"(<svg><text></text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setElementText(text, "hello");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(text.value(), Optional(Eq("hello")));
  EXPECT_EQ(doc.source(), R"(<svg><text>hello</text></svg>)");
}

TEST_F(XMLDocumentTests, SetElementTextStaysInlineEvenInBlockLaidOutSource) {
  // Text content is authored inline regardless of the surrounding block layout: expanding a
  // self-closing <text/> yields <text>hello</text>, not a text node on its own line.
  XMLDocument doc = ParseDocument("<svg>\n  <text/>\n</svg>");
  XMLNode text = ElementChild(doc.root().firstChild().value(), 0);

  ApplySourceEditResult result = doc.setElementText(text, "hello");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n  <text>hello</text>\n</svg>");
}

TEST_F(XMLDocumentTests, SetElementTextExpandsSelfClosingElement) {
  XMLDocument doc = ParseDocument(R"(<svg><text/></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setElementText(text, "hello");

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::TextNode);
  EXPECT_THAT(text.value(), Optional(Eq("hello")));
  EXPECT_EQ(doc.source(), R"(<svg><text>hello</text></svg>)");
}

TEST_F(XMLDocumentTests, SetElementTextExpandsSelfClosingElementWithWhitespaceBeforeSlash) {
  for (std::string_view whitespace : {"\t", "\n", "\r"}) {
    SCOPED_TRACE(testing::Message() << "whitespace byte " << static_cast<int>(whitespace[0]));
    XMLDocument doc =
        ParseDocument(std::string("<svg><text") + std::string(whitespace) + "/></svg>");
    XMLNode text = doc.root().firstChild()->firstChild().value();

    ApplySourceEditResult result = doc.setElementText(text, "hello");

    EXPECT_TRUE(result.applied);
    EXPECT_EQ(result.scope, ReparseScope::TextNode);
    EXPECT_THAT(text.value(), Optional(Eq("hello")));
    EXPECT_EQ(doc.source(), R"(<svg><text>hello</text></svg>)");
  }
}

TEST_F(XMLDocumentTests, SetElementTextEmptyTextWithoutExistingValueIsNoOp) {
  XMLDocument doc = ParseDocument(R"(<svg><text></text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();

  ApplySourceEditResult result = doc.setElementText(text, "");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<svg><text></text></svg>)");
}

TEST_F(XMLDocumentTests, SetElementTextOnNodeFromOtherDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg><text/></svg>)");
  XMLDocument other;
  XMLNode foreign = XMLNode::CreateElementNode(other, "text");

  ApplySourceEditResult result = doc.setElementText(foreign, "hello");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("another document"));
}

TEST_F(XMLDocumentTests, SetElementTextWithoutSourceStoreFails) {
  XMLDocument doc;
  XMLNode text = XMLNode::CreateElementNode(doc, "text");
  doc.root().appendChild(text);

  ApplySourceEditResult result = doc.setElementText(text, "hello");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without source text"));
}

TEST_F(XMLDocumentTests, SetElementTextOnNonElementNodeFails) {
  XMLDocument doc = ParseDocument(R"(<svg>hello</svg>)");
  XMLNode data = doc.root().firstChild()->firstChild().value();
  ASSERT_EQ(data.type(), XMLNode::Type::Data);

  ApplySourceEditResult result = doc.setElementText(data, "world");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("non-element"));
}

TEST_F(XMLDocumentTests, SetElementTextRejectsInvalidXmlText) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  const std::string invalidText("bad\001text", 8);

  ApplySourceEditResult result = doc.setElementText(text, invalidText);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("cannot be represented"));
  EXPECT_EQ(doc.source(), R"(<svg><text>hello</text></svg>)");
}

TEST_F(XMLDocumentTests, SetElementTextAfterSetSourceCannotUseOldInsertionPoint) {
  XMLDocument doc = ParseDocument(R"(<svg><text/></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  constexpr std::string_view kReplacement = R"(<svg><text id="n"/></svg>)";
  doc.setSource(std::string(kReplacement));

  ApplySourceEditResult result = doc.setElementText(text, "hello");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("without a source insertion point"));
  EXPECT_FALSE(text.value().has_value());
  EXPECT_EQ(doc.source(), kReplacement);
}

TEST_F(XMLDocumentTests, SetElementTextRejectsExistingTextWhenOffsetIsNotUtf8Boundary) {
  XMLDocument doc = ParseDocument(R"(<svg><text>hello</text></svg>)");
  XMLNode text = doc.root().firstChild()->firstChild().value();
  std::string corruptSource(doc.source());
  const std::size_t valueOffset = corruptSource.find("hello");
  ASSERT_NE(valueOffset, std::string::npos);
  corruptSource.insert(valueOffset, std::string("\x80", 1));
  doc.setSource(corruptSource);

  ApplySourceEditResult result = doc.setElementText(text, "world");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source insertion point"));
  EXPECT_THAT(text.value(), Optional(Eq("hello")));
  EXPECT_EQ(doc.source(), corruptSource);
}

TEST_F(XMLDocumentTests, SetElementTextOnSourcelessElementInSourceDocumentFails) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode text = XMLNode::CreateElementNode(doc, "text");
  svg.appendChild(text);

  ApplySourceEditResult result = doc.setElementText(text, "hello");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source insertion point"));
  EXPECT_FALSE(text.value().has_value());
}

TEST_F(XMLDocumentTests, ReplaceElementContentReplacesEveryNode) {
  for (const std::string_view content :
       {"", "one", "<e/>", "one<e><f/></e>two", "<!--c--><e/>", "<?p d?><![CDATA[one]]><e/>"}) {
    for (const std::string_view value : {"new & <text>", ""}) {
      SCOPED_TRACE(content);
      SCOPED_TRACE(value);
      XMLDocument doc = ParseDocument("<svg><q>" + std::string(content) + "</q><r/></svg>");
      XMLNode parent = doc.root().firstChild()->firstChild().value();

      EXPECT_THAT(doc.replaceElementContent(parent, value).diagnostic, Eq(std::nullopt));

      EXPECT_THAT(NodeType(parent.firstChild()),
                  Eq(value.empty() ? std::nullopt : std::optional(XMLNode::Type::Data)));
      if (!value.empty()) {
        EXPECT_THAT(parent.firstChild()->value(), Optional(Eq(value)));
        EXPECT_THAT(parent.firstChild()->nextSibling(), Eq(std::nullopt));
      }
      EXPECT_THAT(doc.source(), Eq(value.empty() ? "<svg><q></q><r/></svg>"
                                                 : "<svg><q>new &amp; &lt;text&gt;</q><r/></svg>"));
    }
  }
}

TEST_F(XMLDocumentTests, ReplaceElementContentLeavesRemovedNodesWithoutASourceRange) {
  XMLDocument doc = ParseDocument("<svg><q>one<e><f/></e></q></svg>");
  XMLNode parent = doc.root().firstChild()->firstChild().value();
  XMLNode child = ElementChild(parent, 0);
  XMLNode grandchild = child.firstChild().value();

  EXPECT_THAT(doc.replaceElementContent(parent, "new").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(child.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(child.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(grandchild.parentElement(), testing::Optional(Eq(child)));
  EXPECT_THAT(grandchild.getNodeLocation(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, ReplaceElementContentRefusesTextThatXmlCannotHold) {
  XMLDocument doc = ParseDocument("<svg><q>one<e/></q></svg>");
  XMLNode parent = doc.root().firstChild()->firstChild().value();

  EXPECT_THAT(doc.replaceElementContent(parent, "\x01"),
              DiagnosticReasonContains("cannot be represented"));

  EXPECT_THAT(doc.source(), Eq("<svg><q>one<e/></q></svg>"));
  EXPECT_THAT(NodeType(parent.firstChild()), testing::Ne(std::nullopt));
}

//
// applySourceEdit - scope-detection edge cases and reparse error paths.
//

TEST_F(XMLDocumentTests, ApplySourceEditOnEmptySourceFallsBackToDocumentScope) {
  XMLDocument doc;
  doc.setSource("");

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)},
      .replacement = "<svg/>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::Document);
  EXPECT_THAT(result, DiagnosticReasonContains("parser policy is unavailable"));
  EXPECT_EQ(doc.source(), "<svg/>");
}

TEST_F(XMLDocumentTests, ApplySourceEditAfterRootElementFallsBackToDocumentScope) {
  XMLDocument doc = ParseDocument(R"(<svg/><!--tail-->)");
  const std::size_t tailOffset = doc.source().find("tail");
  ASSERT_NE(tailOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(tailOffset), FileOffset::Offset(tailOffset + 4)},
      .replacement = "TAIL",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::Document);
  EXPECT_THAT(result, DiagnosticReasonContains("Only attribute-value"));
  EXPECT_EQ(doc.source(), R"(<svg/><!--TAIL-->)");
}

TEST_F(XMLDocumentTests, ApplySourceEditSpanningPastTextNodeEndFallsBackToDocumentScope) {
  XMLDocument doc = ParseDocument(R"(<text>hi</text>)");
  XMLNode text = doc.root().firstChild().value();
  const std::size_t textOffset = doc.source().find("hi");
  ASSERT_NE(textOffset, std::string_view::npos);

  // The edit starts inside the data node but extends past its end into the closing tag,
  // so no narrower reparse scope applies.
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 4)},
      .replacement = "yo</",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::Document);
  EXPECT_THAT(result, DiagnosticReasonContains("Only attribute-value"));
  EXPECT_EQ(doc.source(), R"(<text>yo</text>)");
  EXPECT_THAT(text.value(), Optional(Eq("hi")));
}

TEST_F(XMLDocumentTests, ApplySourceEditOutsideElementValueRangeFallsBackToSubtreeScope) {
  XMLDocument doc = ParseDocument(R"(<text>hello</text>)");
  XMLNode text = doc.root().firstChild().value();
  XMLNode textChild = text.firstChild().value();
  textChild.clearSourceLocation();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);
  // Shrink the element's tracked value range so the edit lands outside it.
  text.setValueLocation(
      SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 2)});

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset + 3), FileOffset::Offset(textOffset + 5)},
      .replacement = "LO",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), R"(<text>helLO</text>)");
  EXPECT_THAT(text.value(), Optional(Eq("helLO")));
}

TEST_F(XMLDocumentTests, ApplySourceEditSpanningIntoSecondAttributeUsesOpeningTagScope) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red" stroke="blue"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  const std::size_t editStart = doc.source().find("red") + 1;
  const std::size_t editEnd = doc.source().find("blue") + 4;
  ASSERT_NE(doc.source().find("red"), std::string_view::npos);
  ASSERT_NE(doc.source().find("blue"), std::string_view::npos);

  // Starts inside the fill value but extends past the end of the fill attribute, so it cannot
  // be an attribute-value edit and falls back to an opening-tag reparse.
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"(ed" opacity="0.5)",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(rect.getAttribute("fill"), Optional(Eq("red")));
  EXPECT_THAT(rect.getAttribute("opacity"), Optional(Eq("0.5")));
  EXPECT_FALSE(rect.hasAttribute("stroke"));
  EXPECT_EQ(doc.source(), R"(<svg><rect fill="red" opacity="0.5"/></svg>)");
}

TEST_F(XMLDocumentTests, ApplySourceEditSubtreeSplitIntoTwoElementsReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<g><rect/></g>)");
  XMLNode g = doc.root().firstChild().value();
  const std::size_t editStart = doc.source().find("<rect/>");
  ASSERT_NE(editStart, std::string_view::npos);

  // Splitting the parent into two sibling elements is not a valid subtree replacement.
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editStart + 7)},
      .replacement = "</g><g>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result, DiagnosticReasonContains("did not produce one element"));
  ASSERT_TRUE(g.firstChild().has_value());
  EXPECT_EQ(g.firstChild()->tagName(), XMLQualifiedNameRef("rect"));
}

TEST_F(XMLDocumentTests, ApplySourceEditSubtreeReusedChildDropsRemovedTextValue) {
  XMLDocument doc = ParseDocument(R"(<g><t id="k">old</t></g>)");
  XMLNode g = doc.root().firstChild().value();
  XMLNode t = g.firstChild().value();
  ASSERT_THAT(t.value(), Optional(Eq("old")));
  const std::size_t editStart = doc.source().find("<t");
  const std::size_t editEnd = doc.source().find("</g>");
  ASSERT_NE(editStart, std::string_view::npos);
  ASSERT_NE(editEnd, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(editStart), FileOffset::Offset(editEnd)},
      .replacement = R"(<t id="k"/>)",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  ASSERT_TRUE(g.firstChild().has_value());
  EXPECT_EQ(*g.firstChild(), t);
  EXPECT_THAT(t.value(), Eq(std::nullopt));
  EXPECT_FALSE(t.firstChild().has_value());
  EXPECT_THAT(MutationKinds(result), testing::Contains(XMLMutation::Kind::NodeValueChanged));
}

TEST_F(XMLDocumentTests, ApplySourceEditTextNodeUnclosedMarkupReportsParseError) {
  XMLDocument doc = ParseDocument(R"(<text>hello</text>)");
  XMLNode textNode = doc.root().firstChild()->firstChild().value();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(textOffset), FileOffset::Offset(textOffset + 5)},
      .replacement = "<a>",
      .sourceVersion = doc.sourceVersion(),
  });

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(result.scope, ReparseScope::ElementSubtree);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(textNode.value(), Optional(Eq("hello")));
  EXPECT_EQ(doc.source(), R"(<text><a></text>)");
}

TEST_F(XMLDocumentTests, InternalNodeIdentityMatchesDocumentAndProcessingInstructionNodes) {
  XMLDocument docA;
  XMLDocument docB;

  EXPECT_TRUE(internal::HasCompatibleNodeIdentity(docA.root(), docB.root()));

  XMLNode piTarget = XMLNode::CreateProcessingInstructionNode(docA, "target", "data");
  XMLNode piSameTarget = XMLNode::CreateProcessingInstructionNode(docA, "target", "other");
  XMLNode piOtherTarget = XMLNode::CreateProcessingInstructionNode(docA, "renamed", "data");
  EXPECT_TRUE(internal::HasCompatibleNodeIdentity(piTarget, piSameTarget));
  EXPECT_FALSE(internal::HasCompatibleNodeIdentity(piTarget, piOtherTarget));

  XMLNode declarationA = XMLNode::CreateXMLDeclarationNode(docA);
  XMLNode declarationB = XMLNode::CreateXMLDeclarationNode(docA);
  EXPECT_TRUE(internal::HasCompatibleNodeIdentity(declarationA, declarationB));
}

//
// insertNode - move error paths.
//

TEST_F(XMLDocumentTests, InsertNodeMoveBeforeReferenceWithoutSourceRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg><a><m/></a><b><r/></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode a = svg.firstChild().value();
  XMLNode b = a.nextSibling().value();
  XMLNode m = a.firstChild().value();
  XMLNode r = b.firstChild().value();
  r.clearSourceLocation();

  ApplySourceEditResult result = doc.insertNode(b, m, r);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result,
              DiagnosticReasonContains("Cannot move node without a source insertion point"));
  ASSERT_TRUE(a.firstChild().has_value());
  EXPECT_EQ(*a.firstChild(), m);
  EXPECT_EQ(doc.source(), R"(<svg><a><m/></a><b><r/></b></svg>)");
}

TEST_F(XMLDocumentTests, InsertNodeMoveOverlappingOwnSourceRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg><m/><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode m = svg.firstChild().value();
  XMLNode b = m.nextSibling().value();
  // Extend the moved node's stale source range so the insertion point inside <b> lands within
  // it.
  m.setSourceEndOffset(FileOffset::Offset(14));

  ApplySourceEditResult result = doc.insertNode(b, m);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("inside its own source range"));
  EXPECT_EQ(doc.source(), R"(<svg><m/><b></b></svg>)");
}

TEST_F(XMLDocumentTests, InsertNodeMoveWithMalformedSourceRangeReportsParseError) {
  XMLDocument doc = ParseDocument(R"(<svg><m/><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode m = svg.firstChild().value();
  XMLNode b = m.nextSibling().value();
  // The stale range covers "<m/><b", which does not reparse as a single element.
  m.setSourceEndOffset(FileOffset::Offset(11));

  ApplySourceEditResult result = doc.insertNode(b, m);

  EXPECT_FALSE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_EQ(doc.source(), R"(<svg><m/><b></b></svg>)");
  ASSERT_TRUE(svg.firstChild().has_value());
  EXPECT_EQ(*svg.firstChild(), m);
}

TEST_F(XMLDocumentTests, InsertNodeMoveOfCommentOnlySourceRangeFails) {
  XMLDocument doc = ParseDocument(R"(<svg><!--c--><m/><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode m = svg.firstChild().value();
  ASSERT_EQ(m.tagName(), XMLQualifiedNameRef("m"));
  XMLNode b = m.nextSibling().value();
  // Point the moved node's stale source range at the comment, which reparses successfully but
  // yields no element.
  m.setSourceStartOffset(FileOffset::Offset(5));
  m.setSourceEndOffset(FileOffset::Offset(13));

  ApplySourceEditResult result = doc.insertNode(b, m);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Moved source did not produce an element"));
  EXPECT_EQ(doc.source(), R"(<svg><!--c--><m/><b></b></svg>)");
}

TEST_F(XMLDocumentTests, InsertNodeMoveBackwardAfterSetSourceCannotUseOldRange) {
  XMLDocument doc = ParseDocument(R"(<svg><b></b><m/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode b = svg.firstChild().value();
  XMLNode m = b.nextSibling().value();
  // Replacing the whole source invalidates the moved node's location, even if its old
  // byte offsets happen to fall within the new source.
  constexpr std::string_view kReplacement = R"(<svg><b></b><n/></svg>)";
  doc.setSource(std::string(kReplacement));

  ApplySourceEditResult result = doc.insertNode(b, m);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Cannot move a partially source-backed node"));
  ASSERT_TRUE(b.nextSibling().has_value());
  EXPECT_EQ(*b.nextSibling(), m);
  EXPECT_EQ(doc.source(), kReplacement);
}

TEST_F(XMLDocumentTests, InsertNodeMoveForwardWithOnlyReferenceLocationRestoredFails) {
  XMLDocument doc = ParseDocument(R"(<svg><m/><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode m = svg.firstChild().value();
  XMLNode b = m.nextSibling().value();
  // Restore the reference node's location after replacing the source. The moved node's
  // old location remains invalid, so the move must not use it.
  constexpr std::string_view kReplacement = R"(<svg><n/><b></b></svg>)";
  doc.setSource(std::string(kReplacement));
  b.setSourceStartOffset(FileOffset::Offset(9));
  b.setSourceEndOffset(FileOffset::Offset(16));
  b.setClosingTagLocation(SourceRange{FileOffset::Offset(12), FileOffset::Offset(16)});

  ApplySourceEditResult result = doc.insertNode(b, m);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Cannot move a partially source-backed node"));
  ASSERT_TRUE(svg.firstChild().has_value());
  EXPECT_EQ(*svg.firstChild(), m);
  EXPECT_EQ(doc.source(), kReplacement);
}

TEST_F(XMLDocumentTests, InsertNodeMoveBackwardInsertionAtNonUtf8BoundaryFails) {
  // The two-byte UTF-8 sequence \xC3\xA9 sits inside <b>; a stale reference offset pointing
  // at its continuation byte makes the insertion half of the backward move fail.
  XMLDocument doc = ParseDocument("<svg><b>\xC3\xA9<r/></b><m/></svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode b = svg.firstChild().value();
  XMLNode r = ElementChild(b, 0);
  XMLNode m = b.nextSibling().value();
  ASSERT_EQ(m.tagName(), XMLQualifiedNameRef("m"));
  r.setSourceStartOffset(FileOffset::Offset(9));

  ApplySourceEditResult result = doc.insertNode(b, m, r);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Invalid source replacement for node move"));
  EXPECT_EQ(doc.source(), "<svg><b>\xC3\xA9<r/></b><m/></svg>");
}

TEST_F(XMLDocumentTests, InsertNodeMoveForwardInsertionAtNonUtf8BoundaryFails) {
  XMLDocument doc = ParseDocument("<svg><m/><b>\xC3\xA9<r/></b></svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode m = svg.firstChild().value();
  XMLNode b = m.nextSibling().value();
  XMLNode r = ElementChild(b, 0);
  // Stale reference offset pointing at the continuation byte of \xC3\xA9. The removal half of
  // the forward move succeeds, then the shifted insertion fails at the non-boundary offset.
  r.setSourceStartOffset(FileOffset::Offset(13));

  ApplySourceEditResult result = doc.insertNode(b, m, r);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Invalid source replacement for node move"));
  ASSERT_TRUE(svg.firstChild().has_value());
  EXPECT_EQ(*svg.firstChild(), m);
}

TEST_F(XMLDocumentTests, InsertNodeBeforeReferenceWithOutOfRangeSourceOffsetFails) {
  XMLDocument doc = ParseDocument(R"(<svg><r/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode r = svg.firstChild().value();
  r.setSourceStartOffset(FileOffset::Offset(20));
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  ApplySourceEditResult result = doc.insertNode(svg, rect, r);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Invalid source replacement for node insertion"));
  EXPECT_EQ(doc.source(), R"(<svg><r/></svg>)");
}

TEST_F(XMLDocumentTests, InsertNodeMovesElementWithChildrenAndSyncsChildLocations) {
  XMLDocument doc = ParseDocument(R"(<svg><m><c/></m><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode m = svg.firstChild().value();
  XMLNode c = m.firstChild().value();
  XMLNode b = m.nextSibling().value();

  ApplySourceEditResult result = doc.insertNode(b, m);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), R"(<svg><b><m><c/></m></b></svg>)");
  ASSERT_TRUE(b.firstChild().has_value());
  EXPECT_EQ(*b.firstChild(), m);
  ASSERT_TRUE(m.firstChild().has_value());
  EXPECT_EQ(*m.firstChild(), c);
  std::optional<SourceRange> cLocation = c.getNodeLocation();
  ASSERT_TRUE(cLocation.has_value());
  ExpectSourceRangeOffsets(*cLocation, doc.source().find("<c/>"), doc.source().find("<c/>") + 4);
}

TEST_F(XMLDocumentTests, InsertNodeMoveReplacesDomOnlyChildrenFromSource) {
  XMLDocument doc = ParseDocument(R"(<svg><m><c/></m><b></b></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode m = svg.firstChild().value();
  XMLNode c = m.firstChild().value();
  XMLNode b = m.nextSibling().value();
  // Replace the source-backed child with a DOM-only data node; the move re-syncs the moved
  // subtree from its serialized source, which still contains <c/>.
  m.removeChild(c);
  m.appendChild(XMLNode::CreateDataNode(doc, "x"));

  ApplySourceEditResult result = doc.insertNode(b, m);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), R"(<svg><b><m><c/></m></b></svg>)");
  ASSERT_TRUE(m.firstChild().has_value());
  EXPECT_EQ(m.firstChild()->type(), XMLNode::Type::Element);
  EXPECT_EQ(m.firstChild()->tagName(), XMLQualifiedNameRef("c"));
  EXPECT_FALSE(m.firstChild()->nextSibling().has_value());
}

TEST_F(XMLDocumentTests, InsertNodePreservesAuthoredCommentChildrenAndOrder) {
  XMLDocument doc = ParseDocument("<svg><left/><right/></svg>");
  XMLNode svg = *doc.root().firstChild();
  XMLNode left = *svg.firstChild();
  XMLNode right = *left.nextSibling();
  XMLNode group = XMLNode::CreateElementNode(doc, "g");
  XMLNode before = XMLNode::CreateCommentNode(doc, "before");
  XMLNode instruction = XMLNode::CreateProcessingInstructionNode(doc, "target", "data");
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");
  XMLNode after = XMLNode::CreateCommentNode(doc, "after");
  group.appendChild(before);
  group.appendChild(instruction);
  group.appendChild(rect);
  group.appendChild(after);

  ApplySourceEditResult inserted = doc.insertNode(left, group);
  ASSERT_TRUE(inserted.applied);
  ASSERT_THAT(inserted.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(MutationKinds(inserted), testing::ElementsAre(XMLMutation::Kind::NodeInserted));
  EXPECT_THAT(group.firstChild(), Optional(Eq(before)));
  EXPECT_THAT(before.nextSibling(), Optional(Eq(instruction)));
  EXPECT_THAT(instruction.nextSibling(), Optional(Eq(rect)));
  EXPECT_THAT(rect.nextSibling(), Optional(Eq(after)));
  EXPECT_THAT(after.nextSibling(), Eq(std::nullopt));

  ApplySourceEditResult moved = doc.insertNode(right, group);
  ASSERT_TRUE(moved.applied);
  ASSERT_THAT(moved.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(MutationKinds(moved), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                         XMLMutation::Kind::NodeInserted));
  EXPECT_THAT(left.firstChild(), Eq(std::nullopt));
  EXPECT_THAT(right.firstChild(), Optional(Eq(group)));
  EXPECT_THAT(group.firstChild(), Optional(Eq(before)));
  EXPECT_THAT(before.nextSibling(), Optional(Eq(instruction)));
  EXPECT_THAT(instruction.nextSibling(), Optional(Eq(rect)));
  EXPECT_THAT(rect.nextSibling(), Optional(Eq(after)));
  for (const auto& [node, text] :
       std::vector<std::pair<XMLNode, std::string_view>>{{before, "<!--before-->"},
                                                         {instruction, "<?target data?>"},
                                                         {rect, "<rect/>"},
                                                         {after, "<!--after-->"}}) {
    const std::size_t offset = doc.source().find(text);
    ASSERT_NE(offset, std::string_view::npos);
    ASSERT_THAT(node.getNodeLocation(), testing::Ne(std::nullopt));
    ExpectSourceRangeOffsets(*node.getNodeLocation(), offset, offset + text.size());
  }
}

TEST_F(XMLDocumentTests, InsertNodeUsesRaisedDocumentNodeLimit) {
  XMLParser::Options options;
  options.maxElements = XMLParser::Options::kDefaultMaximumElements + 800;
  XMLDocument doc = ParseDocument("<svg/>", options);
  XMLNode svg = *doc.root().firstChild();
  XMLNode group = XMLNode::CreateElementNode(doc, "g");
  for (std::size_t i = 0; i < XMLParser::Options::kDefaultMaximumElements; ++i) {
    group.appendChild(XMLNode::CreateElementNode(doc, "leaf"));
  }
  XMLNode last = *group.lastChild();
  ApplySourceEditResult result = doc.insertNode(svg, group);
  ASSERT_TRUE(result.applied);
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(svg.firstChild(), Optional(Eq(group)));
  EXPECT_THAT(group.lastChild(), Optional(Eq(last)));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeInserted));
  ASSERT_THAT(last.getNodeLocation(), testing::Ne(std::nullopt));
  const std::size_t offset = doc.source().rfind("<leaf/>");
  ExpectSourceRangeOffsets(*last.getNodeLocation(), offset, offset + 7);
}

TEST_F(XMLDocumentTests, MoveNodeUsesRaisedDocumentNodeLimit) {
  XMLParser::Options options;
  options.maxElements = XMLParser::Options::kDefaultMaximumElements + 800;
  std::string source = "<svg><left><g>";
  for (std::size_t i = 0; i < XMLParser::Options::kDefaultMaximumElements; ++i) {
    source += "<leaf/>";
  }
  source += "</g></left><right/></svg>";
  XMLDocument doc = ParseDocument(source, options);
  XMLNode left = *doc.root().firstChild()->firstChild();
  XMLNode right = *left.nextSibling();
  XMLNode group = *left.firstChild();
  XMLNode last = *group.lastChild();
  ApplySourceEditResult result = doc.insertNode(right, group);
  ASSERT_TRUE(result.applied);
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(left.firstChild(), Eq(std::nullopt));
  EXPECT_THAT(right.firstChild(), Optional(Eq(group)));
  EXPECT_THAT(group.lastChild(), Optional(Eq(last)));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                          XMLMutation::Kind::NodeInserted));
  ASSERT_THAT(last.getNodeLocation(), testing::Ne(std::nullopt));
  const std::size_t offset = doc.source().rfind("<leaf/>");
  ExpectSourceRangeOffsets(*last.getNodeLocation(), offset, offset + 7);
}

TEST_F(XMLDocumentTests, InsertNodeRejectsDocumentNodeBudgetOverflow) {
  XMLParser::Options options;
  options.maxElements = 5;
  XMLDocument doc = ParseDocument("<svg><host/><spare/></svg>", options);
  XMLNode group = XMLNode::CreateElementNode(doc, "g");
  group.appendChild(XMLNode::CreateElementNode(doc, "a"));
  group.appendChild(XMLNode::CreateElementNode(doc, "b"));
  ExpectRejectedInsert(doc, *doc.root().firstChild()->firstChild(), group, "tree-node limit");
}

TEST_F(XMLDocumentTests, RemainingSourceEditTreeNodeBudgetIncludesDetachedNodes) {
  XMLDocument doc = ParseDocument("<svg><rect/></svg>");
  doc.setSourceEditTreeLimits(3, 10);
  EXPECT_EQ(doc.remainingSourceEditTreeNodeBudget(), 1u);

  [[maybe_unused]] XMLNode detached = XMLNode::CreateElementNode(doc, "g");
  EXPECT_EQ(doc.remainingSourceEditTreeNodeBudget(), 0u);
}

TEST_F(XMLDocumentTests, InsertNodeRejectsDocumentAttributeBudgetOverflow) {
  XMLParser::Options options;
  options.maxTotalAttributes = 2;
  XMLDocument doc = ParseDocument(R"(<svg a="1"><host b="2"/></svg>)", options);
  XMLNode group = XMLNode::CreateElementNode(doc, "g");
  group.setAttribute("c", "3");
  ExpectRejectedInsert(doc, *doc.root().firstChild()->firstChild(), group, "total-attribute limit");
}

TEST_F(XMLDocumentTests, InsertNodeRejectsCombinedDestinationDepthOverflow) {
  XMLParser::Options options;
  options.maxNestingDepth = 3;
  XMLDocument doc = ParseDocument("<svg><host/></svg>", options);
  XMLNode group = XMLNode::CreateElementNode(doc, "g");
  group.appendChild(XMLNode::CreateElementNode(doc, "child"));
  ExpectRejectedInsert(doc, *doc.root().firstChild()->firstChild(), group, "tree-depth limit");
}

TEST_F(XMLDocumentTests, MoveNodeRejectsCombinedDestinationDepthOverflow) {
  XMLParser::Options options;
  options.maxNestingDepth = 3;
  XMLDocument doc = ParseDocument("<svg><left><g/></left><right><deep/></right></svg>", options);
  XMLNode left = *doc.root().firstChild()->firstChild();
  XMLNode group = *left.firstChild();
  XMLNode deep = *left.nextSibling()->firstChild();
  ExpectRejectedInsert(doc, deep, group, "tree-depth limit");
}

TEST_F(XMLDocumentTests, MoveNodeChargesReconciliationClonesAgainstLiveNodeBudget) {
  XMLParser::Options options;
  options.maxElements = 6;
  XMLDocument doc = ParseDocument("<svg><left><g><child/></g></left><right/></svg>", options);
  XMLNode left = *doc.root().firstChild()->firstChild();
  XMLNode group = *left.firstChild();
  group.removeChild(*group.firstChild());
  group.appendChild(XMLNode::CreateDataNode(doc, "changed"));
  ExpectRejectedInsert(doc, *left.nextSibling(), group, "tree-node limit");
}

TEST_F(XMLDocumentTests, MoveNodeChargesReconciliationClonesAgainstLiveAttributeBudget) {
  XMLParser::Options options;
  options.maxTotalAttributes = 1;
  XMLDocument doc =
      ParseDocument(R"(<svg><left><g><child a="1"/></g></left><right/></svg>)", options);
  XMLNode left = *doc.root().firstChild()->firstChild();
  XMLNode group = *left.firstChild();
  group.removeChild(*group.firstChild());
  group.appendChild(XMLNode::CreateDataNode(doc, "changed"));
  ExpectRejectedInsert(doc, *left.nextSibling(), group, "total-attribute limit");
}

TEST_F(XMLDocumentTests, SubtreeReparseDoesNotEnableCustomEntityExpansion) {
  XMLDocument doc = ParseDocument("<svg><g/></svg>");
  const std::string replacement =
      R"(<g><!DOCTYPE x [<!ENTITY example "expanded">]><text>&example;</text></g>)";
  XMLDocument expanded = ParseDocument(replacement, XMLParser::Options::ParseAll());
  EXPECT_THAT(ElementChild(*expanded.root().firstChild(), 0).value(), Optional(Eq("expanded")));
  ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(9)},
      .replacement = replacement,
      .sourceVersion = doc.sourceVersion(),
  });
  ASSERT_TRUE(result.applied);
  ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
  XMLNode group = *doc.root().firstChild()->firstChild();
  EXPECT_THAT(ElementChild(group, 0).value(), Optional(Eq("&example;")));
}

TEST_F(XMLDocumentTests, InsertNodeOfDataNodeReportsDiagnostic) {
  XMLDocument doc = ParseDocument(R"(<svg></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode data = XMLNode::CreateDataNode(doc, "hi");

  ApplySourceEditResult result = doc.insertNode(svg, data);

  EXPECT_FALSE(result.applied);
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_EQ(doc.source(), R"(<svg></svg>)");
  EXPECT_FALSE(svg.firstChild().has_value());
}

//
// Structural mutation failures at corrupted UTF-8 boundaries.
//

TEST_F(XMLDocumentTests, SetAttributeInsertionWithInvalidUtf8NameFails) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  // Attribute names are serialized verbatim, so a name that is not valid UTF-8 is rejected
  // when the insertion is written back to the source store.
  const std::string invalidName("\x80name", 5);

  ApplySourceEditResult result = doc.setAttribute(rect, XMLQualifiedNameRef(invalidName), "blue");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result,
              DiagnosticReasonContains("Invalid source replacement for attribute insertion"));
  EXPECT_FALSE(rect.hasAttribute(XMLQualifiedNameRef(invalidName)));
  EXPECT_EQ(doc.source(), R"(<svg><rect/></svg>)");
}

TEST_F(XMLDocumentTests, RemoveAttributeAfterSetSourceCannotUseOldRange) {
  XMLDocument doc = ParseDocument(R"(<svg><rect fill="red"/></svg>)");
  XMLNode rect = doc.root().firstChild()->firstChild().value();
  // An old attribute range must not be reused after whole-source replacement, even when
  // its offsets still fit within the new bytes.
  constexpr std::string_view kReplacement = R"(<svg><rect fill="tan"/></svg>)";
  doc.setSource(std::string(kReplacement));

  ApplySourceEditResult result = doc.removeAttribute(rect, "fill");

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Cannot remove attribute without a source range"));
  EXPECT_TRUE(rect.hasAttribute("fill"));
  EXPECT_EQ(doc.source(), kReplacement);
}

TEST_F(XMLDocumentTests, RemoveNodeAfterSetSourceCannotUseOldRange) {
  XMLDocument doc = ParseDocument(R"(<svg><rect/></svg>)");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode rect = svg.firstChild().value();
  // The old node range is invalidated by the replacement, even though its offsets still
  // fall within the new source.
  constexpr std::string_view kReplacement = R"(<svg><circle/></svg>)";
  doc.setSource(std::string(kReplacement));

  ApplySourceEditResult result = doc.removeNode(rect);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("Cannot remove node without a source range"));
  ASSERT_TRUE(svg.firstChild().has_value());
  EXPECT_EQ(*svg.firstChild(), rect);
  EXPECT_EQ(doc.source(), kReplacement);
}

TEST_F(XMLDocumentTests, SetElementTextWithReversedValueRangeUsesCompleteContentRange) {
  XMLDocument doc = ParseDocument(R"(<text>hello</text>)");
  XMLNode text = doc.root().firstChild().value();
  const std::size_t textOffset = doc.source().find("hello");
  ASSERT_NE(textOffset, std::string_view::npos);

  // A reversed range is rejected by setValueLocation, which clears the tracked value range.
  text.setValueLocation(
      SourceRange{FileOffset::Offset(textOffset + 5), FileOffset::Offset(textOffset)});
  EXPECT_THAT(text.getValueLocation(), Eq(std::nullopt));

  // The complete opening/closing boundaries remain valid after the value range is cleared.
  ApplySourceEditResult result = doc.setElementText(text, "world");

  EXPECT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(text.value(), Optional(Eq("world")));
  EXPECT_EQ(doc.source(), R"(<text>world</text>)");
}

//
// Structural source-formatting: indentation detection fallbacks.
//

TEST_F(XMLDocumentTests, InsertNodeIntoUnindentedParentUsesFallbackIndentUnit) {
  XMLDocument doc = ParseDocument("<svg>\n<g/>\n</svg>");
  XMLNode g = ElementChild(doc.root().firstChild().value(), 0);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  // No line in the document is indented, so the detector falls back to two spaces.
  ApplySourceEditResult result = doc.insertNode(g, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n<g>\n  <rect/>\n</g>\n</svg>");
}

TEST_F(XMLDocumentTests, InsertNodeIntoEmptyMultilineParentIndentsPastClosingTag) {
  XMLDocument doc = ParseDocument("<svg>\n  <g>\n  </g>\n</svg>");
  XMLNode g = ElementChild(doc.root().firstChild().value(), 0);
  XMLNode rect = XMLNode::CreateElementNode(doc, "rect");

  // The empty parent has no deeper sibling to copy indentation from, so the child indents one
  // detected unit past the closing tag.
  ApplySourceEditResult result = doc.insertNode(g, rect);

  EXPECT_TRUE(result.applied);
  EXPECT_EQ(doc.source(), "<svg>\n  <g>\n    <rect/>\n  </g>\n</svg>");
}

//
// ReparseScope ostream operator.
//

TEST_F(XMLDocumentTests, ReparseScopeOstreamOutput) {
  EXPECT_THAT(ReparseScope::AttributeValue, ToStringIs("AttributeValue"));
  EXPECT_THAT(ReparseScope::OpeningTag, ToStringIs("OpeningTag"));
  EXPECT_THAT(ReparseScope::TextNode, ToStringIs("TextNode"));
  EXPECT_THAT(ReparseScope::ElementSubtree, ToStringIs("ElementSubtree"));
  EXPECT_THAT(ReparseScope::Document, ToStringIs("Document"));
}

TEST_F(XMLDocumentTests, XMLMutationKindOstreamOutput) {
  EXPECT_THAT(XMLMutation::Kind::AttributeSet, ToStringIs("AttributeSet"));
  EXPECT_THAT(XMLMutation::Kind::AttributeRemoved, ToStringIs("AttributeRemoved"));
  EXPECT_THAT(XMLMutation::Kind::NodeValueChanged, ToStringIs("NodeValueChanged"));
  EXPECT_THAT(XMLMutation::Kind::NodeInserted, ToStringIs("NodeInserted"));
  EXPECT_THAT(XMLMutation::Kind::NodeRemoved, ToStringIs("NodeRemoved"));
  EXPECT_THAT(XMLMutation::Kind::SubtreeReplaced, ToStringIs("SubtreeReplaced"));
  EXPECT_THAT(XMLMutation::Kind::SourceDiagnosticChanged, ToStringIs("SourceDiagnosticChanged"));
}

// The exporter and any other consumer that reproduces a document from the tree has to know
// whether the parser swallowed entity declarations it cannot reproduce. The answer comes from
// the parse, not from scanning the prolog: a `<!DOCTYPE` inside a comment or a processing
// instruction is not a DOCTYPE, and a `[` after a real DOCTYPE is not necessarily its subset.
TEST(XMLDocument, DeclaresDoctypeInternalSubset) {
  EXPECT_TRUE(
      ParseDocument(R"(<!DOCTYPE root [<!ENTITY a "b">]><root/>)", XMLParser::Options::ParseAll())
          .declaresDoctypeInternalSubset());
}

TEST(XMLDocument, DoctypeWithoutInternalSubsetDeclaresNothing) {
  EXPECT_FALSE(ParseDocument(R"(<!DOCTYPE root><root/>)", XMLParser::Options::ParseAll())
                   .declaresDoctypeInternalSubset());
  EXPECT_FALSE(
      ParseDocument(R"(<!DOCTYPE root PUBLIC "-//x//DTD//EN" "http://example.test/x.dtd"><root/>)",
                    XMLParser::Options::ParseAll())
          .declaresDoctypeInternalSubset());

  // A bracket inside a quoted external identifier is part of the literal, not the start of an
  // internal subset.
  EXPECT_FALSE(ParseDocument(R"(<!DOCTYPE svg SYSTEM "schema[v2].dtd"><svg/>)",
                             XMLParser::Options::ParseAll())
                   .declaresDoctypeInternalSubset());
}

TEST(XMLDocument, DocumentWithoutDoctypeDeclaresNothing) {
  EXPECT_FALSE(ParseDocument(R"(<root/>)").declaresDoctypeInternalSubset());
}

TEST(XMLDocument, DoctypeShapedTextOutsideADoctypeDeclaresNothing) {
  EXPECT_FALSE(ParseDocument(R"(<!-- <!DOCTYPE x [<!ENTITY a "b">]> --><root/>)",
                             XMLParser::Options::ParseAll())
                   .declaresDoctypeInternalSubset());
  EXPECT_FALSE(ParseDocument(R"(<?tool <!DOCTYPE x [ ?><root/>)", XMLParser::Options::ParseAll())
                   .declaresDoctypeInternalSubset());
  EXPECT_FALSE(ParseDocument(R"(<root><![CDATA[<!DOCTYPE x [<!ENTITY a "b">]>]]></root>)",
                             XMLParser::Options::ParseAll())
                   .declaresDoctypeInternalSubset());
}

TEST(XMLDocument, SetSourceClearsDeclaredDoctypeInternalSubset) {
  XMLDocument doc =
      ParseDocument(R"(<!DOCTYPE root [<!ENTITY a "b">]><root/>)", XMLParser::Options::ParseAll());
  ASSERT_TRUE(doc.declaresDoctypeInternalSubset());

  // Installing whole new source hands the tree back to a full reparse, which sets the flag
  // again if the new source declares a subset.
  doc.setSource("<root/>", 4096);
  EXPECT_FALSE(doc.declaresDoctypeInternalSubset());
}

namespace {

template <typename Edit>
ApplySourceEditResult RetryAfterAnchorWorkRejection(XMLDocument& doc, std::string_view diagnostic,
                                                    Edit edit) {
  XMLSourceStore* store = doc.sourceStore();
  EXPECT_THAT(store, NotNull());
  if (!store) {
    return {};
  }
  const auto originalLimits = store->resourceLimits();
  const auto initialStats = store->resourceStats();
  EXPECT_GT(initialStats.liveAnchorCount, 0u);
  auto limits = originalLimits;
  limits.maximumAnchorUpdateWorkPerEdit = 0;
  EXPECT_TRUE(store->setResourceLimits(limits));
  const std::string sourceBefore(doc.source());
  const std::string treeBefore = WriteXmlNode(doc.root()).value();
  const auto versionBefore = doc.sourceVersion();

  const ApplySourceEditResult rejected = edit();
  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains(diagnostic));
  EXPECT_THAT(rejected.sourceDeltas, IsEmpty());
  EXPECT_THAT(rejected.mutations, IsEmpty());
  EXPECT_EQ(doc.source(), sourceBefore);
  EXPECT_EQ(WriteXmlNode(doc.root()).value(), treeBefore);
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
  const auto rejectedStats = store->resourceStats();
  EXPECT_EQ(rejectedStats.liveAnchorCount, initialStats.liveAnchorCount);
  EXPECT_EQ(rejectedStats.totalCreatedAnchors, initialStats.totalCreatedAnchors);
  EXPECT_EQ(rejectedStats.totalRetiredAnchors, initialStats.totalRetiredAnchors);
  EXPECT_EQ(rejectedStats.totalAnchorUpdateWork, initialStats.totalAnchorUpdateWork);
  EXPECT_EQ(rejectedStats.anchorUpdateWorkRejections, initialStats.anchorUpdateWorkRejections + 1);

  EXPECT_TRUE(store->setResourceLimits(originalLimits));
  ApplySourceEditResult recovered = edit();
  EXPECT_TRUE(recovered.applied);
  EXPECT_THAT(recovered.diagnostic, Eq(std::nullopt));
  EXPECT_GT(doc.sourceVersion(), versionBefore);
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
  return recovered;
}

}  // namespace

TEST_F(XMLDocumentTests, AttributeValueEditRetriesAfterAnchorWorkRejection) {
  XMLDocument doc = ParseDocument(R"(<root label='old' keep="yes"/>)");
  XMLNode root = *doc.root().firstChild();
  const auto location = root.getAttributeSourceLocation("label");
  const auto result = RetryAfterAnchorWorkRejection(doc, "attribute value", [&] {
    const auto edited = doc.setAttribute(root, "label", "new & 'quoted'");
    if (!edited.applied) {
      EXPECT_THAT(root.getAttribute("label"), Optional(Eq("old")));
      const auto rejectedLocation = root.getAttributeSourceLocation("label");
      EXPECT_TRUE(rejectedLocation.has_value());
      if (location && rejectedLocation) {
        EXPECT_EQ(rejectedLocation->fullRange, location->fullRange);
        EXPECT_EQ(rejectedLocation->valueRange, location->valueRange);
        EXPECT_EQ(rejectedLocation->quote, location->quote);
      }
    }
    return edited;
  });
  EXPECT_EQ(doc.source(), R"(<root label='new &amp; &apos;quoted&apos;' keep="yes"/>)");
  EXPECT_THAT(root.getAttribute("label"), Optional(Eq("new & 'quoted'")));
  EXPECT_THAT(root.getAttribute("keep"), Optional(Eq("yes")));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::AttributeSet));
  ASSERT_EQ(result.sourceDeltas.size(), 1u);
}

TEST_F(XMLDocumentTests, AttributeInsertionRetriesAfterAnchorWorkRejection) {
  XMLDocument doc = ParseDocument("<root/>");
  XMLNode root = *doc.root().firstChild();
  const auto result = RetryAfterAnchorWorkRejection(doc, "attribute insertion", [&] {
    const auto edited = doc.setAttribute(root, "label", "a & b");
    if (!edited.applied) {
      EXPECT_FALSE(root.hasAttribute("label"));
    }
    return edited;
  });
  EXPECT_EQ(doc.source(), R"(<root label="a &amp; b"/>)");
  EXPECT_THAT(root.getAttribute("label"), Optional(Eq("a & b")));
  EXPECT_THAT(root.getAttributeSourceLocation("label"), testing::Ne(std::nullopt));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::AttributeSet));
}

TEST_F(XMLDocumentTests, AttributeRemovalRetriesAfterAnchorWorkRejection) {
  XMLDocument doc = ParseDocument(R"(<root label="old" keep="yes"/>)");
  XMLNode root = *doc.root().firstChild();
  const auto result = RetryAfterAnchorWorkRejection(
      doc, "attribute removal", [&] { return doc.removeAttribute(root, "label"); });
  EXPECT_EQ(doc.source(), R"(<root keep="yes"/>)");
  EXPECT_FALSE(root.hasAttribute("label"));
  EXPECT_THAT(root.getAttribute("keep"), Optional(Eq("yes")));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::AttributeRemoved));
}

TEST_F(XMLDocumentTests, SubtreeRemovalRetriesAfterAnchorWorkRejection) {
  XMLDocument doc = ParseDocument("<root><branch><leaf/></branch><keep/></root>");
  XMLNode root = *doc.root().firstChild();
  XMLNode branch = *root.firstChild();
  XMLNode leaf = *branch.firstChild();
  const auto result = RetryAfterAnchorWorkRejection(doc, "node removal", [&] {
    const auto edited = doc.removeNode(branch);
    if (!edited.applied) {
      EXPECT_THAT(root.firstChild(), Optional(Eq(branch)));
      EXPECT_THAT(leaf.parentElement(), Optional(Eq(branch)));
      EXPECT_TRUE(leaf.getNodeLocation().has_value());
    }
    return edited;
  });
  EXPECT_EQ(doc.source(), "<root><keep/></root>");
  EXPECT_THAT(branch.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(branch.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(leaf.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(branch.firstChild(), Optional(Eq(leaf)));
  EXPECT_EQ(root.firstChild()->tagName(), XMLQualifiedNameRef("keep"));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved));
}

TEST_F(XMLDocumentTests, ExistingTextRetriesAfterAnchorWorkRejection) {
  XMLDocument doc = ParseDocument("<text>old</text>");
  XMLNode text = *doc.root().firstChild();
  const auto result = RetryAfterAnchorWorkRejection(
      doc, "text content", [&] { return doc.setElementText(text, "new & <text>"); });
  EXPECT_EQ(doc.source(), "<text>new &amp; &lt;text&gt;</text>");
  EXPECT_THAT(text.value(), Optional(Eq("new & <text>")));
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeValueChanged));
}

TEST_F(XMLDocumentTests, EmptyElementTextRetriesAfterAnchorWorkRejection) {
  for (std::string_view source : {"<text/>", "<text></text>"}) {
    SCOPED_TRACE(source);
    XMLDocument doc = ParseDocument(source);
    XMLNode text = *doc.root().firstChild();
    const auto result = RetryAfterAnchorWorkRejection(
        doc, "text content", [&] { return doc.setElementText(text, "hello"); });
    EXPECT_EQ(doc.source(), "<text>hello</text>");
    EXPECT_THAT(text.value(), Optional(Eq("hello")));
    ASSERT_TRUE(text.getValueLocation().has_value());
    ExpectSourceRangeOffsets(*text.getValueLocation(), 6, 11);
    EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeValueChanged));
  }
}

TEST_F(XMLDocumentTests, NodeInsertionRetriesAfterAnchorWorkRejection) {
  XMLDocument doc = ParseDocument("<root/>");
  XMLNode root = *doc.root().firstChild();
  XMLNode branch = XMLNode::CreateElementNode(doc, "branch");
  XMLNode leaf = XMLNode::CreateElementNode(doc, "leaf");
  branch.appendChild(leaf);
  const auto result = RetryAfterAnchorWorkRejection(doc, "node insertion",
                                                    [&] { return doc.insertNode(root, branch); });
  EXPECT_EQ(doc.source(), "<root><branch><leaf/></branch></root>");
  EXPECT_THAT(root.firstChild(), Optional(Eq(branch)));
  EXPECT_THAT(branch.firstChild(), Optional(Eq(leaf)));
  EXPECT_TRUE(branch.getNodeLocation().has_value());
  EXPECT_TRUE(leaf.getNodeLocation().has_value());
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeInserted));
}

TEST_F(XMLDocumentTests, NodeMovesInBothDirectionsRetryAfterAnchorWorkRejection) {
  for (bool forward : {false, true}) {
    SCOPED_TRACE(forward);
    XMLDocument doc =
        ParseDocument(forward ? "<root><move/><host/></root>" : "<root><host/><move/></root>");
    XMLNode root = *doc.root().firstChild();
    XMLNode moved = ElementChild(root, forward ? 0 : 1);
    XMLNode host = ElementChild(root, forward ? 1 : 0);
    const auto result = RetryAfterAnchorWorkRejection(
        doc, forward ? "source removal for node move" : "source replacement for node move", [&] {
          const auto edited = doc.insertNode(host, moved);
          if (!edited.applied) {
            EXPECT_THAT(moved.parentElement(), Optional(Eq(root)));
            EXPECT_FALSE(host.firstChild().has_value());
          }
          return edited;
        });
    EXPECT_EQ(doc.source(), "<root><host><move/></host></root>");
    EXPECT_THAT(moved.parentElement(), Optional(Eq(host)));
    EXPECT_THAT(host.firstChild(), Optional(Eq(moved)));
    EXPECT_EQ(result.sourceDeltas.size(), 2u);
    EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeRemoved,
                                                            XMLMutation::Kind::NodeInserted));
  }
}

TEST_F(XMLDocumentTests, SourceCapacityRejectsGrowthButAllowsExactFitAndShrinking) {
  XMLDocument doc = ParseDocument(R"(<root label="old"/>)");
  XMLNode root = *doc.root().firstChild();
  auto limits = doc.sourceStore()->resourceLimits();
  limits.maximumSourceSize = doc.source().size();
  ASSERT_TRUE(doc.sourceStore()->setResourceLimits(limits));
  const auto version = doc.sourceVersion();
  const auto rejected = doc.setAttribute(root, "label", "longer");
  EXPECT_FALSE(rejected.applied);
  EXPECT_THAT(rejected, DiagnosticReasonContains("attribute value"));
  EXPECT_THAT(rejected.sourceDeltas, IsEmpty());
  EXPECT_THAT(rejected.mutations, IsEmpty());
  EXPECT_EQ(doc.sourceVersion(), version);
  EXPECT_EQ(doc.source(), R"(<root label="old"/>)");
  EXPECT_THAT(root.getAttribute("label"), Optional(Eq("old")));
  EXPECT_TRUE(doc.setAttribute(root, "label", "new").applied);
  EXPECT_EQ(doc.source().size(), limits.maximumSourceSize);
  EXPECT_THAT(root.getAttribute("label"), Optional(Eq("new")));
  EXPECT_TRUE(doc.removeAttribute(root, "label").applied);
  EXPECT_EQ(doc.source(), "<root/>");
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, InsertNodeReconcilesAdjacentPublicDataChildrenIntoTextValue) {
  XMLDocument doc = ParseDocument("<root/>");
  XMLNode root = *doc.root().firstChild();
  XMLNode text = XMLNode::CreateElementNode(doc, "text");
  XMLNode first = XMLNode::CreateDataNode(doc, "a & ");
  XMLNode second = XMLNode::CreateDataNode(doc, "b");
  text.appendChild(first);
  text.appendChild(second);

  const auto result = doc.insertNode(root, text);

  ASSERT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), "<root><text>a &amp; b</text></root>");
  EXPECT_THAT(root.firstChild(), Optional(Eq(text)));
  EXPECT_THAT(text.value(), Optional(Eq("a & b")));
  ASSERT_TRUE(text.firstChild().has_value());
  EXPECT_EQ(text.firstChild()->type(), XMLNode::Type::Data);
  EXPECT_THAT(text.firstChild()->value(), Optional(Eq("a & b")));
  EXPECT_FALSE(text.firstChild()->nextSibling().has_value());
  EXPECT_THAT(first.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(second.parentElement(), Eq(std::nullopt));
  ASSERT_TRUE(text.getValueLocation().has_value());
  const auto range = *text.getValueLocation();
  ASSERT_TRUE(range.start.offset.has_value());
  ASSERT_TRUE(range.end.offset.has_value());
  EXPECT_EQ(doc.source().substr(*range.start.offset, *range.end.offset - *range.start.offset),
            "a &amp; b");
  EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::NodeInserted));
}

TEST_F(XMLDocumentTests, ForwardMoveCapacityFailureReportsOnlyCommittedRemoval) {
  constexpr std::string_view kSource = "<root>\n  <move/>\n  <host/>\n</root>";
  XMLDocument doc = ParseDocument(kSource);
  XMLNode root = *doc.root().firstChild();
  XMLNode moved = ElementChild(root, 0);
  XMLNode host = ElementChild(root, 1);
  const std::string treeBefore = WriteXmlNode(root).value();
  const auto versionBefore = doc.sourceVersion();
  auto limits = doc.sourceStore()->resourceLimits();
  limits.maximumSourceSize = kSource.size();
  ASSERT_TRUE(doc.sourceStore()->setResourceLimits(limits));

  const auto result = doc.insertNode(host, moved);

  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("source replacement for node move"));
  ASSERT_EQ(result.sourceDeltas.size(), 1u);
  EXPECT_EQ(result.sourceDeltas.front().offset, 6u);
  EXPECT_EQ(result.sourceDeltas.front().removedLength, 10u);
  EXPECT_EQ(result.sourceDeltas.front().insertedLength, 0u);
  EXPECT_EQ(doc.sourceVersion(), versionBefore + 1);
  EXPECT_EQ(doc.source(), "<root>\n  <host/>\n</root>");
  EXPECT_EQ(WriteXmlNode(root).value(), treeBefore);
  EXPECT_THAT(moved.parentElement(), Optional(Eq(root)));
  EXPECT_FALSE(host.firstChild().has_value());
  EXPECT_THAT(MutationKinds(result),
              testing::ElementsAre(XMLMutation::Kind::SourceDiagnosticChanged));
  EXPECT_TRUE(doc.sourceDiagnostic().has_value());

  // Restore the retained last-valid source through a full public reparse. Whole-document
  // recovery is the caller's responsibility, rather than a narrow incremental edit.
  doc = ParseDocument(kSource);
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
  root = *doc.root().firstChild();
  moved = ElementChild(root, 0);
  host = ElementChild(root, 1);
  const auto retry = doc.insertNode(host, moved);
  ASSERT_TRUE(retry.applied);
  EXPECT_THAT(retry.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(moved.parentElement(), Optional(Eq(host)));
  EXPECT_EQ(ElementChild(host, 0), moved);
  EXPECT_THAT(XMLParser::Parse(doc.source()), NoParseError());
}

TEST_F(XMLDocumentTests, SubtreeLocalDepthOverflowRejectsBeforeSourceCommit) {
  XMLParser::Options options;
  options.maxNestingDepth = 3;
  XMLDocument doc = ParseDocument("<root><host/></root>", options);
  const auto versionBefore = doc.sourceVersion();
  const auto result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(6), FileOffset::Offset(13)},
      .replacement = "<host><a><b><c/></b></a></host>",
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("tree-depth limit"));
  EXPECT_THAT(result.sourceDeltas, IsEmpty());
  EXPECT_THAT(result.mutations, IsEmpty());
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_EQ(doc.source(), "<root><host/></root>");
  EXPECT_FALSE(doc.root().firstChild()->firstChild()->firstChild().has_value());
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
  const auto accepted = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(6), FileOffset::Offset(13)},
      .replacement = "<host><a/></host>",
      .sourceVersion = versionBefore,
  });
  ASSERT_TRUE(accepted.applied);
  EXPECT_THAT(accepted.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), "<root><host><a/></host></root>");
}

TEST_F(XMLDocumentTests, OpeningTagLocalAttributeOverflowRejectsBeforeSourceCommit) {
  XMLParser::Options options;
  options.maxTotalAttributes = 2;
  XMLDocument doc = ParseDocument("<root/>", options);
  const auto versionBefore = doc.sourceVersion();
  const auto result = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(5)},
      .replacement = R"( a="1" b="2" c="3")",
      .sourceVersion = versionBefore,
  });
  EXPECT_FALSE(result.applied);
  EXPECT_THAT(result, DiagnosticReasonContains("total-attribute limit"));
  EXPECT_THAT(result.sourceDeltas, IsEmpty());
  EXPECT_THAT(result.mutations, IsEmpty());
  EXPECT_EQ(doc.sourceVersion(), versionBefore);
  EXPECT_EQ(doc.source(), "<root/>");
  EXPECT_TRUE(doc.root().firstChild()->attributes().empty());
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
  const auto accepted = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(5), FileOffset::Offset(5)},
      .replacement = R"( a="1" b="2")",
      .sourceVersion = versionBefore,
  });
  ASSERT_TRUE(accepted.applied);
  EXPECT_THAT(accepted.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(doc.root().firstChild()->getAttribute("a"), Optional(Eq("1")));
  EXPECT_THAT(doc.root().firstChild()->getAttribute("b"), Optional(Eq("2")));
}

TEST_F(XMLDocumentTests, RemoveNodesBatchesRemovalsAndDeduplicatesAncestors) {
  XMLDocument doc = ParseDocument("<svg><a/><g><child/></g><b/><c/></svg>");
  const XMLNode svg = *doc.root().firstChild();
  const XMLNode a = *svg.firstChild();
  const XMLNode g = *a.nextSibling();
  const XMLNode child = *g.firstChild();
  const XMLNode b = *g.nextSibling();
  const XMLNode c = *b.nextSibling();

  const std::uint64_t versionBefore = doc.sourceVersion();
  const std::size_t anchorsBefore = doc.sourceStore()->resourceStats().liveAnchorCount;

  // Include root (filtered), duplicate `b` (filtered), and `child` covered by `g` (filtered).
  const std::vector<XMLNode> toRemove = {doc.root(), b, child, g, b};
  const ApplySourceEditResult result = doc.removeNodes(toRemove);

  ASSERT_TRUE(result.applied);
  EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), "<svg><a/><c/></svg>");
  EXPECT_EQ(doc.sourceVersion(), versionBefore + 1);
  EXPECT_EQ(doc.sourceStore()->resourceStats().lastAnchorUpdateWork, anchorsBefore);
  EXPECT_EQ(result.sourceDeltas.size(), 2u);
  EXPECT_EQ(result.mutations.size(), 2u);

  EXPECT_THAT(g.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(b.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(g.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(child.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(b.getNodeLocation(), Eq(std::nullopt));
  EXPECT_THAT(svg.firstChild(), Optional(Eq(a)));
  EXPECT_THAT(a.nextSibling(), Optional(Eq(c)));
  EXPECT_THAT(c.nextSibling(), Eq(std::nullopt));

  // Passing an already-detached node or a descendant of a detached subtree alongside an attached
  // node skips the detached entries and still removes the attached node cleanly.
  const ApplySourceEditResult detachedBatch = doc.removeNodes(std::vector<XMLNode>{b, child, a});
  ASSERT_TRUE(detachedBatch.applied);
  EXPECT_THAT(detachedBatch.diagnostic, Eq(std::nullopt));
  EXPECT_EQ(doc.source(), "<svg><c/></svg>");
  EXPECT_THAT(a.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(svg.firstChild(), Optional(Eq(c)));
}

/// Replace the first \p needle in \p doc's source with \p replacement.
ApplySourceEditResult ReplaceFirst(XMLDocument& doc, std::string_view needle,
                                   std::string_view replacement) {
  const std::size_t start = doc.source().find(needle);
  EXPECT_NE(start, std::string_view::npos) << needle;
  return doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + needle.size())},
      .replacement = replacement,
      .sourceVersion = doc.sourceVersion(),
  });
}

/// Insert \p text in front of the first \p needle in \p doc's source.
ApplySourceEditResult InsertBefore(XMLDocument& doc, std::string_view needle,
                                   std::string_view text) {
  const std::size_t start = doc.source().find(needle);
  EXPECT_NE(start, std::string_view::npos) << needle;
  return doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start)},
      .replacement = text,
      .sourceVersion = doc.sourceVersion(),
  });
}

/// Kind, tag, value and entity of \p node, for test failure messages.
std::string DescribeNode(const XMLNode& node) {
  std::string description = testing::PrintToString(node.type());
  if (node.type() == XMLNode::Type::Element) {
    description += " <" + node.tagName().toString() + ">";
    if (const std::optional<RcString> name = node.getAttribute("n")) {
      description += " n=" + name->str();
    }
  }
  if (const std::optional<RcString> value = node.value()) {
    description += " \"" + value->str() + "\"";
  }
  return description + " (entity " +
         std::to_string(entt::to_integral(node.entityHandle().entity())) + ")";
}

/// Matches the same document node as \p expected, not one that only looks like it.
MATCHER_P(IsNode, expected,
          std::string(negation ? "is not" : "is") + " the node " + DescribeNode(expected)) {
  *result_listener << "which is " << DescribeNode(arg);
  return arg == expected;
}

/// The `n` attributes of \p named, in order.
std::vector<std::string> Names(const std::map<std::string, XMLNode>& named) {
  std::vector<std::string> names;
  for (const auto& [name, node] : named) {
    names.push_back(name);
  }
  return names;
}

/// Every attached element with an `n` attribute, keyed by that attribute's value.
std::map<std::string, XMLNode> NamedElements(const XMLDocument& doc) {
  std::map<std::string, XMLNode> named;
  std::vector<XMLNode> pending{doc.root()};
  while (!pending.empty()) {
    const XMLNode node = pending.back();
    pending.pop_back();
    if (node.type() == XMLNode::Type::Element) {
      if (const std::optional<RcString> name = node.getAttribute("n")) {
        named.emplace(name->str(), node);
      }
    }
    for (std::optional<XMLNode> child = node.firstChild(); child; child = child->nextSibling()) {
      pending.push_back(*child);
    }
  }
  return named;
}

// A source edit that adds, removes or replaces children keeps the node of every sibling that it
// does not touch, with or without an id, and gives new elements new nodes.
TEST_F(XMLDocumentTests, ApplySourceEditKeepsUntouchedNodes) {
  struct Case {
    std::string_view name;
    std::string_view source;
    std::string_view needle;
    std::string_view replacement;
    std::vector<std::string> kept;     //!< `n` of the elements that keep their node.
    std::vector<std::string> created;  //!< `n` of the elements that get a new node.
  };
  const std::vector<Case> cases = {
      {"delete a sibling",
       R"(<svg><r n="a"/><r n="b"/><r n="c"/></svg>)",
       R"(<r n="b"/>)",
       "",
       {"a", "c"},
       {}},
      {"same tag and length",
       R"(<svg><r n="a"/><r n="b"/></svg>)",
       R"(<r n="a"/>)",
       R"(<r n="x"/>)",
       {"b"},
       {"x"}},
      {"swap",
       R"(<svg><r n="a"/><r n="b"/><r n="c"/></svg>)",
       R"(<r n="a"/><r n="b"/>)",
       R"(<r n="b"/><r n="a"/>)",
       {"c"},
       {"a", "b"}},
      {"indented children",
       "<svg>\n  <r n=\"a\"/>\n  <r n=\"b\"/>\n  <r n=\"c\"/>\n</svg>",
       "<r n=\"b\"/>",
       "<r n=\"x\"/>\n  <r n=\"y\"/>",
       {"a", "c"},
       {"x", "y"}},
      {"nested children",
       R"(<svg><r/><g n="g"><h n="h"><r n="a"/></h></g></svg>)",
       "<r/>",
       R"(<r n="new"/><r/>)",
       {"g", "h", "a"},
       {"new"}},
      {"inside a nested parent",
       R"(<svg><g n="g"><r n="a"/><x/><r n="b"/></g></svg>)",
       "<x/>",
       "",
       {"g", "a", "b"},
       {}},
      {"touched parent with an id",
       R"(<svg><g id="g" n="g"><x/><r n="a"/></g><r n="b"/></svg>)",
       R"(n="g"><x/>)",
       R"(n="g">)",
       {"g", "a", "b"},
       {}},
      {"touched parent without an id",
       R"(<svg><g k="1" n="g"><x/><r n="a"/></g><r n="b"/></svg>)",
       R"(k="1" n="g"><x/>)",
       R"(k="2" n="g">)",
       {"b"},
       {"g", "a"}},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    XMLDocument doc = ParseDocument(testCase.source);
    const std::map<std::string, XMLNode> before = NamedElements(doc);

    const ApplySourceEditResult result = ReplaceFirst(doc, testCase.needle, testCase.replacement);

    ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
    const std::map<std::string, XMLNode> after = NamedElements(doc);
    std::vector<std::string> expectedNames = testCase.kept;
    expectedNames.insert(expectedNames.end(), testCase.created.begin(), testCase.created.end());
    ASSERT_THAT(Names(after), testing::UnorderedElementsAreArray(expectedNames));
    for (const std::string& name : testCase.kept) {
      SCOPED_TRACE(name);
      EXPECT_THAT(after.at(name), IsNode(before.at(name)));
      const std::optional<SourceRange> location = after.at(name).getNodeLocation();
      ASSERT_THAT(location, testing::Ne(std::nullopt));
      EXPECT_THAT(doc.source().substr(*location->start.offset),
                  testing::StartsWith("<" + after.at(name).tagName().toString()));
    }
    for (const std::string& name : testCase.created) {
      SCOPED_TRACE(name);
      for (const auto& [oldName, oldNode] : before) {
        EXPECT_THAT(after.at(name), testing::Not(IsNode(oldNode)));
      }
    }
  }
}

// A pure insertion between children keeps all of them, including text and comments. An insertion at
// the start of a text node is not covered: it is an edit of that text.
TEST_F(XMLDocumentTests, ApplySourceEditInsertionKeepsEveryExistingChild) {
  constexpr std::string_view kSource = R"(<svg><r n="a"/>text<!--c--><r n="b"/></svg>)";
  XMLParser::Options options;
  options.parseComments = true;
  for (const std::string_view before : {R"(<r n="a"/>)", "<!--c-->", R"(<r n="b"/>)", "</svg>"}) {
    SCOPED_TRACE(before);
    XMLDocument doc = ParseDocument(kSource, options);
    const XMLNode svg = doc.root().firstChild().value();
    std::vector<XMLNode> oldChildren;
    std::vector<XMLNode::Type> oldTypes;
    std::vector<testing::Matcher<const XMLNode&>> areOldChildren;
    for (std::optional<XMLNode> child = svg.firstChild(); child; child = child->nextSibling()) {
      oldChildren.push_back(*child);
      oldTypes.push_back(child->type());
      areOldChildren.push_back(IsNode(*child));
    }
    ASSERT_THAT(oldTypes, testing::ElementsAre(XMLNode::Type::Element, XMLNode::Type::Data,
                                               XMLNode::Type::Comment, XMLNode::Type::Element));

    const ApplySourceEditResult result = InsertBefore(doc, before, R"(<r n="new"/>)");

    ASSERT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_THAT(MutationKinds(result), testing::ElementsAre(XMLMutation::Kind::SubtreeReplaced,
                                                            XMLMutation::Kind::NodeInserted));
    std::vector<XMLNode> remaining;
    for (std::optional<XMLNode> child = svg.firstChild(); child; child = child->nextSibling()) {
      if (child->type() != XMLNode::Type::Element || child->getAttribute("n") != RcString("new")) {
        remaining.push_back(*child);
      }
    }
    EXPECT_THAT(remaining, testing::ElementsAreArray(areOldChildren));
    EXPECT_THAT(oldChildren[1].value(), Optional(Eq("text")));
    EXPECT_THAT(oldChildren[2].value(), Optional(Eq("c")));
  }
}

// An element that repeats an existing id does not take over the existing element's node, even when
// it comes first.
TEST_F(XMLDocumentTests, ApplySourceEditDuplicateIdInsertedFirstKeepsOriginalNode) {
  XMLDocument doc = ParseDocument(R"(<svg><r id="d" n="old"/></svg>)");
  const XMLNode original = NamedElements(doc).at("old");

  const ApplySourceEditResult inserted = InsertBefore(doc, "<r", R"(<r id="d" n="new"/>)");

  ASSERT_THAT(inserted.diagnostic, Eq(std::nullopt));
  const std::map<std::string, XMLNode> after = NamedElements(doc);
  ASSERT_THAT(Names(after), testing::ElementsAre("new", "old"));
  EXPECT_THAT(after.at("old"), IsNode(original));
  EXPECT_THAT(after.at("new"), testing::Not(IsNode(original)));
  EXPECT_THAT(original.previousSibling(), Optional(IsNode(after.at("new"))));
}

// An element typed one byte at a time leaves the source malformed until its last byte. Siblings
// still keep their nodes once it parses.
TEST_F(XMLDocumentTests, ApplySourceEditTypedElementKeepsSiblings) {
  XMLDocument doc = ParseDocument(R"(<svg><r n="a"/><r n="b"/></svg>)");
  const std::map<std::string, XMLNode> before = NamedElements(doc);
  std::optional<ParseDiagnostic> diagnostic;
  for (const char ch : std::string_view(R"(<r n="new"/>)")) {
    diagnostic = InsertBefore(doc, R"(<r n="a"/>)", std::string_view(&ch, 1)).diagnostic;
  }

  EXPECT_THAT(diagnostic, Eq(std::nullopt));
  const std::map<std::string, XMLNode> after = NamedElements(doc);
  ASSERT_THAT(Names(after), testing::ElementsAre("a", "b", "new"));
  EXPECT_THAT(after.at("a"), IsNode(before.at("a")));
  EXPECT_THAT(after.at("b"), IsNode(before.at("b")));
}

// A sibling deleted while the parent does not parse leaves its node behind with an empty range.
// That node does not get in the way of the next sibling.
TEST_F(XMLDocumentTests, ApplySourceEditKeepsSiblingOfElementDeletedInMalformedParent) {
  XMLDocument doc = ParseDocument(R"(<svg><r n="a"/><r n="b"/></svg>)");
  const XMLNode kept = NamedElements(doc).at("b");
  ASSERT_THAT(InsertBefore(doc, "</svg>", "<%").diagnostic, testing::Ne(std::nullopt));
  ASSERT_THAT(ReplaceFirst(doc, R"(<r n="a"/>)", "").diagnostic, testing::Ne(std::nullopt));

  ASSERT_THAT(ReplaceFirst(doc, "<%", "").diagnostic, Eq(std::nullopt));

  const std::map<std::string, XMLNode> after = NamedElements(doc);
  ASSERT_THAT(Names(after), testing::ElementsAre("b"));
  EXPECT_THAT(after.at("b"), IsNode(kept));
}

// Kept children need no new nodes or attributes, so the limits count only what the edit adds.
TEST_F(XMLDocumentTests, ApplySourceEditLimitsCountOnlyAddedNodes) {
  constexpr std::string_view kSource = R"(<svg><r n="a"/><r n="b"/></svg>)";
  for (const bool limitNodes : {true, false}) {
    SCOPED_TRACE(limitNodes ? "nodes" : "attributes");
    XMLParser::Options options;
    if (limitNodes) {
      options.maxElements = 4;
    } else {
      options.maxTotalAttributes = 3;
    }
    XMLDocument doc = ParseDocument(kSource, options);

    const ApplySourceEditResult accepted = InsertBefore(doc, "</svg>", R"(<r n="c"/>)");
    EXPECT_THAT(accepted, WasApplied());
    EXPECT_THAT(accepted.diagnostic, Eq(std::nullopt));
    const std::string source(doc.source());

    const ApplySourceEditResult refused = InsertBefore(doc, "</svg>", R"(<r n="d"/>)");
    EXPECT_THAT(refused, testing::Not(WasApplied()));
    EXPECT_THAT(refused,
                DiagnosticReasonContains(limitNodes ? "tree-node limit" : "total-attribute limit"));
    EXPECT_EQ(doc.source(), source);
  }
}

namespace {

void AppendRanges(const XMLNode& node, std::vector<std::string>& out) {
  const auto text = [](const std::optional<SourceRange>& range) {
    return range ? std::to_string(range->start.offset.value()) + "-" +
                       std::to_string(range->end.offset.value())
                 : std::string("none");
  };
  std::string line = std::string(std::string_view(node.tagName().name)) + "[" +
                     std::to_string(static_cast<int>(node.type())) + "] " +
                     text(node.getNodeLocation()) + " value " + text(node.getValueLocation());
  for (const XMLQualifiedNameRef& name : node.attributes()) {
    const std::optional<XMLAttributeSourceLocation> location =
        node.getAttributeSourceLocation(name);
    line +=
        " " + std::string(std::string_view(name.name)) + " " +
        (location ? text(location->fullRange) + " value " + text(location->valueRange) : "none");
  }
  out.push_back(line);
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    AppendRanges(*child, out);
  }
}

/// Source ranges of all nodes and attributes below \p document's root.
std::vector<std::string> AllRanges(const XMLDocument& document) {
  std::vector<std::string> result;
  AppendRanges(document.root(), result);
  return result;
}

/// Expect the ranges that a fresh parse of the document's current source gives.
void ExpectRangesOfFreshParse(const XMLDocument& document) {
  const XMLDocument fresh = ParseDocument(document.source());
  EXPECT_THAT(AllRanges(document), testing::ElementsAreArray(AllRanges(fresh)));
}

MATCHER(HasNoDiagnostic, "") {
  if (arg.diagnostic.has_value()) {
    *result_listener << "which has the diagnostic " << *arg.diagnostic;
  }
  return !arg.diagnostic.has_value();
}

/// The first element child of the document element.
XMLNode FirstElement(const XMLDocument& document) {
  return ElementChild(document.root().firstChild().value(), 0);
}

std::vector<XMLNode> Children(const XMLNode& node) {
  std::vector<XMLNode> result;
  for (auto child = node.firstChild(); child; child = child->nextSibling()) {
    result.push_back(*child);
  }
  return result;
}

class XMLDocumentInsertionRangeTest : public testing::TestWithParam<const char*> {};

}  // namespace

// Inserts one or two elements at every position of the content.
TEST_P(XMLDocumentInsertionRangeTest, MatchesFreshParse) {
  const std::string source = "<r><q k=\"v\">" + std::string(GetParam()) + "</q><z/></r>";
  const std::size_t count = Children(FirstElement(ParseDocument(source))).size();
  for (std::size_t position = 0; position <= count; ++position) {
    for (const bool twice : {false, true}) {
      SCOPED_TRACE(testing::Message() << "position " << position << (twice ? " twice" : ""));
      XMLDocument document = ParseDocument(source);
      XMLNode parent = FirstElement(document);
      const std::vector<XMLNode> children = Children(parent);
      const std::vector<std::string> before = AllRanges(document);
      std::optional<XMLNode> reference;
      if (position < count) {
        reference = children[position];
      }

      std::vector<XMLDocument::NodeInsertion> insertions;
      for (int i = 0; i < (twice ? 2 : 1); ++i) {
        XMLNode node = XMLNode::CreateElementNode(document, "n");
        node.setAttribute("x", "1");
        const ApplySourceEditResult inserted = document.insertNode(parent, node, reference);
        ASSERT_THAT(inserted, HasNoDiagnostic());
        insertions.push_back({node, inserted.sourceDeltas.front()});
        ExpectRangesOfFreshParse(document);
      }

      EXPECT_THAT(document.revertNodeInsertions(insertions), HasNoDiagnostic());
      EXPECT_THAT(document.source(), Eq(source));
      EXPECT_THAT(AllRanges(document), testing::ElementsAreArray(before));
    }
  }
}

TEST_P(XMLDocumentInsertionRangeTest, InsertedNodeCanBeEditedAndStays) {
  const std::string source = "<r><q k=\"v\">" + std::string(GetParam()) + "</q><z/></r>";
  const std::size_t count = Children(FirstElement(ParseDocument(source))).size();
  for (std::size_t position = 0; position <= count; ++position) {
    SCOPED_TRACE(testing::Message() << "position " << position);
    XMLDocument document = ParseDocument(source);
    XMLNode parent = FirstElement(document);
    const std::vector<XMLNode> children = Children(parent);
    XMLNode node = XMLNode::CreateElementNode(document, "n");
    node.setAttribute("x", "1");
    ASSERT_THAT(document.insertNode(
                    parent, node,
                    position < count ? std::optional<XMLNode>(children[position]) : std::nullopt),
                HasNoDiagnostic());

    EXPECT_THAT(ReplaceFirst(document, "x=\"1\"", "x=\"2\""), HasNoDiagnostic());
    EXPECT_THAT(node.getAttribute("x"), Optional(RcString("2")));

    // The parent has a child element, so only its text is replaced.
    EXPECT_THAT(document.setElementText(parent, "new"), HasNoDiagnostic());
    EXPECT_THAT(document.source(), testing::HasSubstr("<n x=\"2\"/>"));
  }
}

INSTANTIATE_TEST_SUITE_P(Contents, XMLDocumentInsertionRangeTest,
                         testing::Values("", "ab", "&amp;", "a&lt;b", "<![CDATA[t]]>", "<!--c-->",
                                         "<?p d?>", "<e/>", "<e></e>", "a<e/>b", "a<e/>", "<e/>b",
                                         "a<![CDATA[t]]>b", "a<!--c-->b", " ", "a <e/> b"));

/// Expect the ranges of \p parent's children to be in order, inside the parent and not overlapping.
void ExpectOrderedChildRanges(const XMLNode& parent) {
  std::size_t end = parent.getOpeningTagLocation().value().end.offset.value();
  for (const XMLNode& child : Children(parent)) {
    if (const std::optional<SourceRange> range = child.getNodeLocation()) {
      EXPECT_THAT(range->start.offset, Optional(testing::Ge(end)));
      EXPECT_THAT(range->end.offset, Optional(testing::Ge(range->start.offset.value())));
      end = range->end.offset.value();
    }
  }
  EXPECT_THAT(parent.getClosingTagLocation().value().start.offset, Optional(testing::Ge(end)));
}

// Neighbors that a fresh parse does not create: a second text node, an empty one, and nodes that
// are only in the tree.
TEST(XMLDocument, NodeInsertedNextToUnusualNeighborsStaysOutOfTheText) {
  using Prepare = void (*)(XMLDocument&, XMLNode);
  /// All views refer to string literals.
  struct TestCase {
    std::string_view description;
    std::string_view content;
    Prepare prepare;
  };
  const Prepare removeElement = [](XMLDocument& document, XMLNode parent) {
    ASSERT_THAT(document.removeNode(ElementChild(parent, 0)), HasNoDiagnostic());
  };
  const Prepare addEmptyText = [](XMLDocument& document, XMLNode parent) {
    XMLNode text = XMLNode::CreateDataNode(document, "");
    const FileOffset offset = parent.getClosingTagLocation().value().start;
    text.setSourceStartOffset(offset);
    text.setSourceEndOffset(offset);
    text.setValueLocation(SourceRange{offset, offset});
    parent.appendChild(text);
  };
  const Prepare addTreeOnlyNodes = [](XMLDocument& document, XMLNode parent) {
    parent.insertBefore(XMLNode::CreateElementNode(document, "t"), parent.firstChild());
    parent.appendChild(XMLNode::CreateElementNode(document, "t"));
    parent.appendChild(XMLNode::CreateDataNode(document, "tree"));
  };
  for (const TestCase& test : {
           TestCase{"two texts", "a<e/>b", removeElement},
           TestCase{"empty text", "", addEmptyText},
           TestCase{"text and empty text", "ab", addEmptyText},
           TestCase{"nodes without a range", "ab", addTreeOnlyNodes},
       }) {
    const std::string source = "<r><q>" + std::string(test.content) + "</q></r>";
    XMLDocument prepared = ParseDocument(source);
    test.prepare(prepared, FirstElement(prepared));
    const std::size_t count = Children(FirstElement(prepared)).size();
    for (std::size_t position = 0; position <= count; ++position) {
      SCOPED_TRACE(testing::Message() << test.description << ", position " << position);
      XMLDocument document = ParseDocument(source);
      XMLNode parent = FirstElement(document);
      test.prepare(document, parent);
      const std::vector<XMLNode> children = Children(parent);
      std::optional<XMLNode> reference;
      if (position < count) {
        reference = children[position];
        if (!reference->getNodeLocation()) {
          continue;
        }
      }
      XMLNode node = XMLNode::CreateElementNode(document, "n");
      node.setAttribute("x", "1");
      ASSERT_THAT(document.insertNode(parent, node, reference), HasNoDiagnostic());

      ExpectOrderedChildRanges(parent);
      EXPECT_THAT(ReplaceFirst(document, "x=\"1\"", "x=\"2\""), HasNoDiagnostic());
      EXPECT_THAT(node.getAttribute("x"), Optional(RcString("2")));
    }
  }
}

// The node next to the text is only in the tree, and the one behind it is in the source.
TEST(XMLDocument, TreeOnlyNodeBetweenTextAndInsertedNode) {
  for (const bool inFront : {false, true}) {
    SCOPED_TRACE(inFront ? "in front of the text" : "behind the text");
    XMLDocument document = ParseDocument("<r><q>ab</q></r>");
    XMLNode parent = FirstElement(document);
    const XMLNode text = parent.firstChild().value();
    XMLNode node = XMLNode::CreateElementNode(document, "n");
    node.setAttribute("x", "1");
    const XMLNode treeOnly = XMLNode::CreateElementNode(document, "t");
    if (inFront) {
      ASSERT_THAT(document.insertNode(parent, node, text), HasNoDiagnostic());
      parent.insertBefore(treeOnly, text);
    } else {
      parent.appendChild(treeOnly);
      ASSERT_THAT(document.insertNode(parent, node), HasNoDiagnostic());
    }
    const std::size_t start = document.source().find("ab");

    for (const auto& range :
         {text.getNodeLocation(), text.getValueLocation(), parent.getValueLocation()}) {
      EXPECT_THAT(range.value().start.offset, Optional(start));
      EXPECT_THAT(range.value().end.offset, Optional(start + 2));
    }
    EXPECT_THAT(ReplaceFirst(document, "x=\"1\"", "x=\"2\""), HasNoDiagnostic());
    EXPECT_THAT(node.getAttribute("x"), Optional(RcString("2")));
  }
}

// The parser drops the comments, so the rename skips them when it compares the tree with the
// source.
TEST(XMLDocument, RenameComparesTextBehindManyDroppedComments) {
  std::string comments;
  for (int i = 0; i < 50; ++i) {
    comments += "<!--c-->";
  }
  for (const bool treeOnlySiblings : {false, true}) {
    SCOPED_TRACE(treeOnlySiblings ? "with tree-only siblings" : "without tree-only siblings");
    XMLDocument document = ParseDocument("<svg>" + comments + "text<g><rect/></g></svg>");
    XMLNode svg = document.root().firstChild().value();
    const XMLNode group = ElementChild(svg, 0);
    for (int i = 0; treeOnlySiblings && i < 50; ++i) {
      svg.insertBefore(XMLNode::CreateElementNode(document, "t"), group);
    }

    EXPECT_THAT(CompleteClosingFirstGroupRename(document).applied, testing::IsTrue());

    // The tree-only siblings are not in the source, so the tree does not match it.
    EXPECT_THAT(document.sourceDiagnostic().has_value(), Eq(treeOnlySiblings));
  }
}

TEST(XMLDocument, ProjectedTextNextToInsertedNodeKeepsItsRange) {
  XMLDocument document = ParseDocument("<r><q>first<e/>second</q></r>");
  XMLNode parent = FirstElement(document);
  for (XMLNode& child : Children(parent)) {
    if (child.type() == XMLNode::Type::Data) {
      child.removeForProjection();
    }
  }
  ASSERT_THAT(parent.projectedTextChildren(), testing::SizeIs(2));
  const XMLNode element = ElementChild(parent, 0);
  ASSERT_THAT(document.insertNode(parent, XMLNode::CreateElementNode(document, "n"), element),
              HasNoDiagnostic());
  ASSERT_THAT(document.insertNode(parent, XMLNode::CreateElementNode(document, "n")),
              HasNoDiagnostic());

  const std::vector<XMLNode::ProjectedTextChild> texts = parent.projectedTextChildren();
  ASSERT_THAT(texts, testing::SizeIs(2));
  std::size_t decodedStart = 0;
  for (const XMLNode::ProjectedTextChild& text : texts) {
    SCOPED_TRACE(text.value);
    EXPECT_THAT(document.source().substr(text.start, text.end - text.start), Eq(text.value));
    const std::size_t decodedEnd = decodedStart + text.value.size();
    const std::optional<SourceRange> mapped = parent.mapProjectedTextRange(
        "firstsecond", {FileOffset::Offset(decodedStart), FileOffset::Offset(decodedEnd)});
    ASSERT_THAT(mapped, Optional(testing::_));
    EXPECT_THAT(mapped->start.offset, Optional(text.start));
    EXPECT_THAT(mapped->end.offset, Optional(text.end));
    decodedStart = decodedEnd;
  }
}

TEST(XMLDocument, TextRangeOfAParsedDocumentHasLineInformation) {
  const XMLDocument document = ParseDocument("<r>\n  <q>ab<e/>c</q>\n</r>");
  const XMLNode text = FirstElement(document).firstChild().value();

  const SourceRange range = text.getNodeLocation().value();
  ASSERT_THAT(range.start.lineInfo, Optional(testing::_));
  ASSERT_THAT(range.end.lineInfo, Optional(testing::_));
  EXPECT_THAT(range.start.lineInfo->line, Eq(2u));
  EXPECT_THAT(range.end.lineInfo->line, Eq(2u));
}

// The anchors of an emptied text node also move over characters of the text next to it.
TEST(XMLDocument, TextNextToEmptiedTextCanBeEdited) {
  /// All views refer to string literals.
  struct TestCase {
    std::string_view text;
    std::string_view replaced;
    std::string_view expected;
  };
  for (const TestCase& test : {TestCase{"ab", "b", "ax"}, TestCase{"a", "a", "x"}}) {
    SCOPED_TRACE(test.text);
    XMLDocument document = ParseDocument("<r><q><n/>" + std::string(test.text) + "<e/>c</q></r>");
    XMLNode parent = FirstElement(document);
    ASSERT_THAT(document.removeNode(ElementChild(parent, 1)), HasNoDiagnostic());
    ASSERT_THAT(document.setElementText(parent, ""), HasNoDiagnostic());
    ASSERT_THAT(document.source(), Eq("<r><q><n/>" + std::string(test.text) + "</q></r>"));

    EXPECT_THAT(ReplaceFirst(document, test.replaced, "x"), HasNoDiagnostic());

    EXPECT_THAT(document.source(), Eq("<r><q><n/>" + std::string(test.expected) + "</q></r>"));
    EXPECT_THAT(Children(FirstElement(document))[1].value(), Optional(RcString(test.expected)));
  }
}

TEST(XMLDocument, SetElementTextKeepsNodesInsertedBeforeAndAfterAnEarlierCall) {
  XMLDocument document = ParseDocument("<r><q>ab</q></r>");
  XMLNode parent = FirstElement(document);
  const XMLNode text = parent.firstChild().value();
  ASSERT_THAT(document.insertNode(parent, XMLNode::CreateElementNode(document, "n"), text),
              HasNoDiagnostic());
  ASSERT_THAT(document.setElementText(parent, "new"), HasNoDiagnostic());
  ASSERT_THAT(document.insertNode(parent, XMLNode::CreateElementNode(document, "m"), text),
              HasNoDiagnostic());

  EXPECT_THAT(document.setElementText(parent, "x"), HasNoDiagnostic());

  EXPECT_THAT(document.source(), Eq("<r><q><n/><m/>x</q></r>"));
}

TEST(XMLDocument, NodesReorderedOnlyInTheTreeLeaveAValidTextRange) {
  XMLDocument document = ParseDocument("<r><q>ab</q></r>");
  XMLNode parent = FirstElement(document);
  const XMLNode text = parent.firstChild().value();
  const XMLNode before = XMLNode::CreateElementNode(document, "n");
  const XMLNode after = XMLNode::CreateElementNode(document, "m");
  ASSERT_THAT(document.insertNode(parent, before, text), HasNoDiagnostic());
  ASSERT_THAT(document.insertNode(parent, after), HasNoDiagnostic());

  parent.insertBefore(after, text);
  parent.appendChild(before);

  const std::size_t start = document.source().find("ab");
  const SourceRange range = text.getNodeLocation().value();
  EXPECT_THAT(range.start.offset, Optional(testing::Le(start)));
  EXPECT_THAT(range.end.offset, Optional(testing::Ge(start + 2)));
}

// The insertion splits the text. After an edit of the first part, the line break behind the
// inserted node belongs to no text node.
TEST(XMLDocument, LineBreakBehindRemovedNodeCanBeEdited) {
  XMLDocument document = ParseDocument("<r>\n  <q>\n    ab\n  </q>\n</r>");
  XMLNode parent = FirstElement(document);
  XMLNode node = XMLNode::CreateElementNode(document, "n");
  ASSERT_THAT(document.insertNode(parent, node), HasNoDiagnostic());
  ASSERT_THAT(ReplaceFirst(document, "ab", "abc"), HasNoDiagnostic());
  ASSERT_THAT(document.removeNode(node), HasNoDiagnostic());

  EXPECT_THAT(InsertBefore(document, "</q>", "X"), HasNoDiagnostic());

  const XMLDocument fresh = ParseDocument(document.source());
  const std::vector<XMLNode> children = Children(FirstElement(document));
  ASSERT_THAT(children, testing::SizeIs(1));
  EXPECT_THAT(children[0].value(), Eq(FirstElement(fresh).firstChild()->value()));
  EXPECT_THAT(FirstElement(document).value(), Eq(FirstElement(fresh).value()));
  ExpectRangesOfFreshParse(document);
}

// Text that is typed at the edge of a text node still belongs to the text node.
TEST(XMLDocument, TextTypedNextToInsertedNodeBelongsToTheText) {
  /// All views refer to string literals.
  struct TestCase {
    std::string_view content;
    bool atStart;
    std::string_view expectedText;
  };
  for (const TestCase& test : {
           TestCase{"ab", false, "abc"},
           TestCase{"ab", true, "cab"},
       }) {
    SCOPED_TRACE(test.expectedText);
    XMLDocument document = ParseDocument("<r><q>" + std::string(test.content) + "</q></r>");
    XMLNode parent = FirstElement(document);
    XMLNode text = parent.firstChild().value();
    XMLNode node = XMLNode::CreateElementNode(document, "n");
    ASSERT_THAT(document.insertNode(parent, node,
                                    test.atStart ? std::optional<XMLNode>(text) : std::nullopt),
                HasNoDiagnostic());
    const std::size_t offset =
        test.atStart ? document.source().find("ab") : document.source().find("ab") + 2;

    EXPECT_THAT(document.applySourceEdit(
                    XMLEditIntent{.range = {FileOffset::Offset(offset), FileOffset::Offset(offset)},
                                  .replacement = "c",
                                  .sourceVersion = document.sourceVersion()}),
                HasNoDiagnostic());

    ExpectRangesOfFreshParse(document);
    EXPECT_THAT(FirstElement(document).value(), Optional(RcString(test.expectedText)));
  }
}

// The insertion goes in front of the line break that ends the text.
TEST(XMLDocument, NodeInsertedInsideMultiLineTextCanBeEdited) {
  XMLDocument document = ParseDocument("<r>\n  <q>\n    ab\n  </q>\n</r>");
  XMLNode parent = FirstElement(document);
  const std::vector<std::string> before = AllRanges(document);
  XMLNode node = XMLNode::CreateElementNode(document, "n");
  node.setAttribute("x", "1");
  const ApplySourceEditResult inserted = document.insertNode(parent, node);
  ASSERT_THAT(inserted, HasNoDiagnostic());
  const std::string insertedSource(document.source());
  ASSERT_THAT(insertedSource, Eq("<r>\n  <q>\n    ab\n    <n x=\"1\"/>\n  </q>\n</r>"));

  XMLDocument reverted = ParseDocument("<r>\n  <q>\n    ab\n  </q>\n</r>");
  XMLNode revertedNode = XMLNode::CreateElementNode(reverted, "n");
  const ApplySourceEditResult other = reverted.insertNode(FirstElement(reverted), revertedNode);
  const std::array insertions{XMLDocument::NodeInsertion{revertedNode, other.sourceDeltas.front()}};
  EXPECT_THAT(reverted.revertNodeInsertions(insertions), HasNoDiagnostic());
  EXPECT_THAT(AllRanges(reverted), testing::ElementsAreArray(before));

  EXPECT_THAT(ReplaceFirst(document, "x=\"1\"", "x=\"2\""), HasNoDiagnostic());
  EXPECT_THAT(node.getAttribute("x"), Optional(RcString("2")));
  EXPECT_THAT(document.setElementText(parent, "new"), HasNoDiagnostic());
  EXPECT_THAT(document.source(), testing::HasSubstr("<n x=\"2\"/>"));
}

/// Install a callback that records the insertions made directly on nodes of \p document.
void RecordDirectChanges(XMLDocument& document, std::vector<std::string>& changes) {
  auto& context = document.registry().ctx().get<donner::components::TreeMutationContext>();
  context.directChange = [&changes](const std::function<void()>& change,
                                    const XMLMutation& mutation) {
    std::ostringstream entry;
    entry << mutation.kind << " " << mutation.node.tagName().toString();
    const bool wasInTree = mutation.node.parentElement().has_value();
    change();
    entry << (wasInTree ? " moved" : "")
          << (mutation.node.parentElement().has_value() ? "" : " but not inserted");
    changes.push_back(entry.str());
  };
}

TEST_F(XMLDocumentTests, DirectInsertionsAreReportedOnce) {
  XMLDocument document = ParseDocument("<root><a/><b/></root>");
  std::vector<std::string> changes;
  RecordDirectChanges(document, changes);
  XMLNode root = document.root().firstChild().value();
  XMLNode a = root.firstChild().value();

  XMLNode group = XMLNode::CreateElementNode(document, "group");
  group.appendChild(XMLNode::CreateElementNode(document, "child"));
  root.insertBefore(group, a);
  root.replaceChild(XMLNode::CreateElementNode(document, "c"), a);
  root.appendChild(group);
  EXPECT_THAT(changes, testing::ElementsAre("NodeInserted child", "NodeInserted group",
                                            "NodeInserted c", "NodeInserted group moved"));
  EXPECT_EQ(WriteXmlNode(root).value(), "<root><c/><b/><group><child/></group></root>");

  changes.clear();
  root.removeChild(group);
  root.setAttribute("x", "1");
  EXPECT_THAT(changes, IsEmpty());
}

TEST_F(XMLDocumentTests, DocumentEditsAreNotReportedAsDirectChanges) {
  XMLDocument document = ParseDocument("<root><a><b/>text</a><c/></root>");
  std::vector<std::string> changes;
  RecordDirectChanges(document, changes);
  XMLNode root = document.root().firstChild().value();
  XMLNode a = root.firstChild().value();
  const auto replace = [&document](std::string_view from, std::string_view to) {
    const std::size_t start = document.source().find(from);
    return document.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + from.size())},
        .replacement = to,
        .sourceVersion = document.sourceVersion(),
    });
  };

  EXPECT_THAT(document.insertNode(root, XMLNode::CreateElementNode(document, "d"), a),
              WasApplied());
  EXPECT_THAT(document.insertNode(root, a, std::nullopt), WasApplied());
  EXPECT_THAT(document.setAttribute(root, "x", "1"), WasApplied());
  EXPECT_THAT(document.setElementText(a, "other"), WasApplied());
  EXPECT_THAT(replace("<c/>", "<c><e/>new</c>"), WasApplied());
  EXPECT_THAT(replace("<c><e/>new</c>", "<f><e/>new</f>"), WasApplied());
  EXPECT_THAT(document.removeNode(a), WasApplied());
  EXPECT_FALSE(document.insertNode(a, root, std::nullopt).applied);
  EXPECT_THAT(changes, IsEmpty());
}

/// An edit of the tree, but not of the source, of an element that is then removed. All views refer
/// to string literals.
struct EditedContentCase {
  std::string_view name;
  std::string_view content;              //!< Source of the contents of the element.
  void (*edit)(XMLDocument&, XMLNode&);  //!< Changes the element.
  std::string_view expected;             //!< Contents that a later insertion writes.

  friend std::ostream& operator<<(std::ostream& os, const EditedContentCase& value) {
    return os << value.name;
  }
};

class XMLDocumentEditedContentTest : public testing::TestWithParam<EditedContentCase> {};

TEST_P(XMLDocumentEditedContentTest, RemovalKeepsEdit) {
  XMLDocument doc = ParseDocument("<svg><g>" + std::string(GetParam().content) + "</g></svg>",
                                  XMLParser::Options::ParseAll());
  XMLNode svg = doc.root().firstChild().value();
  XMLNode group = svg.firstChild().value();
  GetParam().edit(doc, group);
  const std::optional<XMLNode> first = group.firstChild();

  ASSERT_THAT(doc.removeNode(group), WasApplied());
  EXPECT_THAT(group.firstChild(), Eq(first));
  ASSERT_THAT(doc.insertNode(svg, group), WasApplied());

  EXPECT_THAT(doc.source(), Eq("<svg><g>" + std::string(GetParam().expected) + "</g></svg>"));
}

void SetFirstValue(XMLDocument&, XMLNode& group) {
  group.firstChild()->setValue("new");
}

void RemoveFirstChild(XMLDocument&, XMLNode& group) {
  group.firstChild()->remove();
}

INSTANTIATE_TEST_SUITE_P(
    Edits, XMLDocumentEditedContentTest,
    testing::Values(
        EditedContentCase{"set_text", "old<b/>", SetFirstValue, "new<b/>"},
        EditedContentCase{"set_cdata", "<![CDATA[old]]>", SetFirstValue, "<![CDATA[new]]>"},
        EditedContentCase{"set_comment", "<!--old-->", SetFirstValue, "<!--new-->"},
        EditedContentCase{"set_instruction", "<?p old?>", SetFirstValue, "<?p new?>"},
        EditedContentCase{"set_whitespace", " <b/>", SetFirstValue, "new<b/>"},
        EditedContentCase{"empty_text", "old<b/>",
                          [](XMLDocument&, XMLNode& group) { group.firstChild()->setValue(""); },
                          "<b/>"},
        EditedContentCase{"remove_text", "old<b/>", RemoveFirstChild, "<b/>"},
        EditedContentCase{"remove_comment", "<!--old--><b/>", RemoveFirstChild, "<b/>"},
        EditedContentCase{"add_text", "<b/>",
                          [](XMLDocument& doc, XMLNode& group) {
                            group.appendChild(XMLNode::CreateDataNode(doc, "new"));
                          },
                          "<b/>new"},
        EditedContentCase{
            "move_text", "old<b/>",
            [](XMLDocument&, XMLNode& group) { group.appendChild(group.firstChild().value()); },
            "<b/>old"}),
    [](const testing::TestParamInfo<EditedContentCase>& info) {
      return std::string(info.param.name);
    });

TEST_F(XMLDocumentTests, RemoveNodeKeepsTextAfterRefusedEditAndSplitTag) {
  XMLDocument doc = ParseDocument("<svg><g><b>old</b></g></svg>");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode group = svg.firstChild().value();
  ASSERT_THAT(ReplaceText(doc, "old", "one<d").diagnostic, testing::Ne(std::nullopt));
  ReplaceText(doc, "<b>", "<b/><b>");

  ASSERT_THAT(doc.removeNode(group), WasApplied());
  ASSERT_THAT(doc.insertNode(svg, group), WasApplied());

  EXPECT_THAT(doc.source(), testing::HasSubstr("<b>old</b>"));
}

namespace {

/// Values and source texts of the children of the first element in \p document.
std::vector<std::pair<std::string, std::string>> TextsInSource(const XMLDocument& document) {
  std::vector<std::pair<std::string, std::string>> result;
  const XMLNode parent = document.root().firstChild().value();
  for (auto child = parent.firstChild(); child; child = child->nextSibling()) {
    const auto range = child->getNodeLocation();
    result.emplace_back(std::string_view(child->value().value_or("")),
                        range ? document.source().substr(*range->start.offset,
                                                         *range->end.offset - *range->start.offset)
                              : "no range");
  }
  return result;
}

/// Returns a document with the source `<r>ab</r>` and the two text nodes `a` and `b`.
XMLDocument ParseAdjacentTexts() {
  XMLDocument document = ParseDocument("<r>a<e/>b</r>");
  const XMLNode parent = document.root().firstChild().value();
  EXPECT_THAT(document.removeNode(ElementChild(parent, 0)).diagnostic, Eq(std::nullopt));
  EXPECT_THAT(TextsInSource(document),
              testing::ElementsAre(testing::Pair("a", "a"), testing::Pair("b", "b")));
  return document;
}

}  // namespace

TEST_F(XMLDocumentTests, EditOfTheSecondOfTwoTextsLeavesTheFirstAlone) {
  XMLDocument doc = ParseAdjacentTexts();

  EXPECT_THAT(ReplaceText(doc, "b", "xy").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("a", "a"), testing::Pair("xy", "xy")));

  EXPECT_THAT(ReplaceText(doc, "x", "z").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("a", "a"), testing::Pair("zy", "zy")));
}

TEST_F(XMLDocumentTests, EditOfTheFirstOfTwoTextsLeavesTheSecondAlone) {
  XMLDocument doc = ParseAdjacentTexts();

  EXPECT_THAT(ReplaceText(doc, "a", "xy").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("xy", "xy"), testing::Pair("b", "b")));

  EXPECT_THAT(ReplaceText(doc, "y", "z").diagnostic, Eq(std::nullopt));
  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("xz", "xz"), testing::Pair("b", "b")));
}

TEST_F(XMLDocumentTests, TextTypedBetweenTwoTextsBelongsToOneOfThem) {
  XMLDocument doc = ParseAdjacentTexts();
  const std::size_t offset = doc.source().find('b');

  EXPECT_THAT(ReplaceRange(doc, offset, 0, "c").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("a", "a"), testing::Pair("cb", "cb")));
}

TEST_F(XMLDocumentTests, RemovingOneOfTwoTextsKeepsTheOtherInTheSource) {
  for (const std::size_t removed : {0u, 1u}) {
    SCOPED_TRACE(testing::Message() << "removed text: " << removed);
    XMLDocument doc = ParseAdjacentTexts();
    ASSERT_THAT(ReplaceText(doc, removed == 0 ? "b" : "a", "xy").diagnostic, Eq(std::nullopt));

    const XMLNode parent = doc.root().firstChild().value();
    const XMLNode text = removed == 0 ? *parent.firstChild() : *parent.lastChild();
    EXPECT_THAT(doc.removeNode(text).diagnostic, Eq(std::nullopt));

    EXPECT_EQ(doc.source(), "<r>xy</r>");
    EXPECT_THAT(TextsInSource(doc), testing::ElementsAre(testing::Pair("xy", "xy")));
  }
}

TEST_F(XMLDocumentTests, RepairOfTheSecondOfTwoTextsLeavesTheFirstAlone) {
  XMLDocument doc = ParseAdjacentTexts();

  EXPECT_THAT(ReplaceText(doc, "b", "&#;").diagnostic, testing::Ne(std::nullopt));
  EXPECT_THAT(ReplaceText(doc, "&#;", "xy").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("a", "a"), testing::Pair("xy", "xy")));
  EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
}

TEST_F(XMLDocumentTests, EditOfTheMiddleOfThreeTextsLeavesTheOthersAlone) {
  XMLDocument doc = ParseDocument("<r>a<e/>b<e/>c</r>");
  const XMLNode parent = doc.root().firstChild().value();
  ASSERT_THAT(doc.removeNode(ElementChild(parent, 1)).diagnostic, Eq(std::nullopt));
  ASSERT_THAT(doc.removeNode(ElementChild(parent, 0)).diagnostic, Eq(std::nullopt));

  EXPECT_THAT(ReplaceText(doc, "b", "xy").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("a", "a"), testing::Pair("xy", "xy"),
                                   testing::Pair("c", "c")));
}

TEST_F(XMLDocumentTests, NodeOnlyInTheTreeDoesNotJoinTheTextsAroundIt) {
  XMLDocument doc = ParseAdjacentTexts();
  XMLNode parent = doc.root().firstChild().value();
  parent.insertBefore(XMLNode::CreateElementNode(doc, "n"), parent.lastChild());

  EXPECT_THAT(ReplaceText(doc, "b", "xy").diagnostic, Eq(std::nullopt));

  EXPECT_THAT(TextsInSource(doc),
              testing::ElementsAre(testing::Pair("a", "a"), testing::Pair("", "no range"),
                                   testing::Pair("xy", "xy")));
}

/// Tag, `n` attribute, value and entity of every element that has an `n` attribute.
std::vector<std::string> DescribeNamedElements(const XMLDocument& doc) {
  std::vector<std::string> result;
  for (const auto& [name, node] : NamedElements(doc)) {
    result.push_back(DescribeNode(node));
  }
  return result;
}

/// Content of a moved or renamed element. The parser drops comments and instructions, so the tree
/// has fewer nodes than the source.
class XMLDocumentUnchangedContentTest : public testing::TestWithParam<std::string_view> {
protected:
  /// Expect the tree to match a parse of the current source that keeps every node.
  static void expectTreeMatchesSource(const XMLDocument& doc) {
    XMLParser::Options options;
    options.parseComments = true;
    options.parseProcessingInstructions = true;
    EXPECT_THAT(DescribeTree(doc), Eq(DescribeTree(ParseDocument(doc.source(), options))));
  }

  /// Change the attribute `x` of the element named `last` in the source.
  static void expectSourceEditReachesNode(XMLDocument& doc, std::string_view value) {
    const XMLNode last = NamedElements(doc).at("last");
    const std::size_t start = doc.source().find("x='") + 3;
    const ApplySourceEditResult result = doc.applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(start), FileOffset::Offset(start + 1)},
        .replacement = value,
        .sourceVersion = doc.sourceVersion(),
    });
    EXPECT_THAT(result.diagnostic, Eq(std::nullopt));
    EXPECT_THAT(result.scope, Eq(ReparseScope::AttributeValue));
    EXPECT_THAT(last.getAttribute("x"), Optional(RcString(value)));
  }
};

TEST_P(XMLDocumentUnchangedContentTest, MoveKeepsNodesAndCanBeUndone) {
  const std::string moved = "<m n='moved'>" + std::string(GetParam()) + "</m>";
  for (const bool forward : {false, true}) {
    SCOPED_TRACE(forward ? "forward" : "backward");
    XMLDocument doc = ParseDocument(forward ? "<r>" + moved + "<to n='to'></to></r>"
                                            : "<r><to n='to'></to>" + moved + "</r>");
    const std::string source(doc.source());
    const std::vector<std::string> elements = DescribeNamedElements(doc);
    XMLNode root = ElementChild(doc.root(), 0);
    XMLNode node = NamedElements(doc).at("moved");
    XMLNode to = NamedElements(doc).at("to");

    ASSERT_THAT(doc.insertNode(to, node), HasNoDiagnostic());
    EXPECT_THAT(doc.source(), Eq("<r><to n='to'>" + moved + "</to></r>"));
    EXPECT_THAT(DescribeNamedElements(doc), Eq(elements));
    expectTreeMatchesSource(doc);
    expectSourceEditReachesNode(doc, "2");

    ASSERT_THAT(doc.insertNode(root, node, forward ? std::make_optional(to) : std::nullopt),
                HasNoDiagnostic());
    EXPECT_THAT(DescribeNamedElements(doc), Eq(elements));
    expectTreeMatchesSource(doc);
    expectSourceEditReachesNode(doc, "1");
    EXPECT_THAT(doc.source(), Eq(source));
  }
}

TEST_P(XMLDocumentUnchangedContentTest, RenameKeepsNodesAndCanBeUndone) {
  const std::string content(GetParam());
  XMLDocument doc = ParseDocument("<r><m y='1'>" + content + "</m></r>");
  const std::string source(doc.source());
  const std::vector<std::string> elements = DescribeNamedElements(doc);
  const auto rename = [&doc](std::string_view from, std::string_view to) {
    // The closing tag alone does not parse, so only the second edit renames the element.
    const std::string slash = "/";
    (void)ReplaceFirst(doc, slash + std::string(from), slash + std::string(to));
    EXPECT_THAT(ReplaceFirst(doc, std::string(from) + " y=", std::string(to) + " y="),
                HasNoDiagnostic());
    EXPECT_THAT(doc.sourceDiagnostic(), Eq(std::nullopt));
  };

  rename("m", "q");
  EXPECT_THAT(doc.source(), Eq("<r><q y='1'>" + content + "</q></r>"));
  EXPECT_THAT(DescribeNamedElements(doc), Eq(elements));
  expectTreeMatchesSource(doc);
  expectSourceEditReachesNode(doc, "2");

  rename("q", "m");
  EXPECT_THAT(DescribeNamedElements(doc), Eq(elements));
  expectTreeMatchesSource(doc);
  expectSourceEditReachesNode(doc, "1");
  EXPECT_THAT(doc.source(), Eq(source));
}

INSTANTIATE_TEST_SUITE_P(
    Contents, XMLDocumentUnchangedContentTest,
    testing::Values("<a n='last' x='1'/>", "<!--c--><a n='last' x='1'/>",
                    "<a n='last' x='1'/><!--c-->", "<a n='1'/><!--c--><a n='last' x='1'/>",
                    "<!--c--><a n='1'/><a n='2'/><b n='3'/><a n='last' x='1'/>",
                    "<a n='1'><!--c--><b n='last' x='1'/></a>",
                    "<a n='1'><b n='2'><!--c--><b n='last' x='1'/></b></a><a n='3'/>",
                    "<?p d?><a n='last' x='1'/>", "t<!--c--><a n='last' x='1'/>u",
                    "<a n='last' x='1'>t<!--c--></a>", "<![CDATA[t]]><!--c--><a n='last' x='1'/>",
                    " <a n='1'> <!--c--> <b n='last' x='1'/> </a> ",
                    "<!--c--><a n='1' id='i'/><a n='2' id='i'/><a n='last' id='j' x='1'/>"));

// The content that stays is not counted twice.
TEST(XMLDocument, MoveOfUnchangedContentFitsTheLimits) {
  constexpr std::string_view kSource = "<r><g n='g'><!--c--><a b='1'/></g><to n='to'></to></r>";
  // Four elements, and the move adds the comment.
  for (const auto& [nodes, fits] : {std::pair(5, true), std::pair(4, false)}) {
    SCOPED_TRACE(testing::Message() << nodes << " nodes");
    XMLParser::Options options;
    options.maxTotalAttributes = 3;
    XMLDocument doc = ParseDocument(kSource, options);
    doc.setSourceEditTreeLimits(nodes, 10);

    const ApplySourceEditResult result =
        doc.insertNode(NamedElements(doc).at("to"), NamedElements(doc).at("g"));

    EXPECT_THAT(result.applied, Eq(fits));
    EXPECT_THAT(result.diagnostic.has_value(), Eq(!fits));
  }
}

TEST(XMLDocument, RenameOfUnchangedContentFitsTheLimits) {
  // Three elements. The rename adds the new element with its attribute, and the comment.
  for (const auto& [nodes, fits] : {std::pair(5, true), std::pair(4, false)}) {
    SCOPED_TRACE(testing::Message() << nodes << " nodes");
    XMLParser::Options options;
    options.maxTotalAttributes = 3;
    XMLDocument doc = ParseDocument("<r><m y='0'><!--c--><a b='1'/></m></r>", options);
    doc.setSourceEditTreeLimits(nodes, 10);
    (void)ReplaceFirst(doc, "/m", "/q");

    const ApplySourceEditResult result = ReplaceFirst(doc, "m y", "q y");

    EXPECT_THAT(result.diagnostic.has_value(), Eq(!fits));
    EXPECT_THAT(ElementChild(ElementChild(doc.root(), 0), 0).tagName(),
                Eq(XMLQualifiedNameRef(fits ? "q" : "m")));
  }
}

// A child that the source has in another place, or does not have, is not taken for one that the
// source has.
TEST(XMLDocument, MoveOfElementWithTreeOnlyChildrenFollowsTheSource) {
  XMLDocument doc =
      ParseDocument("<r><m n='m'><a n='1'/><!--c--><a n='2'/></m><to n='to'></to></r>");
  const std::map<std::string, XMLNode> named = NamedElements(doc);
  XMLNode moved = named.at("m");
  const XMLNode first = named.at("1");
  const XMLNode second = named.at("2");
  moved.insertBefore(second, first);
  const XMLNode treeOnly = XMLNode::CreateElementNode(doc, "a");
  moved.insertBefore(treeOnly, first);

  ASSERT_THAT(doc.insertNode(named.at("to"), moved), HasNoDiagnostic());

  EXPECT_THAT(ElementChild(moved, 0), IsNode(first));
  EXPECT_THAT(ElementChild(moved, 1), IsNode(second));
  EXPECT_THAT(treeOnly.parentElement(), Eq(std::nullopt));
}

// Comments, CDATA sections and processing instructions are children here, so the text after them is
// not next to the opening tag.
TEST(XMLDocument, NewTextKeepsAnElementSplitOffInTheSource) {
  for (const std::string_view child : {"<!--c-->", "<![CDATA[c]]>", "<?c d?>", "<c/>"}) {
    for (const bool replaceElements : {false, true}) {
      SCOPED_TRACE(testing::Message() << child << " " << replaceElements);
      XMLDocument document = ParseDocument("<r><a>x" + std::string(child) + "@</a></r>",
                                           XMLParser::Options::ParseAll());
      const std::size_t start = document.source().find('@');
      ASSERT_THAT(document
                      .applySourceEdit(XMLEditIntent{
                          .range = {FileOffset::Offset(start), FileOffset::Offset(start + 1)},
                          .replacement = "y</a><b/><a>z",
                          .sourceVersion = document.sourceVersion(),
                      })
                      .applied,
                  Eq(true));
      const std::string source(document.source());
      const XMLNode element = ElementChild(ElementChild(document.root(), 0), 0);

      const ApplySourceEditResult result = replaceElements
                                               ? document.replaceElementContent(element, "new")
                                               : document.setElementText(element, "new");

      EXPECT_THAT(result, DiagnosticReasonContains("complete source boundaries"));
      EXPECT_THAT(document.source(), Eq(source));
    }
  }
}

TEST(XMLDocument, ConsecutiveOpeningTagEditsBeforeWhitespaceDataKeepBoundsAndRemoveAttribute) {
  XMLDocument doc =
      ParseDocument(R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80">)"
                    "\n  <rect/>\n</svg>\n");
  XMLNode svg = doc.root().firstChild().value();
  XMLNode leadingWhitespace = svg.firstChild().value();
  ASSERT_EQ(leadingWhitespace.type(), XMLNode::Type::Data);
  ASSERT_THAT(leadingWhitespace.value(), Optional(Eq("\n  ")));

  const std::string_view addFrom = R"(height="80">)";
  const std::string_view addTo = R"(height="80" viewBox="0 0 0 0">)";
  const std::size_t addOffset = doc.source().find(addFrom);
  ASSERT_NE(addOffset, std::string_view::npos);
  const ApplySourceEditResult addResult = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(addOffset),
                           FileOffset::Offset(addOffset + addFrom.size())},
      .replacement = addTo,
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_TRUE(addResult.applied);
  EXPECT_EQ(addResult.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(addResult.diagnostic, Eq(std::nullopt));
  EXPECT_THAT(svg.getAttribute("viewBox"), Optional(Eq("0 0 0 0")));
  ASSERT_THAT(leadingWhitespace.getNodeLocation(), testing::Ne(std::nullopt));
  ExpectSourceRangeOffsets(*leadingWhitespace.getNodeLocation(), addOffset + addTo.size(),
                           addOffset + addTo.size() + 3);

  const std::size_t removeOffset = doc.source().find(addTo);
  ASSERT_NE(removeOffset, std::string_view::npos);
  const ApplySourceEditResult removeResult = doc.applySourceEdit(XMLEditIntent{
      .range = SourceRange{FileOffset::Offset(removeOffset),
                           FileOffset::Offset(removeOffset + addTo.size())},
      .replacement = addFrom,
      .sourceVersion = doc.sourceVersion(),
  });
  EXPECT_TRUE(removeResult.applied);
  EXPECT_EQ(removeResult.scope, ReparseScope::OpeningTag);
  EXPECT_THAT(removeResult.diagnostic, Eq(std::nullopt));
  EXPECT_FALSE(svg.hasAttribute("viewBox"));
  EXPECT_THAT(leadingWhitespace.value(), Optional(Eq("\n  ")));
  ASSERT_THAT(leadingWhitespace.getNodeLocation(), testing::Ne(std::nullopt));
  ExpectSourceRangeOffsets(*leadingWhitespace.getNodeLocation(), removeOffset + addFrom.size(),
                           removeOffset + addFrom.size() + 3);
}

}  // namespace donner::xml
