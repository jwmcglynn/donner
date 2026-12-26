#include "donner/base/xml/XMLDocument.h"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLIncrementalParser.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLTokenType.h"
#include "donner/base/xml/XMLTokenizer.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/TreeMutationContext.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/base/xml/components/XMLValueComponent.h"
#include "donner/base/xml/internal/XMLDocumentRegistry.h"
#include "donner/base/xml/internal/XMLWriterEntity.h"

namespace donner::xml {

using components::XMLDocumentContext;
using components::XMLNamespaceContext;

namespace internal {

static_assert(XMLDocumentContext::kDefaultMaximumSourceEditTreeNodes ==
              XMLParser::Options::kDefaultMaximumElements);
static_assert(XMLDocumentContext::kDefaultMaximumSourceEditTreeDepth ==
              XMLParser::Options::kDefaultMaximumNestingDepth);
static_assert(XMLDocumentContext::kDefaultMaximumSourceEditTotalAttributes ==
              XMLParser::Options::kDefaultMaximumTotalAttributes);

struct AttributeValueEdit {
  XMLNode node;
  XMLQualifiedName name;
  SourceRange attributeLocation;
  std::size_t valueStart = 0;
  std::size_t valueEnd = 0;
  char quote = '"';
};

struct OpeningTagEdit {
  XMLNode node;
  std::size_t tagStart = 0;
  std::size_t tagEnd = 0;
  /// End of the element after the edit. Only set if the edit also changes the content.
  std::optional<std::size_t> elementEnd;
  bool elementParses = false;  //!< `elementEnd` is set, and the whole element is well formed.
};

enum class TextNodeEditKind : uint8_t {
  ParsedPcdata,
  RawTextLikeNode,
};

struct TextNodeEdit {
  XMLNode node;
  TextNodeEditKind kind = TextNodeEditKind::ParsedPcdata;
  bool elementTextContent = false;
};

/// Source range after an edit of every node that the edit leaves untouched.
using UntouchedNodeRanges = std::unordered_map<Entity, SourceEditRange>;

struct ElementSubtreeEdit {
  XMLNode node;
  UntouchedNodeRanges untouched;    //!< Descendants of `node` that the edit leaves untouched.
  bool includesOpeningTag = false;  //!< Whether the edit also changes the opening tag of `node`.
};

/// At most one kind of edit, except that an opening tag edit that also changes the content of the
/// element has `elementSubtree` too.
struct SourceEditClassification {
  std::optional<AttributeValueEdit> attribute;
  std::optional<OpeningTagEdit> openingTag;
  std::optional<TextNodeEdit> textNode;
  std::optional<ElementSubtreeEdit> elementSubtree;
  /// The text edit that `elementSubtree` replaces. It is made instead if the element would exceed a
  /// limit of the document.
  std::optional<TextNodeEdit> replacedTextNode;
  ReparseScope scope = ReparseScope::Document;
};

using AttributeMap = std::map<XMLQualifiedName, RcString>;

bool IsXmlWhitespace(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

void AppendQualifiedName(std::string& out, const XMLQualifiedNameRef& name) {
  if (!name.namespacePrefix.empty()) {
    out.append(name.namespacePrefix);
    out.push_back(':');
  }
  out.append(name.name);
}

bool ContainsOffset(const SourceRange& range, std::size_t offset) {
  if (!range.start.offset.has_value() || !range.end.offset.has_value()) {
    return false;
  }

  return *range.start.offset <= offset && offset < *range.end.offset;
}

std::optional<std::size_t> FindOpeningTagEnd(std::string_view source, std::size_t tagStart) {
  return XMLParser::FindOpeningTagEnd(source, tagStart);
}

std::optional<std::size_t> FindDirtyOpeningTagEnd(std::string_view source, std::size_t tagStart,
                                                  std::size_t nodeEnd) {
  if (tagStart >= source.size() || source[tagStart] != '<' || nodeEnd <= tagStart) {
    return std::nullopt;
  }

  const std::size_t scanEnd = nodeEnd < source.size() ? nodeEnd : source.size();
  for (std::size_t pos = tagStart + 1; pos < scanEnd; ++pos) {
    if (source[pos] == '>') {
      return pos + 1;
    }
  }

  return std::nullopt;
}

std::optional<std::size_t> FindClosingTagStart(std::string_view source, std::size_t nodeEnd) {
  if (nodeEnd == 0 || nodeEnd > source.size()) {
    return std::nullopt;
  }

  const std::size_t closingTagStart = source.rfind("</", nodeEnd - 1);
  if (closingTagStart == std::string_view::npos || closingTagStart >= nodeEnd) {
    return std::nullopt;
  }

  return closingTagStart;
}

std::optional<SourceEditRange> ResolveEditRange(const SourceRange& range, std::string_view source) {
  if (!range.start.offset.has_value() || !range.end.offset.has_value() ||
      *range.end.offset < *range.start.offset || *range.end.offset > source.size()) {
    return std::nullopt;
  }

  return SourceEditRange{
      .start = *range.start.offset,
      .end = *range.end.offset,
  };
}

std::optional<SourceEditRange> ResolveNodeValueRange(const XMLNode& node, std::string_view source) {
  std::optional<SourceRange> valueLocation = node.getValueLocation();
  if (!valueLocation.has_value()) {
    return std::nullopt;
  }

  return ResolveEditRange(*valueLocation, source);
}

bool ContainsEditRange(SourceEditRange container, SourceEditRange edit) {
  return container.start <= edit.start && edit.end <= container.end;
}

SourceRange ToSourceRange(SourceEditRange range) {
  return SourceRange{
      FileOffset::Offset(range.start),
      FileOffset::Offset(range.end),
  };
}

ParseDiagnostic RebaseDiagnosticToDirtyRange(ParseDiagnostic diagnostic, SourceEditRange range) {
  diagnostic.range = ToSourceRange(range);
  return diagnostic;
}

bool IsRawTextLikeNode(XMLNode::Type type) {
  return type == XMLNode::Type::CData || type == XMLNode::Type::Comment ||
         type == XMLNode::Type::ProcessingInstruction;
}

std::optional<AttributeValueEdit> GetAttributeValueSpan(const XMLNode& node,
                                                        const XMLQualifiedName& name,
                                                        const SourceRange& attributeLocation,
                                                        std::string_view source) {
  const std::optional<XMLAttributeSourceLocation> location =
      XMLParser::GetAttributeValueLocation(source, attributeLocation, name);
  if (!location.has_value()) {
    return std::nullopt;
  }

  return AttributeValueEdit{
      .node = node,
      .name = name,
      .attributeLocation = attributeLocation,
      .valueStart = *location->valueRange.start.offset,
      .valueEnd = *location->valueRange.end.offset,
      .quote = location->quote,
  };
}

struct SourceNodeInterval {
  XMLNode node;
  SourceRange range;
  std::size_t depth = 0;
};

using SourceIntervalIndex = std::vector<SourceNodeInterval>;

void BuildSourceIntervalIndex(const XMLNode& node, std::size_t depth, SourceIntervalIndex& index) {
  std::optional<SourceRange> nodeLocation = node.getNodeLocation();
  if (nodeLocation.has_value() && nodeLocation->start.offset.has_value() &&
      nodeLocation->end.offset.has_value()) {
    index.push_back(SourceNodeInterval{
        .node = node,
        .range = *nodeLocation,
        .depth = depth,
    });
  }

  for (std::optional<XMLNode> child = node.firstChild(); child.has_value();
       child = child->nextSibling()) {
    BuildSourceIntervalIndex(*child, depth + 1, index);
  }
}

std::optional<XMLNode> LookupSourceIntervalIndex(const SourceIntervalIndex& index,
                                                 std::size_t offset) {
  const SourceNodeInterval* best = nullptr;
  for (const SourceNodeInterval& entry : index) {
    if (!ContainsOffset(entry.range, offset)) {
      continue;
    }

    if (best == nullptr || entry.depth > best->depth) {
      best = &entry;
    }
  }

  return best != nullptr ? std::make_optional(best->node) : std::nullopt;
}

std::optional<AttributeValueEdit> GetAttributeValueEdit(const XMLDocument& document,
                                                        SourceEditRange range) {
  if (document.source().empty() || range.start >= document.source().size()) {
    return std::nullopt;
  }

  const std::size_t lookupOffset = range.start;
  std::optional<XMLAttributeAtSourceOffset> attribute =
      document.attributeAtSourceOffset(lookupOffset);
  if (!attribute.has_value() || !attribute->location.start.offset.has_value() ||
      !attribute->location.end.offset.has_value()) {
    return std::nullopt;
  }

  const std::size_t attributeStart = *attribute->location.start.offset;
  const std::size_t attributeEnd = *attribute->location.end.offset;
  if (attributeEnd <= attributeStart || range.end > attributeEnd) {
    return std::nullopt;
  }

  if (!attribute->valueLocation.start.offset.has_value() ||
      !attribute->valueLocation.end.offset.has_value()) {
    return std::nullopt;
  }

  const std::size_t valueStart = *attribute->valueLocation.start.offset;
  const std::size_t valueEnd = *attribute->valueLocation.end.offset;
  if (range.start < valueStart || range.end > valueEnd) {
    return std::nullopt;
  }

  return AttributeValueEdit{
      .node = attribute->node,
      .name = attribute->name,
      .attributeLocation = attribute->location,
      .valueStart = valueStart,
      .valueEnd = valueEnd,
      .quote = attribute->quote,
  };
}

/// The end of the opening tag at \p tagStart, or std::nullopt if \p range starts behind the tag. An
/// insertion right behind the `>` belongs to the content of the element.
std::optional<std::size_t> FindEditedOpeningTagEnd(std::string_view source, std::size_t tagStart,
                                                   std::optional<std::size_t> nodeEnd,
                                                   SourceEditRange range) {
  if (const std::optional<std::size_t> tagEnd = FindOpeningTagEnd(source, tagStart)) {
    return range.start < *tagEnd ? tagEnd : std::nullopt;
  }
  return nodeEnd ? FindDirtyOpeningTagEnd(source, tagStart, *nodeEnd) : std::nullopt;
}

std::optional<XMLNode> ElementForOpeningTagEdit(const XMLDocument& document, std::size_t offset) {
  std::optional<XMLNode> node = document.nodeAtSourceOffset(offset);
  if (node.has_value() && node->type() == XMLNode::Type::Data) {
    node = node->parentElement();
  }
  return node.has_value() && node->type() == XMLNode::Type::Element ? node : std::nullopt;
}

bool RangeTargetsOpeningTag(SourceEditRange range, std::size_t tagStart, std::size_t tagEnd,
                            std::optional<std::size_t> nodeEnd) {
  if (range.start == tagStart &&
      (range.end == tagStart || (nodeEnd == tagEnd && range.end == tagEnd))) {
    return false;
  }
  return range.start >= tagStart && range.end <= tagEnd;
}

std::optional<OpeningTagEdit> GetOpeningTagEdit(const XMLDocument& document,
                                                SourceEditRange range) {
  if (document.source().empty() || range.start >= document.source().size()) {
    return std::nullopt;
  }
  const std::optional<XMLNode> node = ElementForOpeningTagEdit(document, range.start);
  const std::optional<SourceRange> nodeLocation =
      node.has_value() ? node->getNodeLocation() : std::nullopt;
  if (!nodeLocation.has_value() || !nodeLocation->start.offset.has_value()) {
    return std::nullopt;
  }
  const std::size_t tagStart = *nodeLocation->start.offset;
  const std::optional<std::size_t> tagEnd =
      FindEditedOpeningTagEnd(document.source(), tagStart, nodeLocation->end.offset, range);
  if (!tagEnd.has_value() ||
      !RangeTargetsOpeningTag(range, tagStart, *tagEnd, nodeLocation->end.offset)) {
    return std::nullopt;
  }
  return OpeningTagEdit{
      .node = *node,
      .tagStart = tagStart,
      .tagEnd = *tagEnd,
      .elementEnd = std::nullopt,
      .elementParses = false,
  };
}

bool HasTextNodeWithRange(const XMLNode& element) {
  for (std::optional<XMLNode> child = element.firstChild(); child; child = child->nextSibling()) {
    if (child->type() == XMLNode::Type::Data && child->getValueLocation().has_value()) {
      return true;
    }
  }
  return false;
}

/**
 * Returns true if \p edit lies in the value of \p element at \p valueRange, and that value is all
 * text of the element. A comment or CDATA section can split the text, and the value then covers
 * only one part of it. If the element still has a text node, an edit of the value alone would leave
 * that node with its old text.
 */
bool CanEditElementValue(const XMLNode& element, std::string_view source,
                         SourceEditRange valueRange, SourceEditRange edit) {
  if (!ContainsEditRange(valueRange, edit) || HasTextNodeWithRange(element)) {
    return false;
  }

  const std::optional<SourceRange> location = element.getNodeLocation();
  if (!location.has_value() || !location->start.offset.has_value() ||
      !location->end.offset.has_value()) {
    return true;
  }

  const std::optional<std::size_t> start = FindOpeningTagEnd(source, *location->start.offset);
  const std::optional<std::size_t> end = FindClosingTagStart(source, *location->end.offset);
  return !start.has_value() || !end.has_value() ||
         ContainsEditRange(valueRange, SourceEditRange{.start = *start, .end = *end});
}

std::optional<TextNodeEdit> GetTextNodeEdit(const XMLDocument& document, SourceEditRange range) {
  if (document.source().empty() || range.start >= document.source().size()) {
    return std::nullopt;
  }

  std::optional<XMLNode> node = document.nodeAtSourceOffset(range.start);
  if (!node.has_value()) {
    return std::nullopt;
  }

  if (node->type() == XMLNode::Type::Data || IsRawTextLikeNode(node->type())) {
    std::optional<SourceEditRange> valueRange = ResolveNodeValueRange(*node, document.source());
    if (!valueRange.has_value() && node->type() == XMLNode::Type::Data) {
      std::optional<SourceRange> nodeLocation = node->getNodeLocation();
      valueRange = nodeLocation.has_value() ? ResolveEditRange(*nodeLocation, document.source())
                                            : std::nullopt;
    }

    if (!valueRange.has_value() || !ContainsEditRange(*valueRange, range)) {
      return std::nullopt;
    }

    return TextNodeEdit{
        .node = *node,
        .kind = IsRawTextLikeNode(node->type()) ? TextNodeEditKind::RawTextLikeNode
                                                : TextNodeEditKind::ParsedPcdata,
        .elementTextContent = false,
    };
  }

  if (node->type() != XMLNode::Type::Element || !node->value().has_value()) {
    return std::nullopt;
  }

  for (std::optional<XMLNode> child = node->firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() == XMLNode::Type::Data || IsRawTextLikeNode(child->type())) {
      std::optional<SourceEditRange> childValueRange =
          ResolveNodeValueRange(*child, document.source());
      if (childValueRange.has_value() && ContainsEditRange(*childValueRange, range)) {
        return TextNodeEdit{
            .node = *child,
            .kind = IsRawTextLikeNode(child->type()) ? TextNodeEditKind::RawTextLikeNode
                                                     : TextNodeEditKind::ParsedPcdata,
            .elementTextContent = false,
        };
      }
    }

    if (child->type() == XMLNode::Type::Element) {
      return std::nullopt;
    }
  }

  std::optional<SourceEditRange> valueRange = ResolveNodeValueRange(*node, document.source());
  if (!valueRange.has_value()) {
    std::optional<SourceRange> nodeLocation = node->getNodeLocation();
    if (!nodeLocation.has_value() || !nodeLocation->start.offset.has_value() ||
        !nodeLocation->end.offset.has_value()) {
      return std::nullopt;
    }

    std::optional<std::size_t> tagEnd =
        FindOpeningTagEnd(document.source(), *nodeLocation->start.offset);
    std::optional<std::size_t> closingTagStart =
        FindClosingTagStart(document.source(), *nodeLocation->end.offset);
    if (!tagEnd.has_value() || !closingTagStart.has_value() || *closingTagStart < *tagEnd) {
      return std::nullopt;
    }

    valueRange = SourceEditRange{
        .start = *tagEnd,
        .end = *closingTagStart,
    };
  }

  if (!CanEditElementValue(*node, document.source(), *valueRange, range)) {
    return std::nullopt;
  }

  return TextNodeEdit{
      .node = *node,
      .kind = TextNodeEditKind::ParsedPcdata,
      .elementTextContent = true,
  };
}

std::optional<ElementSubtreeEdit> GetElementSubtreeEdit(const XMLDocument& document,
                                                        SourceEditRange range) {
  if (document.source().empty() || range.start > document.source().size()) {
    return std::nullopt;
  }

  std::size_t lookupOffset = range.start;
  if (lookupOffset == document.source().size()) {
    if (lookupOffset == 0) {
      return std::nullopt;
    }
    --lookupOffset;
  }

  std::optional<XMLNode> node = document.nodeAtSourceOffset(lookupOffset);
  while (node.has_value()) {
    if (node->type() == XMLNode::Type::Element) {
      std::optional<SourceRange> nodeLocation = node->getNodeLocation();
      if (nodeLocation.has_value() && nodeLocation->start.offset.has_value() &&
          nodeLocation->end.offset.has_value()) {
        std::optional<std::size_t> tagEnd =
            FindOpeningTagEnd(document.source(), *nodeLocation->start.offset);
        std::optional<std::size_t> closingTagStart =
            FindClosingTagStart(document.source(), *nodeLocation->end.offset);
        if (tagEnd.has_value() && closingTagStart.has_value() && range.start >= *tagEnd &&
            range.end <= *closingTagStart) {
          return ElementSubtreeEdit{.node = *node, .untouched = {}, .includesOpeningTag = false};
        }
      }
    }

    node = node->parentElement();
  }

  return std::nullopt;
}

std::optional<SourceEditRange> GetTextNodeSourceRange(const XMLDocument& document,
                                                      const TextNodeEdit& edit) {
  if (std::optional<SourceEditRange> valueRange =
          ResolveNodeValueRange(edit.node, document.source())) {
    return valueRange;
  }

  std::optional<SourceRange> nodeLocation = edit.node.getNodeLocation();
  if (!nodeLocation.has_value() || !nodeLocation->start.offset.has_value() ||
      !nodeLocation->end.offset.has_value()) {
    return std::nullopt;
  }

  if (!edit.elementTextContent) {
    return SourceEditRange{
        .start = *nodeLocation->start.offset,
        .end = *nodeLocation->end.offset,
    };
  }

  std::optional<std::size_t> tagEnd =
      FindOpeningTagEnd(document.source(), *nodeLocation->start.offset);
  std::optional<std::size_t> closingTagStart =
      FindClosingTagStart(document.source(), *nodeLocation->end.offset);
  if (!tagEnd.has_value() || !closingTagStart.has_value() || *closingTagStart < *tagEnd) {
    return std::nullopt;
  }

  return SourceEditRange{
      .start = *tagEnd,
      .end = *closingTagStart,
  };
}

AttributeMap BuildAttributeMap(const XMLNode& node) {
  AttributeMap result;
  for (const XMLQualifiedNameRef& name : node.attributes()) {
    std::optional<RcString> value = node.getAttribute(name);
    if (value.has_value()) {
      result.emplace(XMLQualifiedName(RcString(name.namespacePrefix), RcString(name.name)), *value);
    }
  }

  return result;
}

ParseDiagnostic MakeEditDiagnostic(RcString reason, SourceRange range) {
  return ParseDiagnostic::Error(std::move(reason), range);
}

/**
 * Return true when two diagnostics describe the same failure. Line info is derived display
 * data and is ignored: severity, reason, and byte offsets are the truth.
 */
bool DiagnosticEquals(const std::optional<ParseDiagnostic>& lhs,
                      const std::optional<ParseDiagnostic>& rhs) {
  if (lhs.has_value() != rhs.has_value()) {
    return false;
  }

  if (!lhs.has_value()) {
    return true;
  }

  return lhs->severity == rhs->severity && lhs->reason == rhs->reason &&
         lhs->range.start.offset == rhs->range.start.offset &&
         lhs->range.end.offset == rhs->range.end.offset;
}

/**
 * Map one span in pre-edit coordinates to post-edit coordinates for a source delta.
 *
 * Spans fully before the edit are unchanged; spans strictly after it shift by the net
 * length change; spans the edit touches grow to the union, since the replacement bytes are
 * unvalidated. A pure insertion exactly at a span's start grows the span (the new bytes
 * precede its shifted content); a removal ending exactly there shifts it instead. Empty
 * spans at the leading edit boundary stay put so a later covering reparse can still claim
 * them; empty spans at the trailing boundary shift with the following content to keep
 * tracking the post-edit gap.
 */
SourceEditRange MapSpanThroughDelta(SourceEditRange span, const XMLSourceDelta& delta) {
  const std::size_t editStart = delta.offset;
  const std::size_t editEnd = delta.offset + delta.removedLength;
  if (span.end <= editStart) {
    return span;
  }
  // Shifted offsets stay at or past editEnd, so the subtraction cannot underflow.
  const auto shift = [&](std::size_t offset) {
    return offset - delta.removedLength + delta.insertedLength;
  };
  if (span.start > editEnd ||
      (span.start == editEnd && (delta.removedLength > 0 || delta.insertedLength == 0))) {
    return SourceEditRange{.start = shift(span.start), .end = shift(span.end)};
  }
  return SourceEditRange{
      .start = span.start < editStart ? span.start : editStart,
      .end = span.end > editEnd ? shift(span.end) : editStart + delta.insertedLength};
}

/**
 * Map a surfaced diagnostic range across a source edit. Offsets follow the same span rules;
 * an endpoint that moved drops its line info (stale line numbers are worse than none).
 * End-of-string-anchored ranges stay valid and are left alone.
 */
void MapDiagnosticRangeThroughDelta(ParseDiagnostic& diagnostic, const XMLSourceDelta& delta) {
  if (!diagnostic.range.start.offset.has_value() || !diagnostic.range.end.offset.has_value()) {
    return;
  }
  const SourceEditRange mapped =
      MapSpanThroughDelta({*diagnostic.range.start.offset, *diagnostic.range.end.offset}, delta);
  if (mapped.start != *diagnostic.range.start.offset) {
    diagnostic.range.start = FileOffset::Offset(mapped.start);
  }
  if (mapped.end != *diagnostic.range.end.offset) {
    diagnostic.range.end = FileOffset::Offset(mapped.end);
  }
}

/// Map every pending unreparsed span across a source change, merging spans the edit joined.
void TranslateUnreparsedSpans(XMLDocument& document, const XMLSourceDelta& delta) {
  auto& spans = document.registry().ctx().get<XMLDocumentContext>().unreparsedSpans;
  for (auto& span : spans) {
    const SourceEditRange mapped = MapSpanThroughDelta({span.start, span.end}, delta);
    span.start = mapped.start;
    span.end = mapped.end;
    MapDiagnosticRangeThroughDelta(span.diagnostic, delta);
  }
  std::stable_sort(
      spans.begin(), spans.end(),
      [](const XMLDocumentContext::UnreparsedSpan& lhs,
         const XMLDocumentContext::UnreparsedSpan& rhs) { return lhs.start < rhs.start; });
  std::vector<XMLDocumentContext::UnreparsedSpan> merged;
  // Merge only on true overlap or exact equality. Touching spans stay separate so later
  // narrow successes can clear each side independently; merging them would stick the gate
  // until an unlikely covering reparse.
  for (auto& span : spans) {
    const bool overlaps =
        !merged.empty() && (span.start < merged.back().end ||
                            (span.start == merged.back().start && span.end == merged.back().end));
    if (overlaps) {
      merged.back().end = std::max(merged.back().end, span.end);
      if (span.sequence > merged.back().sequence) {
        merged.back().diagnostic = std::move(span.diagnostic);
        merged.back().sequence = span.sequence;
      }
    } else {
      merged.push_back(std::move(span));
    }
  }
  spans = std::move(merged);
}

/// Record a failed span in current source coordinates, merging whatever it touches.
void AddUnreparsedSpan(XMLDocument& document, std::size_t start, std::size_t end,
                       ParseDiagnostic diagnostic) {
  auto& context = document.registry().ctx().get<XMLDocumentContext>();
  auto& spans = context.unreparsedSpans;
  std::size_t mergedStart = start;
  std::size_t mergedEnd = end;
  // The set holds pairwise non-overlapping spans (touching allowed), so one pass suffices:
  // nothing skipped early can overlap the final union without overlapping an
  // already-merged member. Touching spans stay separate so each side can clear
  // independently; exact duplicates still merge.
  spans.erase(
      std::remove_if(spans.begin(), spans.end(),
                     [&](const XMLDocumentContext::UnreparsedSpan& span) {
                       const bool overlaps = span.start < mergedEnd && mergedStart < span.end;
                       const bool equal = span.start == mergedStart && span.end == mergedEnd;
                       if (overlaps || equal) {
                         mergedStart = std::min(mergedStart, span.start);
                         mergedEnd = std::max(mergedEnd, span.end);
                       }
                       return overlaps || equal;
                     }),
      spans.end());
  spans.push_back(
      {mergedStart, mergedEnd, std::move(diagnostic), ++context.unreparsedSpanSequence});
  // Bound the set: past the cap, coalesce to the whole document with the newest failure.
  // Clearing then needs a covering reparse (or a fresh parse for degenerate empty-source
  // states), which trades precision for bounded memory in pathological failure loops.
  constexpr std::size_t kMaxUnreparsedSpans = 64;
  if (spans.size() > kMaxUnreparsedSpans) {
    auto newest = std::max_element(
        spans.begin(), spans.end(),
        [](const XMLDocumentContext::UnreparsedSpan& lhs,
           const XMLDocumentContext::UnreparsedSpan& rhs) { return lhs.sequence < rhs.sequence; });
    ParseDiagnostic diagnostic = std::move(newest->diagnostic);
    const std::uint64_t sequence = newest->sequence;
    spans.clear();
    spans.push_back({0, document.source().size(), std::move(diagnostic), sequence});
  }
}

/**
 * Return true when a successfully validated fragment covers a pending span. Non-empty spans
 * are covered by containment; empty spans only by strict interior, since a reparse does not
 * see past its edges and absence at a boundary stays unvalidated. Deletions that consume
 * broken bytes clear through DropSpansConsumedByRemoval instead, which runs before mapping
 * and can tell consumed bytes from an abutting gap.
 */
bool SpanCoveredBy(const XMLDocumentContext::UnreparsedSpan& span, std::size_t start,
                   std::size_t end) {
  if (span.start == span.end) {
    return start < span.start && span.start < end;
  }
  return start <= span.start && span.end <= end;
}

/// Derive the surfaced diagnostic from the pending spans: the newest failure, verbatim.
/// After a merge this may name already-fixed bytes until the union clears; fail-closed and
/// safe, potentially stale as a UI message.
std::optional<ParseDiagnostic> DerivedSourceDiagnostic(const XMLDocument& document) {
  const auto& spans = document.sharedRegistry()->ctx().get<XMLDocumentContext>().unreparsedSpans;
  if (spans.empty()) {
    return std::nullopt;
  }
  return std::max_element(spans.begin(), spans.end(),
                          [](const XMLDocumentContext::UnreparsedSpan& lhs,
                             const XMLDocumentContext::UnreparsedSpan& rhs) {
                            return lhs.sequence < rhs.sequence;
                          })
      ->diagnostic;
}

/// Emit a SourceDiagnosticChanged mutation when the derived diagnostic changed.
void EmitSpansChangedIfNeeded(XMLDocument& document, ApplySourceEditResult& result,
                              const XMLNode& node, const std::optional<ParseDiagnostic>& before) {
  std::optional<ParseDiagnostic> after = DerivedSourceDiagnostic(document);
  if (DiagnosticEquals(before, after)) {
    return;
  }
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::SourceDiagnosticChanged,
      .node = node,
      .attributeName = XMLQualifiedName(""),
      .value = std::nullopt,
      .diagnostic = std::move(after),
      .scope = result.scope,
  });
}

/// Node location span in current coordinates, or nullopt when unavailable or unordered.
std::optional<SourceEditRange> NodeSpanInCurrentCoords(const XMLNode& node) {
  const std::optional<SourceRange> location = node.getNodeLocation();
  if (!location.has_value() || !location->start.offset.has_value() ||
      !location->end.offset.has_value() || *location->start.offset > *location->end.offset) {
    return std::nullopt;
  }
  return SourceEditRange{*location->start.offset, *location->end.offset};
}

/**
 * The fragment span a classified edit validates, in pre-edit coordinates, together with the node
 * blamed for its span-change mutations. Both answers come from the same classification shape, so
 * they are read out together rather than in two parallel switches.
 *
 * Callers capture the span before the source replacement and map it through the delta; locations
 * resolve against current bytes, so capturing after the replacement would silently shift it.
 * Unclassified edits validate nothing and leave the tree untouched, so their span is the edit
 * range itself: the divergence is exactly the replaced bytes, blamed on the document root.
 */
struct ClassificationTarget {
  SourceEditRange span;  ///< Fragment span the edit validates, in pre-edit coordinates.
  XMLNode node;          ///< Node blamed for span-change mutations.
};

ClassificationTarget ClassifiedEditTarget(const XMLDocument& document,
                                          const SourceEditClassification& classification,
                                          SourceEditRange intentRange) {
  if (classification.attribute.has_value()) {
    const AttributeValueEdit& edit = *classification.attribute;
    const SourceRange& location = edit.attributeLocation;
    if (location.start.offset.has_value() && location.end.offset.has_value() &&
        *location.start.offset <= *location.end.offset) {
      return {SourceEditRange{*location.start.offset, *location.end.offset}, edit.node};
    }
    if (edit.valueStart <= edit.valueEnd) {
      return {SourceEditRange{edit.valueStart, edit.valueEnd}, edit.node};
    }
    return {intentRange, edit.node};
  }
  if (classification.elementSubtree.has_value()) {
    const XMLNode& node = classification.elementSubtree->node;
    return {NodeSpanInCurrentCoords(node).value_or(intentRange), node};
  }
  if (classification.openingTag.has_value()) {
    const OpeningTagEdit& edit = *classification.openingTag;
    if (edit.tagStart <= edit.tagEnd) {
      return {SourceEditRange{edit.tagStart, edit.tagEnd}, edit.node};
    }
    return {intentRange, edit.node};
  }
  if (classification.textNode.has_value()) {
    const XMLNode& node = classification.textNode->node;
    return {NodeSpanInCurrentCoords(node).value_or(intentRange), node};
  }
  return {intentRange, document.root()};
}

/**
 * Replacement spans for folded deltas, in final coordinates. Each delta's offset is in
 * pre-replace coordinates for its own step, so earlier spans map forward through later ones.
 * No-op deltas validate nothing and contribute no region.
 */
std::vector<SourceEditRange> FinalReplacementSpans(const std::vector<XMLSourceDelta>& deltas) {
  std::vector<SourceEditRange> spans;
  for (const XMLSourceDelta& delta : deltas) {
    for (auto& span : spans) {
      span = MapSpanThroughDelta(span, delta);
    }
    if (delta.removedLength == 0 && delta.insertedLength == 0) {
      continue;
    }
    spans.push_back({delta.offset, delta.offset + delta.insertedLength});
  }
  return spans;
}

/// Drop every pending span covered by any of the given regions.
void RemoveSpansCoveredByAny(XMLDocument& document, const std::vector<SourceEditRange>& regions) {
  auto& spans = document.registry().ctx().get<XMLDocumentContext>().unreparsedSpans;
  spans.erase(std::remove_if(spans.begin(), spans.end(),
                             [&](const XMLDocumentContext::UnreparsedSpan& span) {
                               return std::any_of(regions.begin(), regions.end(),
                                                  [&](const SourceEditRange& region) {
                                                    return SpanCoveredBy(span, region.start,
                                                                         region.end);
                                                  });
                             }),
              spans.end());
}

/**
 * Drop spans a constructed removal consumed: spans whose bytes lie fully inside the removed
 * range are gone along with the mirrored tree content. This runs before mapping, while
 * consumed bytes are still distinguishable from an abutting gap: an empty span at the
 * removal edge marks a gap beside surviving content and must stay.
 */
void DropSpansConsumedByRemoval(XMLDocument& document, const XMLSourceDelta& delta) {
  if (delta.removedLength == 0) {
    return;
  }
  const std::size_t removeStart = delta.offset;
  const std::size_t removeEnd = delta.offset + delta.removedLength;
  auto& spans = document.registry().ctx().get<XMLDocumentContext>().unreparsedSpans;
  spans.erase(std::remove_if(spans.begin(), spans.end(),
                             [&](const XMLDocumentContext::UnreparsedSpan& span) {
                               if (span.start < removeStart || span.end > removeEnd) {
                                 return false;
                               }
                               return span.start < span.end ||
                                      (removeStart < span.start && span.start < removeEnd);
                             }),
              spans.end());
}

/**
 * Maintain spans after a DOM entry point changed source bytes successfully. The written
 * regions are fresh by construction: tree surgery mirrored the splice, so consumed spans
 * drop and covered spans are revalidated.
 */
void NoteConstructedSourceChange(XMLDocument& document, ApplySourceEditResult& result,
                                 const XMLNode& node) {
  const std::optional<ParseDiagnostic> before = DerivedSourceDiagnostic(document);
  for (const XMLSourceDelta& delta : result.sourceDeltas) {
    DropSpansConsumedByRemoval(document, delta);
    TranslateUnreparsedSpans(document, delta);
  }
  RemoveSpansCoveredByAny(document, FinalReplacementSpans(result.sourceDeltas));
  EmitSpansChangedIfNeeded(document, result, node, before);
}

/**
 * Maintain spans after a DOM entry point changed source bytes but failed, leaving the tree
 * untouched. The changed regions diverge and are recorded as broken. Paths that changed
 * nothing are no-ops.
 */
void NotePartialSourceChange(XMLDocument& document, ApplySourceEditResult& result,
                             const XMLNode& node) {
  if (result.sourceDeltas.empty()) {
    return;
  }
  UTILS_RELEASE_ASSERT_MSG(result.diagnostic.has_value(),
                           "Partial source change must carry a diagnostic");
  const std::optional<ParseDiagnostic> before = DerivedSourceDiagnostic(document);
  for (const XMLSourceDelta& delta : result.sourceDeltas) {
    TranslateUnreparsedSpans(document, delta);
  }
  for (const SourceEditRange& region : FinalReplacementSpans(result.sourceDeltas)) {
    AddUnreparsedSpan(document, region.start, region.end, *result.diagnostic);
  }
  EmitSpansChangedIfNeeded(document, result, node, before);
}

SourceRange MakeNodeDiagnosticRange(const XMLNode& node) {
  return node.getNodeLocation().value_or(
      SourceRange{FileOffset::EndOfString(), FileOffset::EndOfString()});
}

void ClearSourceLocationsRecursive(XMLNode node) {
  for (std::optional<XMLNode> child = node.firstChild(); child.has_value();) {
    XMLNode currentChild = *child;
    child = currentChild.nextSibling();
    ClearSourceLocationsRecursive(currentChild);
  }

  node.clearSourceLocation();
}

XMLQualifiedName MakeOwnedName(const XMLQualifiedNameRef& name) {
  return XMLQualifiedName(RcString(name.namespacePrefix), RcString(name.name));
}

bool IsDocumentNode(const XMLDocument& document, const XMLNode& node) {
  return node.entityHandle().registry() == document.sharedRegistry().get();
}

// Walks raw tree links rather than XMLNode::parentElement: this is the cycle guard for the shared
// entity tree, which does not detect cycles itself, so it has to see ancestors that hold no XML
// node data and that the authored-tree accessors step over.
bool IsAncestorOf(const XMLNode& ancestor, const XMLNode& node) {
  const Registry& registry = *node.entityHandle().registry();
  const Entity target = ancestor.entityHandle().entity();
  Entity current = node.entityHandle().get<donner::components::TreeComponent>().parent();
  while (current != entt::null) {
    if (current == target) {
      return true;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    current = tree != nullptr ? tree->parent() : entt::null;
  }

  return false;
}

/// Name that starts a node's opening tag in the source.
XMLQualifiedName SourceTagName(const XMLNode& node) {
  return node.type() == XMLNode::Type::XMLDeclaration ? XMLQualifiedName("xml") : node.tagName();
}

/**
 * Returns the location of a node's own opening tag, or `std::nullopt` if the recorded position
 * is not on that tag.
 *
 * Replacing the whole tag moves its recorded start past the replacement and leaves its recorded end
 * before it, so the range becomes empty and stays empty through later edits. The start alone may
 * then be on a neighbor, which is why both are needed. An edit can also split the tag in two inside
 * its recorded range, so the first tag in the range has to end where the range does.
 */
std::optional<XMLOpeningTagLocation> GetOwnOpeningTag(const XMLDocument& document,
                                                      const XMLNode& node) {
  const std::optional<SourceRange> nodeLocation = node.getNodeLocation();
  const std::optional<SourceRange> tagLocation = node.getOpeningTagLocation();
  if (!nodeLocation.has_value() || !tagLocation.has_value() ||
      nodeLocation->start.offset != tagLocation->start.offset ||
      !IsAncestorOf(document.root(), node)) {
    return std::nullopt;
  }

  const std::optional<SourceEditRange> range = ResolveEditRange(*tagLocation, document.source());
  if (!range.has_value()) {
    return std::nullopt;
  }

  const std::optional<XMLOpeningTagLocation> tag = XMLParser::GetOpeningTagLocation(
      document.source(), range->start, node.tagName(), node.type());
  return tag.has_value() && tag->end == range->end ? tag : std::nullopt;
}

/// Whether every attribute in \p tag, from \ref GetOwnOpeningTag, is well-formed.
bool IsCompleteOpeningTag(const XMLDocument& document, const XMLNode& node,
                          const XMLOpeningTagLocation& tag) {
  return XMLParser::IsCompleteOpeningTag(document.source().substr(tag.start, tag.end - tag.start),
                                         SourceTagName(node));
}

/// Returns the attribute at \p location if it is inside \p tag and has the expected name.
std::optional<AttributeValueEdit> GetAttributeInOpeningTag(const XMLDocument& document,
                                                           const XMLNode& node,
                                                           const XMLOpeningTagLocation& tag,
                                                           const XMLQualifiedName& name,
                                                           const SourceRange& location) {
  const std::string_view source = document.source();
  const std::optional<SourceEditRange> range = ResolveEditRange(location, source);
  if (!range.has_value() || range->start <= tag.start || range->end >= tag.end) {
    return std::nullopt;
  }

  return GetAttributeValueSpan(node, name, location, source);
}

std::optional<AttributeValueEdit> GetAttributeValueEditForNode(const XMLDocument& document,
                                                               const XMLNode& node,
                                                               const XMLQualifiedName& name) {
  const std::optional<XMLOpeningTagLocation> tag = GetOwnOpeningTag(document, node);
  if (!tag.has_value()) {
    return std::nullopt;
  }

  if (const std::optional<XMLAttributeSourceLocation> recorded =
          node.getAttributeSourceLocation(name)) {
    if (std::optional<AttributeValueEdit> edit =
            GetAttributeInOpeningTag(document, node, *tag, name, recorded->fullRange)) {
      return edit;
    }
  }

  if (!IsCompleteOpeningTag(document, node, *tag)) {
    return std::nullopt;
  }
  const std::optional<SourceRange> found = XMLParser::GetAttributeLocation(
      document.source().substr(0, tag->end), FileOffset::Offset(tag->start), name);
  return found.has_value() ? GetAttributeInOpeningTag(document, node, *tag, name, *found)
                           : std::nullopt;
}

/// Whether a node's own opening tag is well-formed and does not have the attribute, as after a
/// change that was only made to the DOM. False if the position of the tag is not known.
bool SourceLacksAttribute(const XMLDocument& document, const XMLNode& node,
                          const XMLQualifiedName& name) {
  const std::optional<XMLOpeningTagLocation> tag = GetOwnOpeningTag(document, node);
  return tag.has_value() && IsCompleteOpeningTag(document, node, *tag) &&
         !XMLParser::GetAttributeLocation(document.source().substr(0, tag->end),
                                          FileOffset::Offset(tag->start), name)
              .has_value();
}

void RefreshAttributeSourceLocation(const XMLDocument& document, XMLNode& node,
                                    const XMLQualifiedName& name) {
  std::optional<SourceRange> attributeLocation = node.getAttributeLocation(document.source(), name);
  if (!attributeLocation.has_value()) {
    node.clearAttributeSourceLocation(name);
    return;
  }

  std::optional<AttributeValueEdit> valueEdit =
      GetAttributeValueSpan(node, name, *attributeLocation, document.source());
  if (!valueEdit.has_value()) {
    node.clearAttributeSourceLocation(name);
    return;
  }

  node.setAttributeSourceLocation(name, *attributeLocation,
                                  SourceRange{FileOffset::Offset(valueEdit->valueStart),
                                              FileOffset::Offset(valueEdit->valueEnd)},
                                  valueEdit->quote);
}

std::optional<std::size_t> GetAttributeInsertionOffset(const XMLDocument& document,
                                                       const XMLNode& node) {
  const std::optional<XMLOpeningTagLocation> tag = GetOwnOpeningTag(document, node);
  if (!tag.has_value() || !IsCompleteOpeningTag(document, node, *tag)) {
    return std::nullopt;
  }
  return tag->closeStart;
}

std::string SerializeAttributeInsertion(std::string_view source, std::size_t insertionOffset,
                                        const XMLQualifiedName& name,
                                        std::string_view escapedValue) {
  std::string result;
  if (insertionOffset == 0 || !IsXmlWhitespace(source[insertionOffset - 1])) {
    result.push_back(' ');
  }
  AppendQualifiedName(result, name);
  result.append("=\"");
  result.append(escapedValue);
  result.push_back('"');
  return result;
}

std::optional<SourceEditRange> GetAttributeRemovalRange(const XMLDocument& document,
                                                        const XMLNode& node,
                                                        const XMLQualifiedName& name) {
  const std::optional<AttributeValueEdit> attribute =
      GetAttributeValueEditForNode(document, node, name);
  const std::optional<SourceEditRange> attributeRange =
      attribute.has_value() ? ResolveEditRange(attribute->attributeLocation, document.source())
                            : std::nullopt;
  if (!attributeRange.has_value()) {
    return std::nullopt;
  }

  SourceEditRange removalRange = *attributeRange;
  while (removalRange.start > 0 && IsXmlWhitespace(document.source()[removalRange.start - 1])) {
    --removalRange.start;
  }

  return removalRange;
}

/// Where the content of an element starts, or the end of the element if it has none. Leading text
/// is skipped because an edit next to it can move its start into the tag. Zero if the position is
/// not known.
std::size_t FindContentStart(const XMLNode& element) {
  std::optional<XMLNode> child = element.firstChild();
  while (child.has_value() && child->type() == XMLNode::Type::Data) {
    child = child->nextSibling();
  }
  std::optional<SourceRange> content = element.getClosingTagLocation();
  if (child.has_value()) {
    content = child->getNodeLocation();
  } else if (!content.has_value()) {
    const std::optional<SourceRange> nodeLocation = element.getNodeLocation();
    return nodeLocation.has_value() ? nodeLocation->end.offset.value_or(0) : 0;
  }
  return content.has_value() ? content->start.offset.value_or(0) : 0;
}

/// Whether the source from \p start to \p end has a tag or malformed markup, outside any comment or
/// CDATA section.
bool HasTagBetween(std::string_view source, std::size_t start, std::size_t end) {
  if (start >= end || end > source.size()) {
    return false;
  }
  bool hasTag = false;
  Tokenize(source.substr(start, end - start), [&](const XMLToken& token) {
    hasTag |= token.type == XMLTokenType::TagOpen || token.type == XMLTokenType::ErrorRecovery;
  });
  return hasTag;
}

/// Whether a tag that is not in the tree is between \p offset and the child of \p parent before it.
bool HasUnknownTagBefore(const XMLDocument& document, const XMLNode& parent,
                         std::optional<XMLNode> previousChild, std::size_t offset) {
  std::optional<SourceRange> before = parent.getOpeningTagLocation();
  for (; previousChild.has_value(); previousChild = previousChild->previousSibling()) {
    const std::optional<SourceRange> childLocation = previousChild->getNodeLocation();
    if (previousChild->type() != XMLNode::Type::Data && childLocation.has_value() &&
        childLocation->end.offset.has_value()) {
      before = childLocation;
      break;
    }
  }
  return before.has_value() && before->end.offset.has_value() &&
         HasTagBetween(document.source(), *before->end.offset, offset);
}

/**
 * Whether the recorded tags of an element still enclose its own content. They do not if an edit
 * split the opening tag, because the closing tag then belongs to the second of the two elements.
 */
bool HasUsableContentPosition(const XMLDocument& document, const XMLNode& element) {
  if (!element.getOpeningTagLocation().has_value()) {
    return true;
  }
  const std::optional<XMLOpeningTagLocation> tag = GetOwnOpeningTag(document, element);
  if (!tag.has_value()) {
    return false;
  }
  if (tag->selfClosing) {
    const std::optional<SourceRange> nodeLocation = element.getNodeLocation();
    return nodeLocation.has_value() && nodeLocation->end.offset == tag->end;
  }

  // A tag before the first child is not in the tree.
  return !HasTagBetween(document.source(), tag->end, FindContentStart(element));
}

struct NodeInsertionPlan {
  std::size_t replacementOffset = 0;
  std::size_t replacementLength = 0;
  std::string prefix;
  std::string suffix;
  std::size_t insertedNodeOffset = 0;
  std::optional<SourceRange> parentOpeningTagLocation;
  std::optional<SourceRange> parentClosingTagLocation;
  std::optional<FileOffset> parentEndOffset;
};

std::optional<SourceRange> ShiftRangeLeft(SourceRange range, std::size_t amount) {
  if (!range.start.offset.has_value() || !range.end.offset.has_value() ||
      *range.start.offset < amount || *range.end.offset < amount) {
    return std::nullopt;
  }

  return SourceRange{
      FileOffset::Offset(*range.start.offset - amount),
      FileOffset::Offset(*range.end.offset - amount),
  };
}

bool ShiftPlanLeft(NodeInsertionPlan& plan, std::size_t amount) {
  if (plan.replacementOffset < amount || plan.insertedNodeOffset < amount) {
    return false;
  }

  plan.replacementOffset -= amount;
  plan.insertedNodeOffset -= amount;

  if (plan.parentOpeningTagLocation.has_value()) {
    std::optional<SourceRange> shifted = ShiftRangeLeft(*plan.parentOpeningTagLocation, amount);
    if (!shifted.has_value()) {
      return false;
    }
    plan.parentOpeningTagLocation = *shifted;
  }

  if (plan.parentClosingTagLocation.has_value()) {
    std::optional<SourceRange> shifted = ShiftRangeLeft(*plan.parentClosingTagLocation, amount);
    if (!shifted.has_value()) {
      return false;
    }
    plan.parentClosingTagLocation = *shifted;
  }

  if (plan.parentEndOffset.has_value()) {
    if (!plan.parentEndOffset->offset.has_value() || *plan.parentEndOffset->offset < amount) {
      return false;
    }
    plan.parentEndOffset = FileOffset::Offset(*plan.parentEndOffset->offset - amount);
  }

  return true;
}

bool IsXmlSpace(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

std::string ClosingTagFor(const XMLNode& node) {
  std::string closingTag;
  closingTag.append("</");
  AppendQualifiedName(closingTag, node.tagName());
  closingTag.push_back('>');
  return closingTag;
}

bool SourceHasClosingTagAt(std::string_view source, std::size_t offset,
                           std::string_view closingTag) {
  return offset <= source.size() && closingTag.size() <= source.size() - offset &&
         source.substr(offset, closingTag.size()) == closingTag;
}

// How a structural mutation should format the whitespace around a newly serialized node.
enum class InsertionFormatting {
  // Text content: keep it inline (e.g. `<text>hello</text>`). Never introduces newlines,
  // matching how a human authors a text run.
  kInline,
  // Structural child (element inserted/moved via the layer tree): lay the child out on its
  // own indented line when the surrounding source is already spread across multiple lines,
  // and stay compact when the author wrote it on a single line.
  kStructural,
};

// The indentation (a run of spaces/tabs) of the line that `offset` begins on: the
// whitespace between the newline preceding `offset` and `offset` itself. Returns nullopt
// when `offset` is not at the start of its line (an inline / single-line context), which
// signals that structural insertion should stay compact and synthesize no whitespace.
std::optional<std::string_view> LineIndentBefore(std::string_view source, std::size_t offset) {
  if (offset > source.size()) {
    return std::nullopt;
  }
  std::size_t indentStart = offset;
  while (indentStart > 0 && (source[indentStart - 1] == ' ' || source[indentStart - 1] == '\t')) {
    --indentStart;
  }
  if (indentStart == 0 || source[indentStart - 1] != '\n') {
    return std::nullopt;
  }
  return source.substr(indentStart, offset - indentStart);
}

// The leading indentation (run of spaces/tabs at the start of the line) of the line that
// contains `pos`. Unlike LineIndentBefore, `pos` may sit anywhere on the line.
std::string_view LineIndentContaining(std::string_view source, std::size_t pos) {
  if (pos > source.size()) {
    pos = source.size();
  }
  std::size_t lineStart = pos;
  while (lineStart > 0 && source[lineStart - 1] != '\n') {
    --lineStart;
  }
  std::size_t indentEnd = lineStart;
  while (indentEnd < source.size() && (source[indentEnd] == ' ' || source[indentEnd] == '\t')) {
    ++indentEnd;
  }
  return source.substr(lineStart, indentEnd - lineStart);
}

// Detect the document's indentation unit (a tab, or a run of N spaces) from the first
// indented, non-blank line. Falls back to two spaces when there is no indentation to learn
// from. This keeps synthesized indentation faithful to the author's chosen style (tabs vs
// spaces, and width) instead of imposing a global default.
std::string DetectIndentUnit(std::string_view source) {
  const std::size_t size = source.size();
  std::size_t i = 0;
  while (i < size) {
    if (source[i] != '\n') {
      ++i;
      continue;
    }
    ++i;  // Move past the newline to the start of the next line.
    std::size_t j = i;
    while (j < size && (source[j] == ' ' || source[j] == '\t')) {
      ++j;
    }
    if (j > i && j < size && source[j] != '\n' && source[j] != '\r') {
      return std::string(source.substr(i, j - i));
    }
    i = j;
  }
  return "  ";
}

std::optional<std::size_t> FindParentClosingTagInsertionOffset(const XMLDocument& document,
                                                               const XMLNode& parent) {
  const std::string closingTag = ClosingTagFor(parent);
  if (std::optional<SourceRange> closingTagLocation = parent.getClosingTagLocation();
      closingTagLocation.has_value() && closingTagLocation->start.offset.has_value()) {
    const std::size_t offset = *closingTagLocation->start.offset;
    if (SourceHasClosingTagAt(document.source(), offset, closingTag)) {
      return offset;
    }
  }

  std::optional<SourceRange> nodeLocation = parent.getNodeLocation();
  if (!nodeLocation.has_value() || !nodeLocation->start.offset.has_value() ||
      !nodeLocation->end.offset.has_value() ||
      *nodeLocation->end.offset > document.source().size()) {
    return std::nullopt;
  }

  // A matching closing tag before the end of the last child belongs to a descendant.
  std::size_t contentEnd = *nodeLocation->start.offset;
  if (const std::optional<XMLNode> child = parent.lastChild(); child.has_value()) {
    const std::optional<SourceRange> childLocation = child->getNodeLocation();
    contentEnd =
        std::max(contentEnd, childLocation.has_value() ? childLocation->end.offset.value_or(0) : 0);
  }
  const std::size_t nodeEnd = *nodeLocation->end.offset;
  if (nodeEnd < contentEnd + closingTag.size() ||
      !SourceHasClosingTagAt(document.source(), nodeEnd - closingTag.size(), closingTag)) {
    return std::nullopt;
  }
  return nodeEnd - closingTag.size();
}

void ApplyParentInsertionPlan(XMLNode& parent, const NodeInsertionPlan& plan) {
  if (plan.parentOpeningTagLocation.has_value() && plan.parentClosingTagLocation.has_value() &&
      plan.parentEndOffset.has_value()) {
    parent.setOpeningTagLocation(*plan.parentOpeningTagLocation);
    parent.setClosingTagLocation(*plan.parentClosingTagLocation);
    parent.setSourceEndOffset(*plan.parentEndOffset);
  }
}

/// Plans an insertion before an existing sibling. The whitespace already in front of the reference
/// node becomes the new node's leading indentation; a trailing newline plus the reference node's
/// own indentation pushes the reference node back onto its own line.
std::optional<NodeInsertionPlan> PlanInsertionBeforeSibling(const XMLDocument& document,
                                                            const XMLNode& parent,
                                                            const XMLNode& referenceNode,
                                                            InsertionFormatting formatting) {
  std::optional<XMLNode> referenceParent = referenceNode.parentElement();
  if (!referenceParent.has_value() || *referenceParent != parent) {
    return std::nullopt;
  }

  std::optional<SourceRange> referenceLocation = referenceNode.getNodeLocation();
  if (!referenceLocation.has_value() || !referenceLocation->start.offset.has_value()) {
    return std::nullopt;
  }

  const std::size_t offset = *referenceLocation->start.offset;
  if (HasUnknownTagBefore(document, parent, referenceNode.previousSibling(), offset)) {
    return std::nullopt;
  }

  std::string suffix;
  if (formatting == InsertionFormatting::kStructural) {
    if (std::optional<std::string_view> refIndent = LineIndentBefore(document.source(), offset)) {
      suffix.push_back('\n');
      suffix.append(*refIndent);
    }
  }
  return NodeInsertionPlan{
      .replacementOffset = offset,
      .replacementLength = 0,
      .suffix = std::move(suffix),
      .insertedNodeOffset = offset,
  };
}

/// Plans an insertion as the last child, immediately before the parent's closing tag at \p offset.
NodeInsertionPlan PlanInsertionBeforeClosingTag(std::string_view source, std::size_t offset,
                                                InsertionFormatting formatting) {
  if (formatting == InsertionFormatting::kStructural) {
    // Append the child on its own line right after the last existing sibling, leaving the
    // whitespace that already indents the closing tag untouched. This stays a pure
    // insertion (nothing removed), which the text-mirror's echo-suppression relies on.
    std::size_t wsStart = offset;
    while (wsStart > 0 && IsXmlSpace(source[wsStart - 1])) {
      --wsStart;
    }
    const std::string_view whitespace = source.substr(wsStart, offset - wsStart);
    if (whitespace.find('\n') != std::string_view::npos) {
      const std::string_view closingIndent = LineIndentContaining(source, offset);
      std::string_view childIndent = LineIndentContaining(source, wsStart);
      std::string childIndentStorage;
      if (childIndent.size() <= closingIndent.size()) {
        // No deeper existing sibling to match (an empty but multi-line parent): indent one
        // detected unit past the closing tag.
        childIndentStorage = std::string(closingIndent) + DetectIndentUnit(source);
        childIndent = childIndentStorage;
      }

      std::string prefix = "\n";
      prefix.append(childIndent);

      return NodeInsertionPlan{
          .replacementOffset = wsStart,
          .replacementLength = 0,
          .prefix = std::move(prefix),
          .insertedNodeOffset = wsStart + 1 + childIndent.size(),
      };
    }
  }

  return NodeInsertionPlan{
      .replacementOffset = offset,
      .replacementLength = 0,
      .insertedNodeOffset = offset,
  };
}

/// Plans an insertion into a self-closing parent (`<g/>`), which expands into an open/close pair
/// with the new child inside.
std::optional<NodeInsertionPlan> PlanInsertionIntoSelfClosingTag(std::string_view source,
                                                                 const XMLNode& parent,
                                                                 std::string_view serializedNode,
                                                                 InsertionFormatting formatting) {
  std::optional<SourceRange> nodeLocation = parent.getNodeLocation();
  if (!nodeLocation.has_value() || !nodeLocation->start.offset.has_value()) {
    return std::nullopt;
  }

  const std::optional<XMLOpeningTagLocation> tag = XMLParser::GetOpeningTagLocation(
      source, *nodeLocation->start.offset, parent.tagName(), parent.type());
  if (!tag.has_value() || !tag->selfClosing || nodeLocation->end.offset != tag->end) {
    return std::nullopt;
  }

  std::size_t replacementStart = tag->closeStart;
  while (replacementStart > *nodeLocation->start.offset &&
         IsXmlSpace(source[replacementStart - 1])) {
    --replacementStart;
  }

  const std::string closingTag = ClosingTagFor(parent);

  std::string prefix = ">";
  std::string suffix = closingTag;
  if (formatting == InsertionFormatting::kStructural) {
    if (std::optional<std::string_view> parentIndent =
            LineIndentBefore(source, *nodeLocation->start.offset)) {
      const std::string childIndent = std::string(*parentIndent) + DetectIndentUnit(source);
      prefix = ">\n" + childIndent;
      suffix = "\n" + std::string(*parentIndent) + closingTag;
    }
  }

  const std::size_t openingTagEnd = replacementStart + 1;  // Just past the emitted '>'.
  const std::size_t insertedOffset = replacementStart + prefix.size();
  const std::size_t closingTagStart =
      insertedOffset + serializedNode.size() + (suffix.size() - closingTag.size());
  return NodeInsertionPlan{
      .replacementOffset = replacementStart,
      .replacementLength = *nodeLocation->end.offset - replacementStart,
      .prefix = std::move(prefix),
      .suffix = std::move(suffix),
      .insertedNodeOffset = insertedOffset,
      .parentOpeningTagLocation = SourceRange{FileOffset::Offset(*nodeLocation->start.offset),
                                              FileOffset::Offset(openingTagEnd)},
      .parentClosingTagLocation =
          SourceRange{FileOffset::Offset(closingTagStart),
                      FileOffset::Offset(closingTagStart + closingTag.size())},
      .parentEndOffset = FileOffset::Offset(closingTagStart + closingTag.size()),
  };
}

std::optional<NodeInsertionPlan> GetNodeInsertionPlan(const XMLDocument& document,
                                                      const XMLNode& parent,
                                                      const std::optional<XMLNode>& referenceNode,
                                                      std::string_view serializedNode,
                                                      InsertionFormatting formatting) {
  if (referenceNode.has_value()) {
    return PlanInsertionBeforeSibling(document, parent, *referenceNode, formatting);
  }

  // Replacing all of the parent's text leaves it with an empty or reversed range, and its recorded
  // tags may be on a neighbor.
  const std::optional<SourceRange> nodeLocation = parent.getNodeLocation();
  if (nodeLocation.has_value() && nodeLocation->end.offset <= nodeLocation->start.offset) {
    return std::nullopt;
  }
  if (!HasUsableContentPosition(document, parent)) {
    return std::nullopt;
  }

  if (const std::optional<std::size_t> closingTagOffset =
          FindParentClosingTagInsertionOffset(document, parent)) {
    if (HasUnknownTagBefore(document, parent, parent.lastChild(), *closingTagOffset)) {
      return std::nullopt;
    }
    return PlanInsertionBeforeClosingTag(document.source(), *closingTagOffset, formatting);
  }

  return PlanInsertionIntoSelfClosingTag(document.source(), parent, serializedNode, formatting);
}

SourceRange OffsetRange(SourceRange range, std::size_t sourceOffsetBase);

void SetValueLocationFromParsed(XMLNode& node, const XMLNode& parsedNode,
                                std::size_t sourceOffsetBase) {
  if (std::optional<SourceRange> valueRange = parsedNode.getValueLocation()) {
    node.setValueLocation(OffsetRange(*valueRange, sourceOffsetBase));
  } else {
    node.clearValueLocation();
  }
}

void SetSourceOffsetsFromParsed(XMLNode& node, const XMLNode& parsedNode,
                                std::size_t sourceOffsetBase) {
  std::optional<SourceRange> location = parsedNode.getNodeLocation();
  if (!location.has_value() || !location->start.offset.has_value() ||
      !location->end.offset.has_value()) {
    return;
  }

  node.setSourceStartOffset(FileOffset::Offset(sourceOffsetBase + *location->start.offset));
  node.setSourceEndOffset(FileOffset::Offset(sourceOffsetBase + *location->end.offset));

  if (std::optional<SourceRange> openingRange = parsedNode.getOpeningTagLocation()) {
    node.setOpeningTagLocation(OffsetRange(*openingRange, sourceOffsetBase));
  } else {
    node.clearOpeningTagLocation();
  }

  if (std::optional<SourceRange> closingRange = parsedNode.getClosingTagLocation()) {
    node.setClosingTagLocation(OffsetRange(*closingRange, sourceOffsetBase));
  } else {
    node.clearClosingTagLocation();
  }

  SetValueLocationFromParsed(node, parsedNode, sourceOffsetBase);
}

SourceRange OffsetRange(SourceRange range, std::size_t sourceOffsetBase) {
  if (!range.start.offset.has_value() || !range.end.offset.has_value()) {
    return range;
  }

  return SourceRange{
      FileOffset::Offset(sourceOffsetBase + *range.start.offset),
      FileOffset::Offset(sourceOffsetBase + *range.end.offset),
  };
}

void SyncAttributeSourceLocationsFromParsed(XMLNode& target, const XMLNode& parsedNode,
                                            std::size_t sourceOffsetBase) {
  for (const XMLQualifiedNameRef& name : target.attributes()) {
    if (!parsedNode.hasAttribute(name)) {
      target.clearAttributeSourceLocation(name);
    }
  }

  for (const XMLQualifiedNameRef& name : parsedNode.attributes()) {
    std::optional<XMLAttributeSourceLocation> parsedLocation =
        parsedNode.getAttributeSourceLocation(name);
    if (!parsedLocation.has_value()) {
      target.clearAttributeSourceLocation(name);
      continue;
    }

    target.setAttributeSourceLocation(
        name, OffsetRange(parsedLocation->fullRange, sourceOffsetBase),
        OffsetRange(parsedLocation->valueRange, sourceOffsetBase), parsedLocation->quote);
  }
}

void SyncAttributesFromParsed(XMLNode& target, const XMLNode& parsedNode,
                              std::vector<XMLMutation>* mutations = nullptr,
                              ReparseScope mutationScope = ReparseScope::Document) {
  const AttributeMap currentAttributes = BuildAttributeMap(target);
  const AttributeMap parsedAttributes = BuildAttributeMap(parsedNode);

  for (const auto& [name, value] : currentAttributes) {
    if (!parsedAttributes.contains(name)) {
      target.removeAttribute(name);
      if (mutations != nullptr) {
        mutations->push_back(XMLMutation{
            .kind = XMLMutation::Kind::AttributeRemoved,
            .node = target,
            .attributeName = name,
            .value = std::nullopt,
            .scope = mutationScope,
        });
      }
    }
  }

  for (const auto& [name, value] : parsedAttributes) {
    const auto currentIt = currentAttributes.find(name);
    if (currentIt == currentAttributes.end() || currentIt->second != value) {
      target.setAttribute(name, value);
      if (mutations != nullptr) {
        mutations->push_back(XMLMutation{
            .kind = XMLMutation::Kind::AttributeSet,
            .node = target,
            .attributeName = name,
            .value = value,
            .scope = mutationScope,
        });
      }
    }
  }
}

void SyncValueFromParsed(XMLNode& target, const XMLNode& parsedNode,
                         std::vector<XMLMutation>* mutations = nullptr,
                         ReparseScope mutationScope = ReparseScope::Document) {
  const std::optional<RcString> previousValue = target.value();
  std::optional<RcString> parsedValue = parsedNode.value();
  if (parsedValue.has_value()) {
    target.setValue(*parsedValue);
  } else if (target.entityHandle().all_of<components::XMLValueComponent>()) {
    target.entityHandle().remove<components::XMLValueComponent>();
  }

  const std::optional<RcString> updatedValue = target.value();
  if (mutations != nullptr && previousValue != updatedValue) {
    mutations->push_back(XMLMutation{
        .kind = XMLMutation::Kind::NodeValueChanged,
        .node = target,
        .attributeName = XMLQualifiedName(""),
        .value = updatedValue.value_or(RcString("")),
        .scope = mutationScope,
    });
  }
}

std::optional<RcString> ElementId(const XMLNode& node) {
  if (node.type() != XMLNode::Type::Element) {
    return std::nullopt;
  }

  return node.getAttribute("id");
}

std::optional<std::size_t> FindReusableChild(const XMLNode& parsedChild,
                                             const std::vector<XMLNode>& oldChildren,
                                             const std::vector<bool>& usedChildren) {
  std::optional<RcString> parsedId = ElementId(parsedChild);
  if (!parsedId.has_value() || parsedId->empty()) {
    return std::nullopt;
  }

  for (std::size_t index = 0; index < oldChildren.size(); ++index) {
    if (usedChildren[index]) {
      continue;
    }

    const XMLNode& oldChild = oldChildren[index];
    std::optional<RcString> oldId = ElementId(oldChild);
    if (oldChild.type() == parsedChild.type() && oldChild.tagName() == parsedChild.tagName() &&
        oldId.has_value() && *oldId == *parsedId) {
      return index;
    }
  }

  return std::nullopt;
}

bool HasCompatibleNodeIdentity(const XMLNode& target, const XMLNode& parsedNode);

/// Collect the post-edit range of every descendant of \p root whose whole source range lies outside
/// the bytes that \p range replaces with \p insertedLength new ones. Call before the edit applies.
UntouchedNodeRanges CollectUntouchedNodes(const XMLNode& root, SourceEditRange range,
                                          std::size_t insertedLength) {
  UntouchedNodeRanges untouched;
  std::vector<XMLNode> pending{root};
  while (!pending.empty()) {
    const XMLNode node = pending.back();
    pending.pop_back();
    for (std::optional<XMLNode> child = node.firstChild(); child; child = child->nextSibling()) {
      pending.push_back(*child);
      const std::optional<SourceEditRange> span = NodeSpanInCurrentCoords(*child);
      // A node deleted while its parent did not parse is left with an empty range.
      if (!span || span->start == span->end) {
        continue;
      }
      const Entity entity = child->entityHandle().entity();
      if (span->end <= range.start) {
        untouched.emplace(entity, *span);
      } else if (span->start >= range.end) {
        const std::size_t shift = range.start + insertedLength;
        untouched.emplace(entity, SourceEditRange{.start = span->start - range.end + shift,
                                                  .end = span->end - range.end + shift});
      }
    }
  }
  return untouched;
}

/// Ranges of all descendants of \p root in the current source, as offsets from \p base, which is
/// not behind the start of \p root.
UntouchedNodeRanges CollectDescendantRanges(const XMLNode& root, std::size_t base) {
  return CollectUntouchedNodes(root, SourceEditRange{.start = 0, .end = base},
                               /*insertedLength=*/0);
}

/// Pairs the existing children of an element with the children that a reparse produced for it.
struct ChildMatches {
  std::vector<XMLNode> oldChildren;  //!< Existing children, in document order.
  std::vector<bool> reused;          //!< Whether each existing child is paired.
  /// Index into `oldChildren` for each parsed child, or nullopt if it needs a new node.
  std::vector<std::optional<std::size_t>> oldIndexes;
};

/// Find the index in \p oldChildren of the untouched child that \p parsedChild is a reparse of.
/// \p indexByStart maps the post-edit start of each untouched child to its index.
std::optional<std::size_t> FindUntouchedChild(
    const std::vector<XMLNode>& oldChildren,
    const std::unordered_map<std::size_t, std::size_t>& indexByStart, const XMLNode& parsedChild,
    std::size_t sourceOffsetBase, const UntouchedNodeRanges& untouched) {
  const std::optional<SourceEditRange> span = NodeSpanInCurrentCoords(parsedChild);
  if (!span) {
    return std::nullopt;
  }
  const auto it = indexByStart.find(sourceOffsetBase + span->start);
  if (it == indexByStart.end()) {
    return std::nullopt;
  }
  const XMLNode& oldChild = oldChildren[it->second];
  const std::size_t oldEnd = untouched.at(oldChild.entityHandle().entity()).end;
  if (oldEnd != sourceOffsetBase + span->end || !HasCompatibleNodeIdentity(oldChild, parsedChild)) {
    return std::nullopt;
  }
  return it->second;
}

/**
 * Pair each child of \p parsedTarget with the child of \p target it came from.
 *
 * A child that the edit left untouched is the parsed child with exactly its post-edit range. Only
 * the children left over are paired by tag name and id.
 *
 * @param target Element whose children are reconciled.
 * @param parsedTarget Reparsed version of \p target.
 * @param sourceOffsetBase Source offset of the parsed fragment.
 * @param untouched Nodes that the edit left untouched.
 */
ChildMatches MatchChildren(const XMLNode& target, const XMLNode& parsedTarget,
                           std::size_t sourceOffsetBase, const UntouchedNodeRanges& untouched) {
  ChildMatches matches;
  std::unordered_map<std::size_t, std::size_t> untouchedIndexByStart;
  for (std::optional<XMLNode> child = target.firstChild(); child; child = child->nextSibling()) {
    if (const auto it = untouched.find(child->entityHandle().entity()); it != untouched.end()) {
      untouchedIndexByStart.emplace(it->second.start, matches.oldChildren.size());
    }
    matches.oldChildren.push_back(*child);
  }
  matches.reused.resize(matches.oldChildren.size(), false);

  for (std::optional<XMLNode> parsed = parsedTarget.firstChild(); parsed;
       parsed = parsed->nextSibling()) {
    const std::optional<std::size_t> index = FindUntouchedChild(
        matches.oldChildren, untouchedIndexByStart, *parsed, sourceOffsetBase, untouched);
    if (index) {
      matches.reused[*index] = true;
    }
    matches.oldIndexes.push_back(index);
  }

  std::size_t position = 0;
  for (std::optional<XMLNode> parsed = parsedTarget.firstChild(); parsed;
       parsed = parsed->nextSibling(), ++position) {
    std::optional<std::size_t>& index = matches.oldIndexes[position];
    if (!index) {
      index = FindReusableChild(*parsed, matches.oldChildren, matches.reused);
      if (index) {
        matches.reused[*index] = true;
      }
    }
  }
  return matches;
}

std::uint64_t AttributeCount(const XMLNode& node) {
  const auto* attributes = node.entityHandle().try_get<donner::components::AttributesComponent>();
  return attributes != nullptr ? static_cast<std::uint64_t>(attributes->attributeCount()) : 0;
}

/// Whether \p node counts against the significant-node budget (matching XMLParser::countTreeNode).
bool IsSignificantTreeNode(const XMLNode& node) {
  if (node.type() != XMLNode::Type::Data) {
    return true;
  }
  const std::optional<RcString> value = node.value();
  return value.has_value() &&
         std::string_view(*value).find_first_not_of(" \t\r\n") != std::string_view::npos;
}

std::uint64_t SaturatingMulU64(std::uint64_t a, std::uint64_t b) {
  if (a == 0 || b == 0) {
    return 0;
  }
  return a > std::numeric_limits<std::uint64_t>::max() / b
             ? std::numeric_limits<std::uint64_t>::max()
             : a * b;
}

/// Numbers that the limits of a document apply to.
struct TreeCounts {
  std::uint64_t nodes = 0;
  std::uint64_t totalNodes = 0;
  std::uint64_t attributes = 0;

  /// Add \p other to these counts.
  TreeCounts& operator+=(const TreeCounts& other) {
    nodes += other.nodes;
    totalNodes += other.totalNodes;
    attributes += other.attributes;
    return *this;
  }
};

/// How an edit changes the tree. Counts only, so that it can be checked before the edit applies.
struct TreeChange {
  TreeCounts added;     //!< What the edit puts into the tree.
  TreeCounts removed;   //!< What the edit takes out of the tree.
  TreeCounts retained;  //!< The part of `removed` that stays alive, because something refers to it.
};

/// Whether \p node stays alive once it is detached. A plain XML document keeps every node.
bool IsRetainedWhenDetached(const XMLNode& node) {
  const EntityHandle handle = node.entityHandle();
  const auto& mutations = handle.registry()->ctx().get<donner::components::TreeMutationContext>();
  return !mutations.isRetainedWhenDetached || mutations.isRetainedWhenDetached(handle);
}

/// Count \p root and its descendants, and call \p visit for each of them.
template <typename Visitor>
TreeCounts CountSubtree(const XMLNode& root, const Visitor& visit) {
  TreeCounts counts;
  std::vector<XMLNode> stack{root};
  while (!stack.empty()) {
    const XMLNode node = std::move(stack.back());
    stack.pop_back();
    visit(node);
    counts += TreeCounts{
        .nodes = IsSignificantTreeNode(node) ? 1u : 0u,
        .totalNodes = 1,
        .attributes = AttributeCount(node),
    };
    for (std::optional<XMLNode> child = node.firstChild(); child.has_value();
         child = child->nextSibling()) {
      stack.push_back(*child);
    }
  }
  return counts;
}

TreeCounts CountSubtree(const XMLNode& root) {
  return CountSubtree(root, [](const XMLNode&) {});
}

/// Count \p root as removed. A subtree goes as a whole, so one retained node keeps all of it.
void CountRemovedSubtree(TreeChange& change, const XMLNode& root) {
  bool retained = false;
  const TreeCounts counts = CountSubtree(
      root, [&](const XMLNode& node) { retained = retained || IsRetainedWhenDetached(node); });
  change.removed += counts;
  if (retained) {
    change.retained += counts;
  }
}

/// Count the attributes of \p target as replaced with those of \p parsedTarget.
void CountReplacedAttributes(TreeChange& change, const XMLNode& target,
                             const XMLNode& parsedTarget) {
  change.added.attributes += AttributeCount(parsedTarget);
  change.removed.attributes += AttributeCount(target);
}

/// Count what reconciling the children of \p target with those of \p parsedTarget changes.
void CountReplacedChildren(TreeChange& change, const XMLNode& target, const XMLNode& parsedTarget,
                           std::size_t sourceOffsetBase, const UntouchedNodeRanges& untouched) {
  const ChildMatches matches = MatchChildren(target, parsedTarget, sourceOffsetBase, untouched);
  for (std::size_t i = 0; i < matches.oldChildren.size(); ++i) {
    if (!matches.reused[i]) {
      CountRemovedSubtree(change, matches.oldChildren[i]);
    }
  }

  std::size_t position = 0;
  for (std::optional<XMLNode> parsedChild = parsedTarget.firstChild(); parsedChild.has_value();
       parsedChild = parsedChild->nextSibling()) {
    if (const std::optional<std::size_t> oldIndex = matches.oldIndexes[position++]) {
      const XMLNode& oldChild = matches.oldChildren[*oldIndex];
      CountReplacedAttributes(change, oldChild, *parsedChild);
      CountReplacedChildren(change, oldChild, *parsedChild, sourceOffsetBase, untouched);
    } else {
      change.added += CountSubtree(*parsedChild);
    }
  }
}

/// Which nodes of a document count against its limits.
enum class CountedNodes {
  Live,      //!< All nodes, also those that were removed and that something still refers to.
  Attached,  //!< Only the nodes in the tree, also those that are not in the source.
};

/// Nodes and attributes of \p document, without the document node.
TreeCounts CountDocument(XMLDocument& document, CountedNodes counted) {
  if (counted == CountedNodes::Attached) {
    TreeCounts counts = CountSubtree(document.root());
    --counts.nodes;
    --counts.totalNodes;
    return counts;
  }
  TreeCounts counts;
  Registry& registry = document.registry();
  for (Entity entity : registry.view<donner::components::TreeComponent>()) {
    std::optional<XMLNode> node = XMLNode::TryCast(EntityHandle(registry, entity));
    if (node.has_value() && node->type() != XMLNode::Type::Document) {
      counts += TreeCounts{
          .nodes = IsSignificantTreeNode(*node) ? 1u : 0u,
          .totalNodes = 1,
          .attributes = AttributeCount(*node),
      };
    }
  }
  return counts;
}

/// Nodes and attributes of \p document after \p change.
TreeCounts CountDocumentAfter(XMLDocument& document, const TreeChange& change,
                              CountedNodes counted) {
  TreeCounts counts = CountDocument(document, counted);
  counts += change.added;
  if (counted == CountedNodes::Live) {
    counts += change.retained;
  }
  counts.nodes -= change.removed.nodes;
  counts.totalNodes -= change.removed.totalNodes;
  counts.attributes -= change.removed.attributes;
  return counts;
}

/// Why a limit refuses an edit.
struct LimitRefusal {
  /// Refuse an edit with \p diagnostic.
  LimitRefusal(ParseDiagnostic diagnostic, bool onlyRetainedNodes = false)
      : diagnostic(std::move(diagnostic)), onlyRetainedNodes(onlyRetainedNodes) {}

  ParseDiagnostic diagnostic;
  /// The result fits, and only removed nodes that something still refers to are too many.
  bool onlyRetainedNodes = false;
};

/// Check the limits with \p validate, which returns a diagnostic for a \ref CountedNodes.
template <typename Validate>
std::optional<LimitRefusal> RefuseAtLimit(const Validate& validate) {
  std::optional<ParseDiagnostic> diagnostic = validate(CountedNodes::Live);
  if (!diagnostic.has_value()) {
    return std::nullopt;
  }
  return LimitRefusal(std::move(*diagnostic), !validate(CountedNodes::Attached).has_value());
}

std::size_t ElementDepth(const XMLNode& node) {
  std::size_t depth = node.type() == XMLNode::Type::Element ? 1 : 0;
  for (std::optional<XMLNode> parent = node.parentElement(); parent.has_value();
       parent = parent->parentElement()) {
    if (parent->type() == XMLNode::Type::Element) {
      if (depth == std::numeric_limits<std::size_t>::max()) {
        return depth;
      }
      ++depth;
    }
  }
  return depth;
}

std::size_t MaximumElementDepth(const XMLNode& root, std::size_t rootDepth,
                                Entity skippedSubtree = entt::null) {
  struct PendingNode {
    XMLNode node;
    std::size_t parentDepth = 0;
  };

  std::size_t maximumDepth = 0;
  const std::size_t rootParentDepth =
      root.type() == XMLNode::Type::Element && rootDepth > 0 ? rootDepth - 1 : rootDepth;
  std::vector<PendingNode> stack{{root, rootParentDepth}};
  while (!stack.empty()) {
    PendingNode pending = std::move(stack.back());
    stack.pop_back();
    if (pending.node.entityHandle().entity() == skippedSubtree) {
      continue;
    }

    std::size_t depth = pending.parentDepth;
    if (pending.node.type() == XMLNode::Type::Element) {
      if (depth == std::numeric_limits<std::size_t>::max()) {
        return depth;
      }
      ++depth;
      maximumDepth = std::max(maximumDepth, depth);
    }
    for (std::optional<XMLNode> child = pending.node.firstChild(); child.has_value();
         child = child->nextSibling()) {
      stack.push_back(PendingNode{*child, depth});
    }
  }
  return maximumDepth;
}

std::optional<ParseDiagnostic> ValidateOpeningTagAttributeLimit(XMLDocument& document,
                                                                const TreeChange& change,
                                                                CountedNodes counted,
                                                                SourceRange diagnosticRange) {
  if (CountDocumentAfter(document, change, counted).attributes >
      document.registry().ctx().get<XMLDocumentContext>().maximumSourceEditTotalAttributes) {
    return MakeEditDiagnostic("Incremental source edit exceeds the document total-attribute limit",
                              diagnosticRange);
  }
  return std::nullopt;
}

std::optional<ParseDiagnostic> ValidateIncrementalTreeLimits(
    XMLDocument& document, const XMLNode& target, const XMLNode& parsedTarget,
    const TreeChange& change, CountedNodes counted, SourceRange diagnosticRange) {
  const auto& context = document.registry().ctx().get<XMLDocumentContext>();
  const TreeCounts counts = CountDocumentAfter(document, change, counted);
  if (counts.nodes > context.maximumSourceEditTreeNodes ||
      counts.totalNodes > SaturatingMulU64(context.maximumSourceEditTreeNodes, 3)) {
    return MakeEditDiagnostic("Incremental source edit exceeds the document tree-node limit",
                              diagnosticRange);
  }

  const std::size_t targetDepth = ElementDepth(target);
  const std::size_t relativeReplacementDepth = MaximumElementDepth(parsedTarget, 1);
  if (targetDepth == 0 || relativeReplacementDepth == 0 ||
      relativeReplacementDepth - 1 > std::numeric_limits<std::size_t>::max() - targetDepth) {
    return MakeEditDiagnostic("Incremental source edit exceeds the document tree-depth limit",
                              diagnosticRange);
  }
  const std::size_t replacementDepth = targetDepth + relativeReplacementDepth - 1;
  const std::size_t outsideDepth =
      MaximumElementDepth(document.root(), 0, target.entityHandle().entity());
  if (context.maximumSourceEditTreeDepth < 0 ||
      std::max(outsideDepth, replacementDepth) >
          static_cast<std::size_t>(context.maximumSourceEditTreeDepth)) {
    return MakeEditDiagnostic("Incremental source edit exceeds the document tree-depth limit",
                              diagnosticRange);
  }

  if (counts.attributes > context.maximumSourceEditTotalAttributes) {
    return MakeEditDiagnostic("Incremental source edit exceeds the document total-attribute limit",
                              diagnosticRange);
  }

  return std::nullopt;
}

XMLParser::Options IncrementalReparseOptions(XMLDocument& document, std::size_t maximumInputSize) {
  const auto& context = document.registry().ctx().get<XMLDocumentContext>();
  XMLParser::Options options = XMLParser::SourceOptions(document).value_or(XMLParser::Options());
  // Source-backed edits retain authored nodes even when the initial parse filtered them.
  options.parseComments = true;
  options.parseProcessingInstructions = true;
  options.maximumInputSize = maximumInputSize;
  options.maxElements = context.maximumSourceEditTreeNodes;
  options.maxNestingDepth = context.maximumSourceEditTreeDepth;
  options.maxTotalAttributes = context.maximumSourceEditTotalAttributes;
  return options;
}

XMLNode CloneParsedNodeInto(XMLDocument& document, const XMLNode& parsedNode,
                            std::size_t sourceOffsetBase);

void ReplaceChildrenFromParsedNode(XMLDocument& document, XMLNode& target,
                                   const XMLNode& parsedTarget, std::size_t sourceOffsetBase,
                                   std::vector<XMLMutation>* mutations = nullptr,
                                   ReparseScope mutationScope = ReparseScope::Document,
                                   const UntouchedNodeRanges& untouched = {});

void SyncNodeFromParsed(XMLDocument& document, XMLNode& target, const XMLNode& parsedNode,
                        std::size_t sourceOffsetBase, std::vector<XMLMutation>* mutations = nullptr,
                        ReparseScope mutationScope = ReparseScope::Document,
                        const UntouchedNodeRanges& untouched = {}) {
  if (target.type() == XMLNode::Type::Element || target.type() == XMLNode::Type::XMLDeclaration) {
    SyncAttributesFromParsed(target, parsedNode, mutations, mutationScope);
    SyncAttributeSourceLocationsFromParsed(target, parsedNode, sourceOffsetBase);
    ReplaceChildrenFromParsedNode(document, target, parsedNode, sourceOffsetBase, mutations,
                                  mutationScope, untouched);
  }

  SyncValueFromParsed(target, parsedNode, mutations, mutationScope);
  SetSourceOffsetsFromParsed(target, parsedNode, sourceOffsetBase);
}

bool HasCompatibleNodeIdentity(const XMLNode& target, const XMLNode& parsedNode) {
  if (target.type() != parsedNode.type()) {
    return false;
  }

  switch (target.type()) {
    case XMLNode::Type::Element:
    case XMLNode::Type::ProcessingInstruction:
    case XMLNode::Type::XMLDeclaration: return target.tagName() == parsedNode.tagName();

    case XMLNode::Type::Document:
    case XMLNode::Type::Data:
    case XMLNode::Type::CData:
    case XMLNode::Type::Comment:
    case XMLNode::Type::DocType: return true;
  }

  UTILS_UNREACHABLE();
}

bool HasCompatibleSubtreeShape(const XMLNode& target, const XMLNode& parsedNode) {
  std::vector<std::pair<XMLNode, XMLNode>> pending{{target, parsedNode}};
  while (!pending.empty()) {
    const auto [current, parsed] = pending.back();
    pending.pop_back();
    if (!HasCompatibleNodeIdentity(current, parsed)) {
      return false;
    }
    std::optional<XMLNode> currentChild = current.firstChild();
    std::optional<XMLNode> parsedChild = parsed.firstChild();
    while (currentChild && parsedChild) {
      pending.emplace_back(*currentChild, *parsedChild);
      currentChild = currentChild->nextSibling();
      parsedChild = parsedChild->nextSibling();
    }
    if (currentChild || parsedChild) {
      return false;
    }
  }
  return true;
}

/// Whether \p node, parsed from its new source, fits into the tree-depth limit below \p parent.
bool FitsTreeDepthLimit(XMLDocument& document, const XMLNode& parent, const XMLNode& node) {
  const int limit = document.registry().ctx().get<XMLDocumentContext>().maximumSourceEditTreeDepth;
  const std::size_t parentDepth = ElementDepth(parent);
  const std::size_t subtreeDepth = MaximumElementDepth(node, 1);
  return limit >= 0 && subtreeDepth <= std::numeric_limits<std::size_t>::max() - parentDepth &&
         parentDepth + subtreeDepth <= static_cast<std::size_t>(limit);
}

std::optional<ParseDiagnostic> ValidateStructuralTreeLimits(
    XMLDocument& document, const XMLNode& parent, const XMLNode& node, const XMLNode& parsedNode,
    bool syncByPosition, const UntouchedNodeRanges& untouched, SourceRange diagnosticRange) {
  const auto& context = document.registry().ctx().get<XMLDocumentContext>();
  TreeChange change;
  if (syncByPosition) {
    change.added.attributes = CountSubtree(parsedNode).attributes;
    change.removed.attributes = CountSubtree(node).attributes;
  } else {
    CountReplacedAttributes(change, node, parsedNode);
    CountReplacedChildren(change, node, parsedNode, /*sourceOffsetBase=*/0, untouched);
  }
  const TreeCounts counts = CountDocumentAfter(document, change, CountedNodes::Live);
  if (counts.nodes > context.maximumSourceEditTreeNodes) {
    return MakeEditDiagnostic("Structural edit exceeds the document tree-node limit",
                              diagnosticRange);
  }

  const std::size_t outsideDepth =
      MaximumElementDepth(document.root(), 0, node.entityHandle().entity());
  if (!FitsTreeDepthLimit(document, parent, parsedNode) ||
      outsideDepth > static_cast<std::size_t>(context.maximumSourceEditTreeDepth)) {
    return MakeEditDiagnostic("Structural edit exceeds the document tree-depth limit",
                              diagnosticRange);
  }

  if (counts.attributes > context.maximumSourceEditTotalAttributes) {
    return MakeEditDiagnostic("Structural edit exceeds the document total-attribute limit",
                              diagnosticRange);
  }
  return std::nullopt;
}

bool SyncSourceLocationsFromParsedByPosition(XMLNode& target, const XMLNode& parsedNode,
                                             std::size_t sourceOffsetBase) {
  if (!HasCompatibleNodeIdentity(target, parsedNode)) {
    return false;
  }

  std::vector<XMLNode> targetChildren;
  for (std::optional<XMLNode> child = target.firstChild(); child.has_value();
       child = child->nextSibling()) {
    targetChildren.push_back(*child);
  }

  std::vector<XMLNode> parsedChildren;
  for (std::optional<XMLNode> child = parsedNode.firstChild(); child.has_value();
       child = child->nextSibling()) {
    parsedChildren.push_back(*child);
  }

  if (targetChildren.size() != parsedChildren.size()) {
    return false;
  }

  if (target.type() == XMLNode::Type::Element || target.type() == XMLNode::Type::XMLDeclaration) {
    SyncAttributesFromParsed(target, parsedNode);
    SyncAttributeSourceLocationsFromParsed(target, parsedNode, sourceOffsetBase);
  }

  SyncValueFromParsed(target, parsedNode);
  SetSourceOffsetsFromParsed(target, parsedNode, sourceOffsetBase);

  for (std::size_t index = 0; index < targetChildren.size(); ++index) {
    if (!SyncSourceLocationsFromParsedByPosition(targetChildren[index], parsedChildren[index],
                                                 sourceOffsetBase)) {
      return false;
    }
  }

  return true;
}

XMLNode CloneParsedNodeInto(XMLDocument& document, const XMLNode& parsedNode,
                            std::size_t sourceOffsetBase) {
  XMLNode clone = [&]() {
    switch (parsedNode.type()) {
      case XMLNode::Type::Element:
        return XMLNode::CreateElementNode(document, parsedNode.tagName());
      case XMLNode::Type::Data:
        return XMLNode::CreateDataNode(document, parsedNode.value().value_or(RcString("")));
      case XMLNode::Type::CData:
        return XMLNode::CreateCDataNode(document, parsedNode.value().value_or(RcString("")));
      case XMLNode::Type::Comment:
        return XMLNode::CreateCommentNode(document, parsedNode.value().value_or(RcString("")));
      case XMLNode::Type::DocType:
        return XMLNode::CreateDocTypeNode(document, parsedNode.value().value_or(RcString("")));
      case XMLNode::Type::ProcessingInstruction:
        return XMLNode::CreateProcessingInstructionNode(document, parsedNode.tagName().name,
                                                        parsedNode.value().value_or(RcString("")));
      case XMLNode::Type::XMLDeclaration: return XMLNode::CreateXMLDeclarationNode(document);
      case XMLNode::Type::Document: break;
    }

    UTILS_UNREACHABLE();
  }();

  SyncNodeFromParsed(document, clone, parsedNode, sourceOffsetBase);
  return clone;
}

void ReplaceChildrenFromParsedNode(XMLDocument& document, XMLNode& target,
                                   const XMLNode& parsedTarget, std::size_t sourceOffsetBase,
                                   std::vector<XMLMutation>* mutations, ReparseScope mutationScope,
                                   const UntouchedNodeRanges& untouched) {
  const ChildMatches matches = MatchChildren(target, parsedTarget, sourceOffsetBase, untouched);
  for (const XMLNode& child : matches.oldChildren) {
    target.removeChild(child);
  }

  std::size_t position = 0;
  for (std::optional<XMLNode> child = parsedTarget.firstChild(); child.has_value();
       child = child->nextSibling()) {
    std::optional<XMLNode> nodeToAppend;
    bool reusedExistingChild = false;
    if (const std::optional<std::size_t> oldIndex = matches.oldIndexes[position++]) {
      nodeToAppend = matches.oldChildren[*oldIndex];
      reusedExistingChild = true;
      SyncNodeFromParsed(document, *nodeToAppend, *child, sourceOffsetBase, mutations,
                         mutationScope, untouched);
    } else {
      nodeToAppend = CloneParsedNodeInto(document, *child, sourceOffsetBase);
    }

    target.appendChildWithoutReport(*nodeToAppend);
    if (mutations != nullptr && !reusedExistingChild) {
      mutations->push_back(XMLMutation{
          .kind = XMLMutation::Kind::NodeInserted,
          .node = *nodeToAppend,
          .attributeName = XMLQualifiedName(""),
          .value = std::nullopt,
          .scope = mutationScope,
      });
    }
  }

  for (std::size_t index = 0; index < matches.oldChildren.size(); ++index) {
    if (!matches.reused[index]) {
      ClearSourceLocationsRecursive(matches.oldChildren[index]);
      if (mutations != nullptr) {
        mutations->push_back(XMLMutation{
            .kind = XMLMutation::Kind::NodeRemoved,
            .node = matches.oldChildren[index],
            .attributeName = XMLQualifiedName(""),
            .value = std::nullopt,
            .scope = mutationScope,
        });
      }
    }
  }

  SyncValueFromParsed(target, parsedTarget, mutations, mutationScope);
}

void AppendAttributeMutations(XMLNode& node, const AttributeMap& currentAttributes,
                              const AttributeMap& reparsedAttributes,
                              ApplySourceEditResult& result) {
  for (const auto& [name, value] : currentAttributes) {
    if (!reparsedAttributes.contains(name)) {
      node.removeAttribute(name);
      result.mutations.push_back(XMLMutation{
          .kind = XMLMutation::Kind::AttributeRemoved,
          .node = node,
          .attributeName = name,
          .value = std::nullopt,
          .scope = ReparseScope::OpeningTag,
      });
    }
  }

  for (const auto& [name, value] : reparsedAttributes) {
    const auto currentIt = currentAttributes.find(name);
    if (currentIt == currentAttributes.end() || currentIt->second != value) {
      node.setAttribute(name, value);
      result.mutations.push_back(XMLMutation{
          .kind = XMLMutation::Kind::AttributeSet,
          .node = node,
          .attributeName = name,
          .value = value,
          .scope = ReparseScope::OpeningTag,
      });
    }
  }
}

/// True if a failed reparse inside the parent of the text node \p text is still pending, and an
/// edit of only the text at \p range would not clear it: it reaches further than the text, or \p
/// range starts right behind it, so that the new text can complete a broken tag. False if the
/// opening tag of the parent itself is broken.
bool HasPendingFailureAroundText(const XMLDocument& document, const XMLNode& text,
                                 SourceEditRange range) {
  const auto& spans = document.sharedRegistry()->ctx().get<XMLDocumentContext>().unreparsedSpans;
  if (spans.empty()) {
    return false;
  }
  const std::optional<ElementSubtreeEdit> element = GetElementSubtreeEdit(document, range);
  if (!element.has_value() || text.parentElement() != element->node) {
    return false;
  }
  const std::optional<SourceEditRange> textRange = NodeSpanInCurrentCoords(text);
  const std::optional<SourceEditRange> parentRange = NodeSpanInCurrentCoords(element->node);
  if (!textRange.has_value() || !parentRange.has_value()) {
    return false;
  }
  return std::any_of(spans.begin(), spans.end(), [&](const auto& span) {
    const bool overlaps = span.start < textRange->end && textRange->start < span.end;
    const bool endsAtEdit = span.end == textRange->start && span.end == range.start;
    return (overlaps || endsAtEdit) && !SpanCoveredBy(span, textRange->start, textRange->end) &&
           SpanCoveredBy(span, parentRange->start, parentRange->end);
  });
}

/// True if \p text has anything other than characters and entity references.
bool HasMarkup(std::string_view text) {
  bool hasMarkup = false;
  Tokenize(text, [&hasMarkup](const XMLToken& token) {
    hasMarkup |= token.type != XMLTokenType::TextContent && token.type != XMLTokenType::EntityRef;
  });
  return hasMarkup;
}

/**
 * True if the edit can change which nodes the parent of the text has, so that its element has to be
 * parsed again instead of the text: the edit leaves no text, or the text then contains markup. The
 * markup can also be a tag that is closed in another text of the element.
 */
bool TextEditChangesStructure(const XMLDocument& document, const TextNodeEdit& edit,
                              SourceEditRange range, std::string_view replacement) {
  if (edit.kind != TextNodeEditKind::ParsedPcdata) {
    return false;
  }
  const std::optional<SourceEditRange> textRange = GetTextNodeSourceRange(document, edit);
  if (!textRange.has_value() || !ContainsEditRange(*textRange, range)) {
    return false;
  }

  const std::string_view source = document.source();
  const std::string_view before = source.substr(textRange->start, range.start - textRange->start);
  const std::string_view after = source.substr(range.end, textRange->end - range.end);
  if (before.empty() && replacement.empty() && after.empty()) {
    return true;
  }
  return HasMarkup(before) || HasMarkup(replacement) || HasMarkup(after) ||
         HasPendingFailureAroundText(document, edit.node, range);
}

SourceEditClassification ClassifySourceEdit(const XMLDocument& document, SourceEditRange range,
                                            std::string_view replacement) {
  SourceEditClassification classification;
  const auto& context = document.sharedRegistry()->ctx().get<XMLDocumentContext>();
  if (!XMLParser::SourceOptions(document).has_value() || context.declaredDoctypeInternalSubset ||
      context.sourceRequiresDocumentEntityParser || context.sourceRequiresDocumentReparse) {
    return classification;
  }
  classification.attribute = GetAttributeValueEdit(document, range);
  if (classification.attribute.has_value()) {
    classification.scope = ReparseScope::AttributeValue;
  } else if ((classification.openingTag = GetOpeningTagEdit(document, range)).has_value()) {
    classification.scope = ReparseScope::OpeningTag;
  } else {
    classification.textNode = GetTextNodeEdit(document, range);
    if (!classification.textNode.has_value() ||
        TextEditChangesStructure(document, *classification.textNode, range, replacement)) {
      classification.elementSubtree = GetElementSubtreeEdit(document, range);
    }
    if (classification.elementSubtree.has_value()) {
      classification.replacedTextNode = std::exchange(classification.textNode, std::nullopt);
      classification.scope = ReparseScope::ElementSubtree;
    } else if (classification.textNode.has_value()) {
      classification.scope = ReparseScope::TextNode;
    }
  }
  return classification;
}

bool ProspectiveFragmentFits(std::size_t retainedBytes, std::size_t replacementBytes,
                             std::size_t maximumSourceSize) {
  if (replacementBytes > maximumSourceSize) {
    return false;
  }
  return retainedBytes <= maximumSourceSize - replacementBytes;
}

std::optional<std::string> BuildProspectiveFragment(std::string_view source, SourceEditRange range,
                                                    std::size_t fragmentStart,
                                                    std::size_t fragmentEnd,
                                                    std::string_view replacement,
                                                    std::size_t maximumSourceSize) {
  const std::size_t removedBytes = range.end - range.start;
  const std::size_t retainedBytes = fragmentEnd - fragmentStart - removedBytes;
  if (!ProspectiveFragmentFits(retainedBytes, replacement.size(), maximumSourceSize)) {
    return std::nullopt;
  }

  std::string prospective;
  prospective.reserve(retainedBytes + replacement.size());
  prospective.append(source.substr(fragmentStart, range.start - fragmentStart));
  prospective.append(replacement);
  prospective.append(source.substr(range.end, fragmentEnd - range.end));
  return prospective;
}

std::optional<LimitRefusal> IncrementalLimitParseDiagnostic(const ParseDiagnostic& diagnostic,
                                                            SourceRange range) {
  const std::string_view reason = diagnostic.reason;
  if (reason == "Maximum element count exceeded") {
    return MakeEditDiagnostic("Incremental source edit exceeds the document tree-node limit",
                              range);
  }
  if (reason == "Maximum element nesting depth exceeded") {
    return MakeEditDiagnostic("Incremental source edit exceeds the document tree-depth limit",
                              range);
  }
  if (reason == "Maximum total attribute count exceeded") {
    return MakeEditDiagnostic("Incremental source edit exceeds the document total-attribute limit",
                              range);
  }
  if (reason == "Maximum attributes-per-element count exceeded") {
    return MakeEditDiagnostic(
        "Incremental source edit exceeds the document per-element attribute limit", range);
  }
  if (reason == "XML source exceeds maximum input size") {
    return MakeEditDiagnostic("Incremental source edit exceeds the document input-size limit",
                              range);
  }
  return std::nullopt;
}

std::optional<XMLNode> SingleMatchingElement(XMLDocument& parsedDocument,
                                             const XMLQualifiedNameRef& expectedName) {
  std::optional<XMLNode> parsedNode = parsedDocument.root().firstChild();
  if (!parsedNode.has_value() || parsedNode->type() != XMLNode::Type::Element ||
      parsedNode->nextSibling().has_value() || parsedNode->tagName() != expectedName) {
    return std::nullopt;
  }
  return parsedNode;
}

struct StructuralReparse {
  XMLDocument document;
  XMLNode node;  //!< Handle owned by document.
  bool syncByPosition;
  UntouchedNodeRanges untouched;  //!< Descendants to keep, with offsets relative to `node`.
};

ParseResult<StructuralReparse> ParseStructuralSubtree(XMLDocument& document, const XMLNode& parent,
                                                      const XMLNode& node, std::string_view source,
                                                      SourceEditRange sourceRange,
                                                      SourceRange diagnosticRange,
                                                      RcString missingElementReason,
                                                      UntouchedNodeRanges untouched = {}) {
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseElement(
      source, IncrementalReparseOptions(document, source.size()));
  if (parsed.hasError()) {
    return RebaseDiagnosticToDirtyRange(std::move(parsed).error(), sourceRange);
  }
  std::optional<XMLNode> parsedNode = SingleMatchingElement(parsed.result(), node.tagName());
  if (!parsedNode) {
    return MakeEditDiagnostic(std::move(missingElementReason), diagnosticRange);
  }
  const bool syncByPosition = HasCompatibleSubtreeShape(node, *parsedNode);
  if (auto diagnostic = ValidateStructuralTreeLimits(document, parent, node, *parsedNode,
                                                     syncByPosition, untouched, diagnosticRange)) {
    return *diagnostic;
  }
  return StructuralReparse{std::move(parsed.result()), *parsedNode, syncByPosition,
                           std::move(untouched)};
}

/// Reconcile the moved \p node with its reparse at \p sourceOffset, its new place in the source.
void SyncMovedNode(XMLDocument& document, XMLNode& node, StructuralReparse& reparse,
                   std::size_t sourceOffset) {
  for (auto& [entity, range] : reparse.untouched) {
    range.start += sourceOffset;
    range.end += sourceOffset;
  }
  SyncNodeFromParsed(document, node, reparse.node, sourceOffset, /*mutations=*/nullptr,
                     ReparseScope::Document, reparse.untouched);
}

/// How replacing \p node with \p parsedNode under a renamed tag changes the tree. Children shaped
/// like the parsed ones move into the new element unchanged. Otherwise children in \p untouched and
/// children with matching ids are reused, and the rest are cloned.
TreeChange CountRename(const XMLNode& node, const XMLNode& parsedNode, bool reuseChildren,
                       std::size_t sourceOffsetBase, const UntouchedNodeRanges& untouched) {
  const TreeCounts oldElement{.nodes = 1, .attributes = AttributeCount(node)};
  TreeChange change{.added = {.nodes = 1, .attributes = AttributeCount(parsedNode)},
                    .removed = oldElement,
                    .retained = IsRetainedWhenDetached(node) ? oldElement : TreeCounts{}};
  if (!reuseChildren) {
    CountReplacedChildren(change, node, parsedNode, sourceOffsetBase, untouched);
  }
  return change;
}

/// Tree limits for replacing an element with \p parsedNode under a renamed tag, where \p change
/// comes from \ref CountRename.
std::optional<ParseDiagnostic> ValidateOpeningTagRenameLimits(
    XMLDocument& document, const XMLNode& parent, const XMLNode& parsedNode, bool reuseChildren,
    const TreeChange& change, CountedNodes counted, SourceRange diagnosticRange) {
  const auto& context = document.registry().ctx().get<XMLDocumentContext>();
  const TreeCounts counts = CountDocumentAfter(document, change, counted);
  if (counts.nodes > context.maximumSourceEditTreeNodes) {
    return MakeEditDiagnostic("Structural edit exceeds the document tree-node limit",
                              diagnosticRange);
  }

  if (!reuseChildren && !FitsTreeDepthLimit(document, parent, parsedNode)) {
    return MakeEditDiagnostic("Structural edit exceeds the document tree-depth limit",
                              diagnosticRange);
  }

  if (counts.attributes > context.maximumSourceEditTotalAttributes) {
    return MakeEditDiagnostic("Structural edit exceeds the document total-attribute limit",
                              diagnosticRange);
  }
  return std::nullopt;
}

/// Whether every child of \p node matches the parsed child at the same position, so a renamed
/// element can keep its existing children.
bool ChildrenMatchByPosition(const XMLNode& node, const XMLNode& parsedNode) {
  std::optional<XMLNode> child = node.firstChild();
  std::optional<XMLNode> parsedChild = parsedNode.firstChild();
  for (; child && parsedChild;
       child = child->nextSibling(), parsedChild = parsedChild->nextSibling()) {
    if (!HasCompatibleSubtreeShape(*child, *parsedChild)) {
      return false;
    }
  }
  return !child && !parsedChild;
}

/// Whole-element parse of an element whose opening tag was renamed.
struct RenamedElementParse {
  XMLDocument document;
  XMLNode node;  //!< Handle owned by document.
};

/// Parse the whole element whose opening tag was renamed, or report why it no longer parses as a
/// single element, such as a closing tag that no longer matches.
ParseResult<RenamedElementParse> ParseRenamedElement(XMLDocument& document,
                                                     std::string_view fragment,
                                                     std::size_t fragmentStart,
                                                     SourceRange diagnosticRange) {
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseElement(
      fragment, IncrementalReparseOptions(document, fragment.size()));
  if (parsed.hasError()) {
    return RebaseDiagnosticToDirtyRange(
        std::move(parsed).error(),
        SourceEditRange{.start = fragmentStart, .end = fragmentStart + fragment.size()});
  }
  std::optional<XMLNode> parsedNode = parsed.result().root().firstChild();
  if (!parsedNode.has_value() || parsedNode->type() != XMLNode::Type::Element ||
      parsedNode->nextSibling().has_value()) {
    return MakeEditDiagnostic("Opening tag rename did not produce one element", diagnosticRange);
  }
  return RenamedElementParse{std::move(parsed.result()), *parsedNode};
}

/// The parent that a renamed element is replaced within, or nullopt for the document element,
/// which a source edit does not replace.
std::optional<XMLNode> RenameParent(const XMLNode& node) {
  std::optional<XMLNode> parent = node.parentElement();
  if (!parent.has_value() || parent->type() != XMLNode::Type::Element) {
    return std::nullopt;
  }
  return parent;
}

/// Limits for an opening-tag edit that renames its element, checked against the prospective whole
/// element before any bytes change. Malformed results are reported once the edit applies.
std::optional<LimitRefusal> PreflightOpeningTagRename(XMLDocument& document, XMLSourceStore& store,
                                                      const OpeningTagEdit& edit,
                                                      SourceEditRange range,
                                                      const XMLEditIntent& intent) {
  const std::optional<SourceEditRange> nodeSpan = NodeSpanInCurrentCoords(edit.node);
  const std::optional<XMLNode> parent = RenameParent(edit.node);
  if (!nodeSpan.has_value() || !parent.has_value() || nodeSpan->start > range.start ||
      range.end > nodeSpan->end) {
    return std::nullopt;
  }
  std::optional<std::string> prospective =
      BuildProspectiveFragment(document.source(), range, nodeSpan->start, nodeSpan->end,
                               intent.replacement, store.resourceLimits().maximumSourceSize);
  if (!prospective.has_value()) {
    return std::nullopt;
  }
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseElement(
      *prospective, IncrementalReparseOptions(document, prospective->size()));
  if (parsed.hasError()) {
    return IncrementalLimitParseDiagnostic(parsed.error(), intent.range);
  }
  std::optional<XMLNode> parsedNode = parsed.result().root().firstChild();
  if (!parsedNode.has_value() || parsedNode->type() != XMLNode::Type::Element ||
      parsedNode->nextSibling().has_value()) {
    return std::nullopt;
  }
  const bool reuseChildren = ChildrenMatchByPosition(edit.node, *parsedNode);
  const TreeChange change =
      CountRename(edit.node, *parsedNode, reuseChildren, nodeSpan->start,
                  CollectUntouchedNodes(edit.node, range, intent.replacement.size()));
  return RefuseAtLimit([&](CountedNodes counted) {
    return ValidateOpeningTagRenameLimits(document, *parent, *parsedNode, reuseChildren, change,
                                          counted, intent.range);
  });
}

std::optional<LimitRefusal> PreflightOpeningTagEdit(XMLDocument& document, XMLSourceStore& store,
                                                    const OpeningTagEdit& edit,
                                                    SourceEditRange range,
                                                    const XMLEditIntent& intent) {
  std::optional<std::string> prospective =
      BuildProspectiveFragment(document.source(), range, edit.tagStart, edit.tagEnd,
                               intent.replacement, store.resourceLimits().maximumSourceSize);
  if (!prospective.has_value()) {
    return std::nullopt;
  }
  if (const std::optional<std::size_t> tagEnd = FindOpeningTagEnd(*prospective, 0)) {
    prospective->resize(*tagEnd);
  }

  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseOpeningTag(
      *prospective, IncrementalReparseOptions(document, prospective->size()));
  if (parsed.hasError()) {
    return IncrementalLimitParseDiagnostic(parsed.error(), intent.range);
  }

  std::optional<XMLNode> parsedNode = SingleMatchingElement(parsed.result(), edit.node.tagName());
  if (!parsedNode.has_value()) {
    return PreflightOpeningTagRename(document, store, edit, range, intent);
  }
  if (edit.elementParses) {
    return std::nullopt;  // The limits are checked for the whole element.
  }
  TreeChange change;
  CountReplacedAttributes(change, edit.node, *parsedNode);
  return RefuseAtLimit([&](CountedNodes counted) {
    return ValidateOpeningTagAttributeLimit(document, change, counted, intent.range);
  });
}

std::optional<std::pair<std::size_t, std::size_t>> ElementSubtreeOffsets(
    const ElementSubtreeEdit& edit, SourceEditRange range) {
  const std::optional<SourceRange> location = edit.node.getNodeLocation();
  if (!location.has_value() || !location->start.offset.has_value() ||
      !location->end.offset.has_value() || *location->start.offset > range.start ||
      range.end > *location->end.offset) {
    return std::nullopt;
  }
  return std::pair(*location->start.offset, *location->end.offset);
}

std::optional<LimitRefusal> PreflightElementSubtreeEdit(XMLDocument& document,
                                                        XMLSourceStore& store,
                                                        ElementSubtreeEdit& edit,
                                                        SourceEditRange range,
                                                        const XMLEditIntent& intent) {
  const std::optional<std::pair<std::size_t, std::size_t>> offsets =
      ElementSubtreeOffsets(edit, range);
  if (!offsets.has_value()) {
    return std::nullopt;
  }

  std::optional<std::string> prospective =
      BuildProspectiveFragment(document.source(), range, offsets->first, offsets->second,
                               intent.replacement, store.resourceLimits().maximumSourceSize);
  if (!prospective.has_value()) {
    return std::nullopt;
  }

  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseElement(
      *prospective, IncrementalReparseOptions(document, prospective->size()));
  if (parsed.hasError()) {
    return IncrementalLimitParseDiagnostic(parsed.error(), intent.range);
  }

  std::optional<XMLNode> parsedNode = SingleMatchingElement(parsed.result(), edit.node.tagName());
  if (!parsedNode.has_value()) {
    return std::nullopt;
  }
  edit.untouched = CollectUntouchedNodes(edit.node, range, intent.replacement.size());
  TreeChange change;
  if (edit.includesOpeningTag) {
    CountReplacedAttributes(change, edit.node, *parsedNode);
  }
  CountReplacedChildren(change, edit.node, *parsedNode, offsets->first, edit.untouched);
  return RefuseAtLimit([&](CountedNodes counted) {
    return ValidateIncrementalTreeLimits(document, edit.node, *parsedNode, change, counted,
                                         intent.range);
  });
}

/// True if the source at \p span is exactly one element once \p range in it is replaced.
bool ParsesAsElement(XMLDocument& document, const XMLSourceStore& store, SourceEditRange span,
                     SourceEditRange range, std::string_view replacement) {
  const std::optional<std::string> fragment =
      BuildProspectiveFragment(document.source(), range, span.start, span.end, replacement,
                               store.resourceLimits().maximumSourceSize);
  if (!fragment.has_value()) {
    return false;
  }
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseElement(
      *fragment, IncrementalReparseOptions(document, fragment->size()));
  if (parsed.hasError()) {
    return false;
  }
  const std::optional<XMLNode> node = parsed.result().root().firstChild();
  if (!node.has_value() || node->type() != XMLNode::Type::Element ||
      node->nextSibling().has_value()) {
    return false;
  }
  // The parser skips whitespace behind the element.
  const std::optional<SourceRange> location = node->getNodeLocation();
  return location.has_value() && location->end.offset == fragment->size();
}

/// True if a failed reparse is still pending in \p element that reaches behind \p tagEnd.
bool HasPendingFailureInContent(const XMLDocument& document, SourceEditRange element,
                                std::size_t tagEnd) {
  const auto& spans = document.sharedRegistry()->ctx().get<XMLDocumentContext>().unreparsedSpans;
  return std::any_of(spans.begin(), spans.end(), [&](const auto& span) {
    return span.end > tagEnd && SpanCoveredBy(span, element.start, element.end);
  });
}

/// The parent element of \p node if its source is well formed once \p range in it is replaced.
std::optional<XMLNode> ParentThatParses(XMLDocument& document, const XMLSourceStore& store,
                                        const XMLNode& node, SourceEditRange range,
                                        std::string_view replacement) {
  const std::optional<XMLNode> parent = RenameParent(node);
  if (!parent.has_value()) {
    return std::nullopt;
  }
  const std::optional<SourceEditRange> span = NodeSpanInCurrentCoords(*parent);
  if (!span.has_value() || !ParsesAsElement(document, store, *span, range, replacement)) {
    return std::nullopt;
  }
  return parent;
}

/**
 * Make an opening tag edit include the content if the tag ends elsewhere after the edit, so that
 * source moves between the tag and the content, or if it repairs an element that had such an edit.
 *
 * The edit then parses the whole element again. If the replacement goes on behind a self-closing
 * tag, so that the element is no longer all of it, the parent is parsed again instead.
 */
void IncludeContentInOpeningTagEdit(XMLDocument& document, const XMLSourceStore& store,
                                    SourceEditClassification& classification, SourceEditRange range,
                                    std::string_view replacement) {
  OpeningTagEdit& edit = *classification.openingTag;
  const std::optional<SourceEditRange> element = NodeSpanInCurrentCoords(edit.node);
  if (!element.has_value() || element->end < edit.tagEnd) {
    return;
  }
  const std::optional<std::string> tag =
      BuildProspectiveFragment(document.source(), range, edit.tagStart, edit.tagEnd, replacement,
                               store.resourceLimits().maximumSourceSize);
  if (!tag.has_value()) {
    return;
  }
  const std::optional<std::size_t> newTagEnd = FindOpeningTagEnd(*tag, 0);
  if (newTagEnd == tag->size() && !HasPendingFailureInContent(document, *element, edit.tagEnd)) {
    return;
  }

  edit.elementParses = ParsesAsElement(document, store, *element, range, replacement);
  if (!edit.elementParses) {
    if (!newTagEnd.has_value() || newTagEnd == tag->size()) {
      return;
    }
    if (const std::optional<XMLNode> parent =
            ParentThatParses(document, store, edit.node, range, replacement)) {
      classification = SourceEditClassification{
          .elementSubtree =
              ElementSubtreeEdit{.node = *parent, .untouched = {}, .includesOpeningTag = false},
          .scope = ReparseScope::ElementSubtree};
      return;
    }
  }
  edit.elementEnd = element->end - (range.end - range.start) + replacement.size();
  classification.elementSubtree =
      ElementSubtreeEdit{.node = edit.node, .untouched = {}, .includesOpeningTag = true};
  classification.scope = ReparseScope::ElementSubtree;
}

std::optional<LimitRefusal> PreflightSourceEdit(XMLDocument& document, XMLSourceStore& store,
                                                SourceEditClassification& classification,
                                                SourceEditRange range,
                                                const XMLEditIntent& intent) {
  if (classification.openingTag.has_value()) {
    IncludeContentInOpeningTagEdit(document, store, classification, range, intent.replacement);
  }
  if (classification.openingTag.has_value()) {
    std::optional<LimitRefusal> refusal =
        PreflightOpeningTagEdit(document, store, *classification.openingTag, range, intent);
    if (refusal.has_value()) {
      return refusal;
    }
  }
  if (classification.elementSubtree.has_value()) {
    std::optional<LimitRefusal> refusal =
        PreflightElementSubtreeEdit(document, store, *classification.elementSubtree, range, intent);
    if (!refusal.has_value() || !classification.replacedTextNode.has_value()) {
      return refusal;
    }
    // Edit only the text, which reports the markup that it cannot hold, so that the source keeps
    // what the user typed.
    classification = SourceEditClassification{.textNode = classification.replacedTextNode,
                                              .scope = ReparseScope::TextNode};
  }
  return std::nullopt;
}

/**
 * Apply an opening-tag edit that renamed its element by replacing the element, in place among its
 * siblings, with a new element of the parsed name, the way a parse of the edited source would
 * build it. The whole element is parsed again so a closing tag that no longer matches is reported
 * instead of applied. Children unchanged by the edit move into the new element and keep their
 * identity.
 */
ApplySourceEditResult ApplyOpeningTagRename(XMLDocument& document, const XMLEditIntent& intent,
                                            const OpeningTagEdit& edit,
                                            ApplySourceEditResult result) {
  XMLNode oldNode = edit.node;
  const std::optional<XMLNode> maybeParent = RenameParent(oldNode);
  if (!maybeParent.has_value()) {
    result.diagnostic = MakeEditDiagnostic("The document element cannot be renamed", intent.range);
    return result;
  }
  XMLNode parent = *maybeParent;
  const std::optional<SourceEditRange> nodeSpan = NodeSpanInCurrentCoords(oldNode);
  if (!nodeSpan.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Opening tag edit left the node source range unavailable", intent.range);
    return result;
  }

  ParseResult<RenamedElementParse> parsed = ParseRenamedElement(
      document, document.source().substr(nodeSpan->start, nodeSpan->end - nodeSpan->start),
      nodeSpan->start, intent.range);
  if (parsed.hasError()) {
    result.diagnostic = std::move(parsed).error();
    return result;
  }
  const XMLNode& parsedNode = parsed.result().node;
  const bool reuseChildren = ChildrenMatchByPosition(oldNode, parsedNode);
  const UntouchedNodeRanges untouched = CollectDescendantRanges(oldNode, /*base=*/0);
  if (std::optional<ParseDiagnostic> diagnostic = ValidateOpeningTagRenameLimits(
          document, parent, parsedNode, reuseChildren,
          CountRename(oldNode, parsedNode, reuseChildren, nodeSpan->start, untouched),
          CountedNodes::Live, intent.range)) {
    result.diagnostic = std::move(diagnostic);
    return result;
  }

  XMLNode renamed = XMLNode::CreateElementNode(document, parsedNode.tagName());
  SyncAttributesFromParsed(renamed, parsedNode);
  SyncAttributeSourceLocationsFromParsed(renamed, parsedNode, nodeSpan->start);
  if (reuseChildren) {
    std::vector<XMLNode> children;
    for (std::optional<XMLNode> child = oldNode.firstChild(); child.has_value();
         child = child->nextSibling()) {
      children.push_back(*child);
    }
    std::optional<XMLNode> parsedChild = parsedNode.firstChild();
    for (XMLNode& child : children) {
      renamed.appendChildWithoutReport(child);
      (void)SyncSourceLocationsFromParsedByPosition(child, *parsedChild, nodeSpan->start);
      parsedChild = parsedChild->nextSibling();
    }
  } else {
    // Children differ in shape, for example when the reparse keeps a comment the initial parse
    // dropped: reconcile them by source range, then by id.
    while (std::optional<XMLNode> child = oldNode.firstChild()) {
      renamed.appendChildWithoutReport(*child);
    }
    ReplaceChildrenFromParsedNode(document, renamed, parsedNode, nodeSpan->start,
                                  /*mutations=*/nullptr, ReparseScope::Document, untouched);
  }
  SyncValueFromParsed(renamed, parsedNode);
  SetSourceOffsetsFromParsed(renamed, parsedNode, nodeSpan->start);

  parent.replaceChildWithoutReport(renamed, oldNode);
  ClearSourceLocationsRecursive(oldNode);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeInserted,
      .node = renamed,
      .attributeName = XMLQualifiedName(""),
      .value = std::nullopt,
      .scope = ReparseScope::OpeningTag,
  });
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeRemoved,
      .node = oldNode,
      .attributeName = XMLQualifiedName(""),
      .value = std::nullopt,
      .scope = ReparseScope::OpeningTag,
  });
  return result;
}

bool MayBeOmittedFromLiveTree(const XMLNode& node) {
  // XML options omit comments/instructions; SVG projection also removes text nodes after capture.
  return node.type() == XMLNode::Type::Comment ||
         node.type() == XMLNode::Type::ProcessingInstruction ||
         node.type() == XMLNode::Type::Data || node.type() == XMLNode::Type::CData;
}

bool MatchesProjectedText(const XMLNode& parsed, std::size_t sourceOffsetBase,
                          const std::vector<XMLNode::ProjectedTextChild>& projectedText) {
  const auto parsedSpan = NodeSpanInCurrentCoords(parsed);
  if (!parsedSpan.has_value() ||
      parsedSpan->start > std::numeric_limits<std::size_t>::max() - sourceOffsetBase) {
    return false;
  }
  const std::size_t start = sourceOffsetBase + parsedSpan->start;
  const auto found = std::lower_bound(projectedText.begin(), projectedText.end(), start,
                                      [](const XMLNode::ProjectedTextChild& node,
                                         std::size_t offset) { return node.start < offset; });
  if (found == projectedText.end() || found->type != parsed.type() ||
      std::optional<RcString>(found->value) != parsed.value()) {
    return false;
  }
  return found->start == start && found->end >= sourceOffsetBase &&
         found->end - sourceOffsetBase == parsedSpan->end;
}

/// Whether a parsed-only filtered node occurs before the next live node \p live, which has the
/// source range \p liveSpan.
bool CanSkipFilteredParsedNode(const XMLNode& parsed, const std::optional<XMLNode>& live,
                               const std::optional<SourceEditRange>& liveSpan,
                               std::size_t sourceOffsetBase,
                               const std::vector<XMLNode::ProjectedTextChild>& projectedText) {
  if (!MayBeOmittedFromLiveTree(parsed)) {
    return false;
  }
  if ((parsed.type() == XMLNode::Type::Data || parsed.type() == XMLNode::Type::CData) &&
      !MatchesProjectedText(parsed, sourceOffsetBase, projectedText)) {
    return false;
  }
  const auto parsedSpan = NodeSpanInCurrentCoords(parsed);
  if (!parsedSpan.has_value()) {
    return false;
  }
  if (!live.has_value()) {
    return true;
  }
  return liveSpan.has_value() && liveSpan->start >= sourceOffsetBase &&
         parsedSpan->end <= liveSpan->start - sourceOffsetBase;
}

/// Retained filtered-node types must correspond to the same source span, even if duplicated.
bool RetainedFilteredNodeMatchesSource(const XMLNode& live, const XMLNode& parsed,
                                       std::size_t sourceOffsetBase) {
  if (!MayBeOmittedFromLiveTree(live)) {
    return true;
  }
  const auto liveSpan = NodeSpanInCurrentCoords(live);
  const auto parsedSpan = NodeSpanInCurrentCoords(parsed);
  return liveSpan.has_value() && parsedSpan.has_value() && liveSpan->start >= sourceOffsetBase &&
         liveSpan->start - sourceOffsetBase == parsedSpan->start &&
         liveSpan->end - sourceOffsetBase == parsedSpan->end;
}

bool QueueComparableChildren(const XMLNode& live, const XMLNode& parsed,
                             std::size_t sourceOffsetBase,
                             std::vector<std::pair<XMLNode, XMLNode>>& pending) {
  const std::vector<XMLNode::ProjectedTextChild> projectedText = live.projectedTextChildren();
  const auto spanOf = [](const std::optional<XMLNode>& node) {
    return node ? NodeSpanInCurrentCoords(*node) : std::nullopt;
  };
  std::optional<XMLNode> liveChild = live.firstChild();
  std::optional<SourceEditRange> liveSpan = spanOf(liveChild);
  std::optional<XMLNode> parsedChild = parsed.firstChild();
  // Nothing here changes the source or the tree, so the span stays valid for its child.
  while (liveChild || parsedChild) {
    if (parsedChild && CanSkipFilteredParsedNode(*parsedChild, liveChild, liveSpan,
                                                 sourceOffsetBase, projectedText)) {
      parsedChild = parsedChild->nextSibling();
      continue;
    }
    if (!liveChild || !parsedChild) {
      return false;
    }
    pending.emplace_back(*liveChild, *parsedChild);
    liveChild = liveChild->nextSibling();
    liveSpan = spanOf(liveChild);
    parsedChild = parsedChild->nextSibling();
  }
  return true;
}

/// Whether the live subtree matches the parsed source, allowing initially filtered nodes.
bool SubtreeMatchesParsed(const XMLNode& node, const XMLNode& parsedNode,
                          std::size_t sourceOffsetBase) {
  std::vector<std::pair<XMLNode, XMLNode>> pending{{node, parsedNode}};
  while (!pending.empty()) {
    const auto [current, parsed] = pending.back();
    pending.pop_back();
    if (!HasCompatibleNodeIdentity(current, parsed) ||
        BuildAttributeMap(current) != BuildAttributeMap(parsed) ||
        current.value() != parsed.value() ||
        !RetainedFilteredNodeMatchesSource(current, parsed, sourceOffsetBase) ||
        !QueueComparableChildren(current, parsed, sourceOffsetBase, pending)) {
      return false;
    }
  }
  return true;
}

/**
 * After a rename, clear pending spans of the enclosing elements whose source the tree now matches.
 *
 * Renaming the closing tag first records a failure over the enclosing element, and the opening
 * tag edit that completes the rename only revalidates the renamed element. Each enclosing element
 * that owns a pending span is parsed from its current source and its span is cleared when the tree
 * already matches; the tree itself is not changed.
 */
void ClearSpansReconciledByRename(XMLDocument& document, const ApplySourceEditResult& result) {
  auto& spans = document.registry().ctx().get<XMLDocumentContext>().unreparsedSpans;
  std::optional<XMLNode> renamed;
  for (const XMLMutation& mutation : result.mutations) {
    if (mutation.kind == XMLMutation::Kind::NodeInserted) {
      renamed = mutation.node;
    }
  }
  if (spans.empty() || !renamed.has_value()) {
    return;
  }

  for (std::optional<XMLNode> ancestor = renamed->parentElement();
       ancestor.has_value() && ancestor->type() == XMLNode::Type::Element;
       ancestor = ancestor->parentElement()) {
    const std::optional<SourceEditRange> span = NodeSpanInCurrentCoords(*ancestor);
    const auto pendingIt = std::find_if(
        spans.begin(), spans.end(), [&span](const XMLDocumentContext::UnreparsedSpan& pending) {
          return span.has_value() && pending.start == span->start && pending.end == span->end;
        });
    if (pendingIt == spans.end()) {
      continue;
    }
    const std::string_view fragment =
        document.source().substr(span->start, span->end - span->start);
    ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseElement(
        fragment, IncrementalReparseOptions(document, fragment.size()));
    if (parsed.hasError()) {
      return;
    }
    std::optional<XMLNode> parsedNode = parsed.result().root().firstChild();
    if (!parsedNode.has_value() || parsedNode->nextSibling().has_value() ||
        !SubtreeMatchesParsed(*ancestor, *parsedNode, span->start)) {
      return;
    }
    spans.erase(pendingIt);
  }
}

void ClampTextNodeToSpan(XMLNode& text, SourceEditRange span) {
  const SourceRange clamped = ToSourceRange(span);
  text.setSourceStartOffset(clamped.start);
  text.setSourceEndOffset(clamped.end);
  text.setValueLocation(clamped);
}

void KeepAdjacentTextOutOfOpeningTag(const XMLNode& node, SourceEditRange tag) {
  for (std::optional<XMLNode> child = node.firstChild();
       child.has_value() && child->type() == XMLNode::Type::Data; child = child->nextSibling()) {
    const std::optional<SourceEditRange> span = NodeSpanInCurrentCoords(*child);
    if (!span.has_value() || span->start >= tag.end) {
      break;
    }
    ClampTextNodeToSpan(*child,
                        SourceEditRange{.start = tag.end, .end = std::max(span->end, tag.end)});
  }
  for (std::optional<XMLNode> prev = node.previousSibling();
       prev.has_value() && prev->type() == XMLNode::Type::Data; prev = prev->previousSibling()) {
    const std::optional<SourceEditRange> span = NodeSpanInCurrentCoords(*prev);
    if (!span.has_value() || span->end <= tag.start) {
      break;
    }
    ClampTextNodeToSpan(
        *prev, SourceEditRange{.start = std::min(span->start, tag.start), .end = tag.start});
  }
}

/// Record where a node's opening tag is after an edit to that tag. The node ends at \p nodeEnd or
/// behind it.
void SetOpeningTagPosition(XMLNode node, SourceEditRange tag, std::size_t nodeEnd) {
  const std::optional<SourceRange> nodeLocation = node.getNodeLocation();
  if (!nodeLocation.has_value() || nodeLocation->start.offset != tag.start) {
    node.setSourceStartOffset(FileOffset::Offset(tag.start));
  }
  // Replacing the end of a self-closing tag leaves the end of the node inside the tag.
  if (nodeLocation.has_value() && nodeLocation->end.offset < nodeEnd) {
    node.setSourceEndOffset(FileOffset::Offset(nodeEnd));
  }
  node.setOpeningTagLocation(ToSourceRange(tag));
  KeepAdjacentTextOutOfOpeningTag(node, tag);
}

ApplySourceEditResult ApplyOpeningTagSourceEdit(XMLDocument& document, const XMLEditIntent& intent,
                                                const OpeningTagEdit& edit,
                                                ApplySourceEditResult result) {
  const std::optional<SourceRange> nodeLocation = edit.node.getNodeLocation();
  if (!nodeLocation.has_value() || !nodeLocation->start.offset.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Opening tag edit left the node source range unavailable", intent.range);
    return result;
  }

  // The source before the edit is unchanged, so the tag still starts where it did.
  const std::size_t tagStart = edit.tagStart;
  const std::optional<std::size_t> tagEnd = FindOpeningTagEnd(document.source(), tagStart);
  if (!tagEnd.has_value()) {
    SourceRange dirtyRange = intent.range;
    if (nodeLocation->end.offset.has_value()) {
      dirtyRange =
          SourceRange{FileOffset::Offset(tagStart), FileOffset::Offset(*nodeLocation->end.offset)};
    }
    result.diagnostic =
        MakeEditDiagnostic("Opening tag edit left the opening tag malformed", dirtyRange);
    return result;
  }
  // An earlier edit may have ended the tag early, for example with an extra `>`. Undoing it moves
  // the end past the recorded one, which is correct up to where the content starts.
  const XMLSourceDelta& delta = result.sourceDeltas.back();
  const std::size_t expectedEnd = edit.tagEnd - delta.removedLength + delta.insertedLength;
  if (!edit.elementEnd.has_value() &&
      *tagEnd > std::max(expectedEnd, FindContentStart(edit.node))) {
    result.diagnostic = MakeEditDiagnostic("Opening tag edit runs into the source after the tag",
                                           ToSourceRange({.start = tagStart, .end = *tagEnd}));
    return result;
  }
  SetOpeningTagPosition(edit.node, SourceEditRange{.start = tagStart, .end = *tagEnd},
                        edit.elementEnd.value_or(*tagEnd));

  const std::string_view fragment = document.source().substr(tagStart, *tagEnd - tagStart);
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseOpeningTag(
      fragment, IncrementalReparseOptions(document, fragment.size()));
  if (parsed.hasError()) {
    result.diagnostic = RebaseDiagnosticToDirtyRange(
        std::move(parsed).error(), SourceEditRange{.start = tagStart, .end = *tagEnd});
    return result;
  }

  std::optional<XMLNode> parsedNode = parsed.result().root().firstChild();
  if (!parsedNode.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Opening tag edit did not produce an element", intent.range);
    return result;
  }
  if (parsedNode->tagName() != edit.node.tagName()) {
    return ApplyOpeningTagRename(document, intent, edit, std::move(result));
  }

  const AttributeMap currentAttributes = BuildAttributeMap(edit.node);
  const AttributeMap reparsedAttributes = BuildAttributeMap(*parsedNode);
  XMLNode target = edit.node;
  AppendAttributeMutations(target, currentAttributes, reparsedAttributes, result);
  SyncAttributeSourceLocationsFromParsed(target, *parsedNode, tagStart);
  return result;
}

ApplySourceEditResult ApplyRawTextSourceEdit(XMLDocument& document, const XMLEditIntent& intent,
                                             const TextNodeEdit& edit,
                                             ApplySourceEditResult result) {
  const std::optional<SourceRange> nodeLocation = edit.node.getNodeLocation();
  const std::optional<SourceEditRange> updatedRange =
      nodeLocation.has_value() ? ResolveEditRange(*nodeLocation, document.source()) : std::nullopt;
  if (!updatedRange.has_value()) {
    result.diagnostic = MakeEditDiagnostic(
        "Text-like node edit left the node source range unavailable", intent.range);
    return result;
  }

  const std::string_view nodeFragment =
      document.source().substr(updatedRange->start, updatedRange->end - updatedRange->start);
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseTextLikeNode(
      nodeFragment, IncrementalReparseOptions(document, nodeFragment.size()));
  if (parsed.hasError()) {
    result.diagnostic = RebaseDiagnosticToDirtyRange(std::move(parsed).error(), *updatedRange);
    return result;
  }

  std::optional<XMLNode> parsedNode = parsed.result().root().firstChild();
  if (!parsedNode.has_value() || parsedNode->type() != edit.node.type() ||
      parsedNode->nextSibling().has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Text-like node edit changed the local XML structure", intent.range);
    return result;
  }
  if (edit.node.type() == XMLNode::Type::ProcessingInstruction &&
      parsedNode->tagName() != edit.node.tagName()) {
    result.diagnostic =
        MakeEditDiagnostic("Processing instruction target rename is not implemented", intent.range);
    return result;
  }

  const RcString parsedValue = parsedNode->value().value_or(RcString(""));
  XMLNode target = edit.node;
  target.setValue(parsedValue);
  SetSourceOffsetsFromParsed(target, *parsedNode, updatedRange->start);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeValueChanged,
      .node = target,
      .attributeName = XMLQualifiedName(""),
      .value = parsedValue,
      .scope = ReparseScope::TextNode,
  });
  return result;
}

/**
 * End the source range of \p sibling at \p text, the range of a text node next to it.
 *
 * @param sibling Sibling of the text node.
 * @param text Source range of the text node.
 * @param before Whether \p sibling comes before the text node.
 * @return Whether the text of the next sibling can touch \p text too.
 */
bool TrimAdjacentText(XMLNode& sibling, SourceEditRange text, bool before) {
  const std::optional<SourceEditRange> range = NodeSpanInCurrentCoords(sibling);
  if (!range.has_value()) {
    return true;
  }
  // Siblings that were reordered only in the tree can be on the wrong side.
  const SourceEditRange& first = before ? *range : text;
  const SourceEditRange& second = before ? text : *range;
  if (sibling.type() != XMLNode::Type::Data || first.start > second.start ||
      first.end > second.end) {
    return false;
  }

  if (first.end > second.start) {
    const SourceRange trimmed =
        ToSourceRange(before ? SourceEditRange{.start = range->start, .end = text.start}
                             : SourceEditRange{.start = text.end, .end = range->end});
    sibling.setSourceStartOffset(trimmed.start);
    sibling.setSourceEndOffset(trimmed.end);
    sibling.setValueLocation(trimmed);
    return trimmed.start.offset == trimmed.end.offset;
  }
  return range->start == range->end;
}

/// An edit at the border of two text nodes extends the source ranges of both. Keep the text nodes
/// next to \p text, which was edited, out of its range \p range.
void KeepAdjacentTextOutOfRange(const XMLNode& text, SourceEditRange range) {
  auto previous = text.previousSibling();
  while (previous && TrimAdjacentText(*previous, range, true)) {
    previous = previous->previousSibling();
  }
  auto next = text.nextSibling();
  while (next && TrimAdjacentText(*next, range, false)) {
    next = next->nextSibling();
  }
}

ApplySourceEditResult ApplyParsedTextSourceEdit(XMLDocument& document, const XMLEditIntent& intent,
                                                const TextNodeEdit& edit,
                                                ApplySourceEditResult result) {
  const std::optional<SourceEditRange> updatedRange = GetTextNodeSourceRange(document, edit);
  if (!updatedRange.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Text node edit left the node source range unavailable", intent.range);
    return result;
  }

  // Also if the text does not parse, so that the edit that repairs it finds the same node.
  if (!edit.elementTextContent) {
    KeepAdjacentTextOutOfRange(edit.node, *updatedRange);
  }

  const std::string_view textFragment =
      document.source().substr(updatedRange->start, updatedRange->end - updatedRange->start);
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParsePcdata(
      textFragment, IncrementalReparseOptions(document, textFragment.size()));
  if (parsed.hasError()) {
    result.diagnostic = RebaseDiagnosticToDirtyRange(std::move(parsed).error(), *updatedRange);
    return result;
  }

  std::optional<XMLNode> parsedElement = parsed.result().root().firstChild();
  if (!parsedElement.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Text node edit did not produce a wrapper element", intent.range);
    return result;
  }
  std::optional<XMLNode> parsedTextNode = parsedElement->firstChild();
  if (!parsedTextNode.has_value() || parsedTextNode->type() != XMLNode::Type::Data ||
      parsedTextNode->nextSibling().has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Text node edit changed the local XML structure", intent.range);
    return result;
  }

  const RcString parsedValue = parsedTextNode->value().value_or(RcString(""));
  XMLNode target = edit.node;
  target.setValue(parsedValue);
  const SourceRange updatedValueLocation{FileOffset::Offset(updatedRange->start),
                                         FileOffset::Offset(updatedRange->end)};
  if (!edit.elementTextContent) {
    // A replacement invalidates the old text-node anchors. Rebind both the node and its value
    // to the reparsed source span so subsequent keystrokes and stylesheet source maps can still
    // resolve this same text node without a whole-document reparse.
    target.setSourceStartOffset(updatedValueLocation.start);
    target.setSourceEndOffset(updatedValueLocation.end);
  }
  target.setValueLocation(updatedValueLocation);
  if (!edit.elementTextContent) {
    if (std::optional<XMLNode> parent = target.parentElement()) {
      parent->setValue(parsedValue);
    }
  }
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeValueChanged,
      .node = target,
      .attributeName = XMLQualifiedName(""),
      .value = parsedValue,
      .scope = ReparseScope::TextNode,
  });
  return result;
}

ApplySourceEditResult ApplyTextSourceEdit(XMLDocument& document, const XMLEditIntent& intent,
                                          const TextNodeEdit& edit, ApplySourceEditResult result) {
  if (edit.kind == TextNodeEditKind::RawTextLikeNode) {
    return ApplyRawTextSourceEdit(document, intent, edit, std::move(result));
  }
  return ApplyParsedTextSourceEdit(document, intent, edit, std::move(result));
}

ApplySourceEditResult ApplyElementSubtreeSourceEdit(XMLDocument& document,
                                                    const XMLEditIntent& intent,
                                                    const ElementSubtreeEdit& edit,
                                                    ApplySourceEditResult result) {
  const std::optional<SourceRange> nodeLocation = edit.node.getNodeLocation();
  if (!nodeLocation.has_value() || !nodeLocation->start.offset.has_value() ||
      !nodeLocation->end.offset.has_value()) {
    result.diagnostic = MakeEditDiagnostic(
        "Element subtree edit left the node source range unavailable", intent.range);
    return result;
  }

  const std::size_t nodeStart = *nodeLocation->start.offset;
  const std::size_t nodeEnd = *nodeLocation->end.offset;
  const std::string_view fragment = document.source().substr(nodeStart, nodeEnd - nodeStart);
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseElement(
      fragment, IncrementalReparseOptions(document, fragment.size()));
  if (parsed.hasError()) {
    result.diagnostic = RebaseDiagnosticToDirtyRange(
        std::move(parsed).error(), SourceEditRange{.start = nodeStart, .end = nodeEnd});
    return result;
  }

  std::optional<XMLNode> parsedNode = parsed.result().root().firstChild();
  if (!parsedNode.has_value() || parsedNode->type() != XMLNode::Type::Element ||
      parsedNode->nextSibling().has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Element subtree edit did not produce one element", intent.range);
    return result;
  }
  if (parsedNode->tagName() != edit.node.tagName()) {
    result.diagnostic =
        MakeEditDiagnostic("Element subtree edit renamed the target element", intent.range);
    return result;
  }

  XMLNode target = edit.node;
  std::vector<XMLMutation> subtreeMutations;
  ReplaceChildrenFromParsedNode(document, target, *parsedNode, nodeStart, &subtreeMutations,
                                ReparseScope::ElementSubtree, edit.untouched);
  SetSourceOffsetsFromParsed(target, *parsedNode, nodeStart);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::SubtreeReplaced,
      .node = target,
      .attributeName = XMLQualifiedName(""),
      .value = std::nullopt,
      .scope = ReparseScope::ElementSubtree,
  });
  result.mutations.insert(result.mutations.end(), subtreeMutations.begin(), subtreeMutations.end());
  return result;
}

struct UpdatedAttributeRanges {
  std::optional<SourceEditRange> attribute;
  std::optional<SourceEditRange> value;
};

UpdatedAttributeRanges ResolveUpdatedAttributeRanges(const XMLDocument& document,
                                                     const AttributeValueEdit& edit) {
  UpdatedAttributeRanges ranges;
  if (std::optional<XMLAttributeSourceLocation> location =
          edit.node.getAttributeSourceLocation(edit.name)) {
    ranges.attribute = ResolveEditRange(location->fullRange, document.source());
    ranges.value = ResolveEditRange(location->valueRange, document.source());
  }

  const std::optional<SourceRange> location =
      edit.node.getAttributeLocation(document.source(), edit.name);
  if (!ranges.attribute.has_value() && location.has_value()) {
    ranges.attribute = ResolveEditRange(*location, document.source());
  }
  if (!ranges.value.has_value() && location.has_value()) {
    const std::optional<AttributeValueEdit> value =
        GetAttributeValueSpan(edit.node, edit.name, *location, document.source());
    if (value.has_value()) {
      ranges.value = SourceEditRange{.start = value->valueStart, .end = value->valueEnd};
    }
  }
  return ranges;
}

ApplySourceEditResult ApplyAttributeValueSourceEdit(XMLDocument& document,
                                                    const XMLEditIntent& intent,
                                                    const AttributeValueEdit& edit,
                                                    ApplySourceEditResult result) {
  const UpdatedAttributeRanges ranges = ResolveUpdatedAttributeRanges(document, edit);
  if (!ranges.attribute.has_value()) {
    const SourceRange diagnosticRange =
        ranges.value.has_value() ? ToSourceRange(*ranges.value) : intent.range;
    result.diagnostic =
        MakeEditDiagnostic("Attribute value edit left the opening tag malformed", diagnosticRange);
    return result;
  }

  const std::string_view attributeFragment = document.source().substr(
      ranges.attribute->start, ranges.attribute->end - ranges.attribute->start);
  ParseResult<XMLDocument> parsed = XMLIncrementalParser::ParseAttribute(
      attributeFragment, IncrementalReparseOptions(document, attributeFragment.size()));
  if (parsed.hasError()) {
    const SourceEditRange diagnosticRange =
        ranges.value.has_value() ? *ranges.value : *ranges.attribute;
    result.diagnostic = RebaseDiagnosticToDirtyRange(std::move(parsed).error(), diagnosticRange);
    return result;
  }

  std::optional<XMLNode> parsedNode = parsed.result().root().firstChild();
  if (!parsedNode.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Attribute value edit did not produce an element",
                                           ToSourceRange(*ranges.attribute));
    return result;
  }
  if (parsedNode->firstChild().has_value() || parsedNode->nextSibling().has_value()) {
    result.diagnostic = MakeEditDiagnostic("Attribute value edit ended the opening tag",
                                           ToSourceRange(*ranges.attribute));
    return result;
  }
  std::optional<RcString> parsedValue = parsedNode->getAttribute(edit.name);
  if (!parsedValue.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Attribute value edit removed the target attribute",
                                           ToSourceRange(*ranges.attribute));
    return result;
  }

  XMLNode target = edit.node;
  target.setAttribute(edit.name, *parsedValue);
  RefreshAttributeSourceLocation(document, target, edit.name);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::AttributeSet,
      .node = target,
      .attributeName = edit.name,
      .value = *parsedValue,
      .scope = ReparseScope::AttributeValue,
  });
  return result;
}

/// Apply an opening tag edit, and then the edit of the element's content that comes with it, if
/// any.
ApplySourceEditResult ApplyOpeningTagAndContentEdit(XMLDocument& document,
                                                    const XMLEditIntent& intent,
                                                    const SourceEditClassification& classification,
                                                    ApplySourceEditResult result) {
  const OpeningTagEdit& edit = *classification.openingTag;
  result = ApplyOpeningTagSourceEdit(document, intent, edit, std::move(result));
  // A renamed element was replaced as a whole, together with its content.
  const bool renamed = !edit.node.parentElement().has_value();
  if (!classification.elementSubtree.has_value() || result.diagnostic.has_value() || renamed) {
    return result;
  }
  return ApplyElementSubtreeSourceEdit(document, intent, *classification.elementSubtree,
                                       std::move(result));
}

ApplySourceEditResult ApplyClassifiedSourceEdit(XMLDocument& document, const XMLEditIntent& intent,
                                                const SourceEditClassification& classification,
                                                ApplySourceEditResult result) {
  if (classification.attribute.has_value()) {
    return ApplyAttributeValueSourceEdit(document, intent, *classification.attribute,
                                         std::move(result));
  }
  if (classification.openingTag.has_value()) {
    return ApplyOpeningTagAndContentEdit(document, intent, classification, std::move(result));
  }
  if (classification.textNode.has_value()) {
    return ApplyTextSourceEdit(document, intent, *classification.textNode, std::move(result));
  }
  if (classification.elementSubtree.has_value()) {
    return ApplyElementSubtreeSourceEdit(document, intent, *classification.elementSubtree,
                                         std::move(result));
  }

  const auto& context = document.registry().ctx().get<XMLDocumentContext>();
  if (!XMLParser::SourceOptions(document).has_value()) {
    result.diagnostic = MakeEditDiagnostic(
        "Original source parser policy is unavailable; a full document reparse is required",
        intent.range);
    return result;
  }
  if (context.declaredDoctypeInternalSubset || context.sourceRequiresDocumentEntityParser ||
      context.sourceRequiresDocumentReparse) {
    result.diagnostic = MakeEditDiagnostic(
        "Source edits with unreparsed document or entity context require a full document reparse",
        intent.range);
    return result;
  }
  result.diagnostic = MakeEditDiagnostic(
      "Only attribute-value, opening-tag, text-node, and element-subtree source edits are "
      "implemented",
      intent.range);
  return result;
}

struct ElementTextReplacement {
  std::optional<SourceRange> location;
  bool allText = false;
  bool invalid = false;
};

ElementTextReplacement GetElementTextReplacement(const XMLNode& element, bool replaceElements) {
  for (auto child = element.firstChild(); child && !replaceElements; child = child->nextSibling()) {
    if (child->type() == XMLNode::Type::Element) {
      return {.location = element.getValueLocation()};
    }
  }
  const auto opening = element.getOpeningTagLocation();
  const auto closing = element.getClosingTagLocation();
  if (opening && closing) {
    return {.location = SourceRange{opening->end, closing->start}, .allText = true};
  }
  // Only a source-validated insertion plan may expand a self-closing element below.
  return {.allText = true,
          .invalid = element.getValueLocation().has_value() || closing.has_value()};
}

void DetachReplacedTextChildren(XMLNode element) {
  while (auto child = element.firstChild()) {
    ClearSourceLocationsRecursive(*child);
    child->remove();
  }
}

void EmitTextValueChanged(ApplySourceEditResult& result, const XMLNode& element,
                          std::string_view text) {
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeValueChanged,
      .node = element,
      .attributeName = XMLQualifiedName(""),
      .value = RcString(text),
      .scope = ReparseScope::TextNode,
  });
}

void SyncElementDataNode(XMLDocument& document, XMLNode element, std::string_view text,
                         std::size_t start, std::size_t escapedSize, bool allText) {
  const SourceRange location{FileOffset::Offset(start), FileOffset::Offset(start + escapedSize)};
  if (!allText) {
    for (auto child = element.firstChild(); child; child = child->nextSibling()) {
      if (child->type() == XMLNode::Type::Data) {
        const auto childLoc = child->getValueLocation().value_or(child->getNodeLocation().value_or(
            SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)}));
        if (childLoc.start.offset == start) {
          if (text.empty()) {
            child->remove();
          } else {
            child->setValue(RcString(text));
            child->setSourceStartOffset(location.start);
            child->setSourceEndOffset(location.end);
            child->setValueLocation(location);
          }
          return;
        }
      }
    }
  }
  if (text.empty()) {
    return;
  }
  XMLNode data = XMLNode::CreateDataNode(document, text);
  data.setSourceStartOffset(location.start);
  data.setSourceEndOffset(location.end);
  data.setValueLocation(location);
  element.appendChildWithoutReport(data);
}

ApplySourceEditResult ReplaceExistingElementText(XMLDocument& document, XMLNode element,
                                                 std::string_view text, std::string_view escaped,
                                                 const ElementTextReplacement& replacement) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::TextNode;
  const auto range = ResolveEditRange(*replacement.location, document.source());
  if (!range) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot set text on a node without a valid content range",
                           MakeNodeDiagnosticRange(element));
    return result;
  }
  if (range->start == range->end && text.empty() && !element.firstChild()) {
    return result;
  }
  auto delta = document.sourceStore()->replace(range->start, range->end - range->start, escaped);
  if (!delta) {
    result.diagnostic = MakeEditDiagnostic("Invalid source replacement for text content",
                                           MakeNodeDiagnosticRange(element));
    return result;
  }
  result.applied = true;
  result.sourceDeltas.push_back(*delta);
  if (replacement.allText) {
    DetachReplacedTextChildren(element);
  }
  SyncElementDataNode(document, element, text, range->start, escaped.size(), replacement.allText);
  element.setValue(RcString(text));
  if (text.empty()) {
    element.clearValueLocation();
  } else {
    element.setValueLocation(SourceRange{FileOffset::Offset(range->start),
                                         FileOffset::Offset(range->start + escaped.size())});
  }
  EmitTextValueChanged(result, element, text);
  NoteConstructedSourceChange(document, result, element);
  return result;
}

ApplySourceEditResult InsertElementText(XMLDocument& document, XMLNode element,
                                        std::string_view text, std::string_view escaped,
                                        bool allText) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::TextNode;
  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(element);
  // No existing text. Clearing is a no-op; otherwise insert before the closing
  // tag, expanding a self-closing tag when needed.
  if (text.empty() && (!allText || !element.firstChild())) {
    return result;
  }

  // Text content stays inline (`<text>hello</text>`) regardless of the surrounding layout;
  // that is how a human authors a text run, so no block indentation is synthesized here.
  std::optional<NodeInsertionPlan> plan =
      GetNodeInsertionPlan(document, element, std::nullopt, escaped, InsertionFormatting::kInline);
  if (!plan.has_value()) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot set text on a node without a source insertion point", diagnosticRange);
    return result;
  }

  if (text.empty()) {
    DetachReplacedTextChildren(element);
    element.setValue(RcString(""));
    result.applied = true;
    EmitTextValueChanged(result, element, text);
    return result;
  }

  const std::string sourceReplacement = plan->prefix + std::string(escaped) + plan->suffix;
  std::optional<XMLSourceDelta> delta = document.sourceStore()->replace(
      plan->replacementOffset, plan->replacementLength, sourceReplacement);
  if (!delta.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Invalid source replacement for text content", diagnosticRange);
    return result;
  }

  result.applied = true;
  result.sourceDeltas.push_back(*delta);
  ApplyParentInsertionPlan(element, *plan);
  if (allText) {
    DetachReplacedTextChildren(element);
  }
  SyncElementDataNode(document, element, text, plan->insertedNodeOffset, escaped.size(), allText);
  element.setValue(RcString(text));
  element.setValueLocation(SourceRange{
      FileOffset::Offset(plan->insertedNodeOffset),
      FileOffset::Offset(plan->insertedNodeOffset + escaped.size()),
  });
  EmitTextValueChanged(result, element, text);
  NoteConstructedSourceChange(document, result, element);
  return result;
}

}  // namespace internal

using namespace internal;

std::ostream& operator<<(std::ostream& os, ReparseScope scope) {
  switch (scope) {
    case ReparseScope::AttributeValue: return os << "AttributeValue";
    case ReparseScope::OpeningTag: return os << "OpeningTag";
    case ReparseScope::TextNode: return os << "TextNode";
    case ReparseScope::ElementSubtree: return os << "ElementSubtree";
    case ReparseScope::Document: return os << "Document";
  }

  UTILS_UNREACHABLE();
}

XMLDocument::XMLDocument() : registry_(std::make_shared<Registry>()) {
  // Tree mutations always go through TreeMutationContext; install the basic XML defaults so
  // higher-level models (SVGDocument) can just override individual callbacks. Done before
  // XMLDocumentContext / XMLNamespaceContext so `XMLNode::CreateDocumentNode` below sees a
  // fully-installed mutation context.
  registry_->ctx().emplace<donner::components::TreeMutationContext>();

  auto& ctx = registry_->ctx().emplace<XMLDocumentContext>(XMLDocumentContext::InternalCtorTag{});
  ctx.rootEntity = XMLNode::CreateDocumentNode(*this).entityHandle().entity();

  registry_->ctx().emplace<XMLNamespaceContext>(*registry_);
}

XMLDocument::XMLDocument(std::shared_ptr<Registry> registry) : registry_(std::move(registry)) {
  // A shared registry may already have a TreeMutationContext installed (e.g. by a higher-level
  // document model that owns the registry); install the basic XML defaults only if not.
  if (!registry_->ctx().contains<donner::components::TreeMutationContext>()) {
    registry_->ctx().emplace<donner::components::TreeMutationContext>();
  }
}

XMLDocument XMLDocument::CreateFromRegistry(std::shared_ptr<Registry> registry) {
  UTILS_RELEASE_ASSERT_MSG(registry != nullptr, "Cannot create XMLDocument from null registry");
  UTILS_RELEASE_ASSERT_MSG(registry->ctx().contains<XMLDocumentContext>(),
                           "Registry does not contain XMLDocumentContext");
  return XMLDocument(std::move(registry));
}

namespace internal {

XMLDocument EnsureXMLDocumentFromRegistry(std::shared_ptr<Registry> registry) {
  UTILS_RELEASE_ASSERT_MSG(registry != nullptr, "Cannot create XMLDocument from null registry");
  if (registry->ctx().contains<XMLDocumentContext>()) {
    return XMLDocument::CreateFromRegistry(std::move(registry));
  }
  XMLDocument doc(std::move(registry));
  auto& ctx =
      doc.registry_->ctx().emplace<XMLDocumentContext>(XMLDocumentContext::InternalCtorTag{});
  ctx.rootEntity = XMLNode::CreateDocumentNode(doc).entityHandle().entity();
  if (!doc.registry_->ctx().contains<XMLNamespaceContext>()) {
    doc.registry_->ctx().emplace<XMLNamespaceContext>(*doc.registry_);
  }
  return doc;
}

}  // namespace internal

XMLNode XMLDocument::root() const {
  return XMLNode(rootEntityHandle());
}

EntityHandle XMLDocument::rootEntityHandle() const {
  return EntityHandle(*registry_, registry_->ctx().get<XMLDocumentContext>().rootEntity);
}

bool XMLDocument::hasSourceStore() const {
  return registry_->ctx().get<XMLDocumentContext>().sourceStoreHolder->store != nullptr;
}

std::string_view XMLDocument::source() const {
  const XMLSourceStore* store = sourceStore();
  return store != nullptr ? store->source() : std::string_view();
}

std::uint64_t XMLDocument::sourceVersion() const {
  const XMLSourceStore* store = sourceStore();
  return store != nullptr ? store->sourceVersion() : 0;
}

std::optional<ParseDiagnostic> XMLDocument::sourceDiagnostic() const {
  return DerivedSourceDiagnostic(*this);
}

bool XMLDocument::declaresDoctypeInternalSubset() const {
  return registry_->ctx().get<XMLDocumentContext>().declaredDoctypeInternalSubset;
}

XMLSourceStore* XMLDocument::sourceStore() {
  return registry_->ctx().get<XMLDocumentContext>().sourceStoreHolder->store.get();
}

const XMLSourceStore* XMLDocument::sourceStore() const {
  return registry_->ctx().get<XMLDocumentContext>().sourceStoreHolder->store.get();
}

std::shared_ptr<const XMLSourceStore> XMLDocument::sharedSourceStore() const {
  return registry_->ctx().get<XMLDocumentContext>().sourceStoreHolder->store;
}

void XMLDocument::setSourceEditTreeLimits(std::size_t maximumTreeNodes,
                                          std::size_t maximumTreeDepth) {
  auto& context = registry_->ctx().get<XMLDocumentContext>();
  context.maximumSourceEditTreeNodes = static_cast<std::uint64_t>(maximumTreeNodes);
  context.maximumSourceEditTreeDepth = static_cast<int>(
      std::min(maximumTreeDepth, static_cast<std::size_t>(std::numeric_limits<int>::max())));
}

std::uint64_t XMLDocument::remainingSourceEditTreeNodeBudget() const {
  XMLDocument view = *this;
  const std::uint64_t liveNodes = CountDocument(view, CountedNodes::Live).nodes;
  const std::uint64_t maximum =
      registry_->ctx().get<XMLDocumentContext>().maximumSourceEditTreeNodes;
  return liveNodes >= maximum ? 0 : maximum - liveNodes;
}

std::optional<XMLNode> XMLDocument::nodeAtSourceOffset(std::size_t offset) const {
  if (!hasSourceStore() || offset >= source().size()) {
    return std::nullopt;
  }

  SourceIntervalIndex index;
  BuildSourceIntervalIndex(root(), 0, index);
  return LookupSourceIntervalIndex(index, offset);
}

std::optional<XMLAttributeAtSourceOffset> XMLDocument::attributeAtSourceOffset(
    std::size_t offset) const {
  if (!hasSourceStore() || offset >= source().size()) {
    return std::nullopt;
  }

  std::optional<XMLNode> node = nodeAtSourceOffset(offset);
  if (!node.has_value()) {
    return std::nullopt;
  }

  for (const XMLQualifiedNameRef& name : node->attributes()) {
    std::optional<XMLAttributeSourceLocation> sourceLocation =
        node->getAttributeSourceLocation(name);
    if (sourceLocation.has_value() && ContainsOffset(sourceLocation->fullRange, offset)) {
      return XMLAttributeAtSourceOffset{
          .node = *node,
          .name = XMLQualifiedName(RcString(name.namespacePrefix), RcString(name.name)),
          .location = sourceLocation->fullRange,
          .valueLocation = sourceLocation->valueRange,
          .quote = sourceLocation->quote,
      };
    }

    std::optional<SourceRange> location = node->getAttributeLocation(source(), name);
    std::optional<AttributeValueEdit> valueEdit =
        location.has_value()
            ? GetAttributeValueSpan(
                  *node, XMLQualifiedName(RcString(name.namespacePrefix), RcString(name.name)),
                  *location, source())
            : std::nullopt;
    if (location.has_value() && valueEdit.has_value() && ContainsOffset(*location, offset)) {
      return XMLAttributeAtSourceOffset{
          .node = *node,
          .name = XMLQualifiedName(RcString(name.namespacePrefix), RcString(name.name)),
          .location = *location,
          .valueLocation = SourceRange{FileOffset::Offset(valueEdit->valueStart),
                                       FileOffset::Offset(valueEdit->valueEnd)},
          .quote = valueEdit->quote,
      };
    }
  }

  return std::nullopt;
}

namespace {

/// Prolog edits can change declarations used by every later fragment.
bool SourceEditNeedsDocumentContext(const XMLDocument& document,
                                    const SourceEditClassification& classification,
                                    SourceEditRange range) {
  if (classification.scope != ReparseScope::Document) {
    return false;
  }
  for (auto child = document.root().firstChild(); child; child = child->nextSibling()) {
    if (child->type() != XMLNode::Type::Element) {
      continue;
    }
    const auto start = child->sourceStartOffset();
    return !start || !start->offset || range.start <= *start->offset;
  }
  return true;
}

}  // namespace

namespace {

/// Report that \p store did not accept the replacement of \p range.
void SetReplacementRefused(ApplySourceEditResult& result, const XMLSourceStore& store,
                           SourceEditRange range, const XMLEditIntent& intent) {
  result.limitExceeded =
      !ProspectiveFragmentFits(store.source().size() - (range.end - range.start),
                               intent.replacement.size(), store.resourceLimits().maximumSourceSize);
  result.diagnostic = MakeEditDiagnostic(
      result.limitExceeded
          ? "Invalid source replacement: The source would exceed the input-size limit"
          : "Invalid source replacement",
      intent.range);
}

}  // namespace

ApplySourceEditResult XMLDocument::applySourceEdit(const XMLEditIntent& intent) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::Document;

  XMLSourceStore* store = sourceStore();
  if (store == nullptr) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot apply source edit to a document without source text", intent.range);
    return result;
  }
  if (intent.sourceVersion != sourceVersion()) {
    result.diagnostic = MakeEditDiagnostic("Source version mismatch", intent.range);
    return result;
  }

  const std::optional<SourceEditRange> range = ResolveEditRange(intent.range, source());
  if (!range.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Invalid source edit range", intent.range);
    return result;
  }

  // The edit removes children before it reuses or reads them.
  auto& treeMutations = registry_->ctx().get<donner::components::TreeMutationContext>();
  treeMutations.freeRemovedNodes();
  const std::shared_ptr<void> removedNodes = treeMutations.retainRemovedNodes();

  SourceEditClassification classification = ClassifySourceEdit(*this, *range, intent.replacement);
  std::optional<LimitRefusal> refusal =
      PreflightSourceEdit(*this, *store, classification, *range, intent);
  result.scope = classification.scope;
  if (refusal.has_value()) {
    result.diagnostic = std::move(refusal->diagnostic);
    result.limitExceeded = !refusal->onlyRetainedNodes;
    return result;
  }

  // Capture the validated fragment span before the replacement; node locations resolve
  // against current bytes, so capturing after would silently shift the span.
  const bool requiresDocumentContext =
      SourceEditNeedsDocumentContext(*this, classification, *range);
  const ClassificationTarget classified = ClassifiedEditTarget(*this, classification, *range);
  const SourceEditRange fragmentSpan = classified.span;
  const XMLNode mutationNode = classified.node;
  const std::optional<ParseDiagnostic> diagnosticBefore = DerivedSourceDiagnostic(*this);

  const std::optional<XMLSourceDelta> delta =
      store->replace(range->start, range->end - range->start, intent.replacement);
  if (!delta.has_value()) {
    SetReplacementRefused(result, *store, *range, intent);
    return result;
  }

  result.applied = true;
  result.sourceDeltas.push_back(*delta);

  // A no-op replacement changes no bytes, so prior spans keep their coordinates and a
  // failure adds nothing; a success still revalidates its fragment and may clear spans.
  const bool isNoOp = delta->removedLength == 0 && delta->insertedLength == 0;
  if (!isNoOp) {
    TranslateUnreparsedSpans(*this, *delta);
  }
  // The reparse validated the post-edit fragment: the mapped classification span plus the
  // replacement bytes (which a boundary edit places outside the mapped span).
  const SourceEditRange mappedSpan = MapSpanThroughDelta(fragmentSpan, *delta);
  const SourceEditRange validatedSpan{
      std::min(mappedSpan.start, delta->offset),
      std::max(mappedSpan.end, delta->offset + delta->insertedLength)};
  result = ApplyClassifiedSourceEdit(*this, intent, classification, std::move(result));
  if (result.diagnostic.has_value()) {
    if (!isNoOp) {
      registry_->ctx().get<XMLDocumentContext>().sourceRequiresDocumentReparse |=
          requiresDocumentContext;
      AddUnreparsedSpan(*this, validatedSpan.start, validatedSpan.end, *result.diagnostic);
    }
  } else {
    RemoveSpansCoveredByAny(*this, {validatedSpan});
    if (classification.openingTag.has_value()) {
      ClearSpansReconciledByRename(*this, result);
    }
  }
  EmitSpansChangedIfNeeded(*this, result, mutationNode, diagnosticBefore);
  return result;
}

namespace {

/// Inserts an attribute that the source does not have into the opening tag of \p node.
ApplySourceEditResult InsertAttribute(XMLDocument& document, XMLSourceStore& store, XMLNode node,
                                      const XMLQualifiedName& name, std::string_view value) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::OpeningTag;
  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(node);

  if (node.hasAttribute(name) && !SourceLacksAttribute(document, node, name)) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot update attribute without a source range", diagnosticRange);
    return result;
  }

  std::optional<std::size_t> insertionOffset = GetAttributeInsertionOffset(document, node);
  if (!insertionOffset.has_value()) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot insert attribute without an opening tag source range", diagnosticRange);
    return result;
  }

  std::optional<RcString> escapedValue = EscapeAttributeValue(value, '"');
  if (!escapedValue.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Attribute value cannot be represented in XML source", diagnosticRange);
    return result;
  }

  const std::string insertion =
      SerializeAttributeInsertion(document.source(), *insertionOffset, name, *escapedValue);
  std::optional<XMLSourceDelta> delta = store.replace(*insertionOffset, 0, insertion);
  if (!delta.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Invalid source replacement for attribute insertion", diagnosticRange);
    return result;
  }

  result.applied = true;
  result.sourceDeltas.push_back(*delta);

  const RcString ownedValue(value);
  node.setAttribute(name, ownedValue);
  RefreshAttributeSourceLocation(document, node, name);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::AttributeSet,
      .node = node,
      .attributeName = name,
      .value = ownedValue,
      .scope = ReparseScope::OpeningTag,
  });
  NoteConstructedSourceChange(document, result, node);
  return result;
}

}  // namespace

ApplySourceEditResult XMLDocument::setAttribute(XMLNode node, const XMLQualifiedNameRef& name,
                                                std::string_view value) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::AttributeValue;

  const XMLQualifiedName ownedName = MakeOwnedName(name);
  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(node);
  if (!IsDocumentNode(*this, node)) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot set attribute on a node from another document", diagnosticRange);
    return result;
  }

  XMLSourceStore* store = sourceStore();
  if (store == nullptr) {
    result.diagnostic = MakeEditDiagnostic("Cannot set source-backed attribute without source text",
                                           diagnosticRange);
    return result;
  }

  if (node.type() != XMLNode::Type::Element && node.type() != XMLNode::Type::XMLDeclaration) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot set attribute on a node that does not support attributes", diagnosticRange);
    return result;
  }

  std::optional<AttributeValueEdit> edit = GetAttributeValueEditForNode(*this, node, ownedName);
  if (!edit.has_value()) {
    return InsertAttribute(*this, *store, node, ownedName, value);
  }

  std::optional<RcString> escapedValue = EscapeAttributeValue(value, edit->quote);
  if (!escapedValue.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Attribute value cannot be represented in XML source",
                                           edit->attributeLocation);
    return result;
  }

  std::optional<XMLSourceDelta> delta =
      store->replace(edit->valueStart, edit->valueEnd - edit->valueStart, *escapedValue);
  if (!delta.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Invalid source replacement for attribute value",
                                           edit->attributeLocation);
    return result;
  }

  result.applied = true;
  result.sourceDeltas.push_back(*delta);

  const RcString ownedValue(value);
  node.setAttribute(ownedName, ownedValue);
  RefreshAttributeSourceLocation(*this, node, ownedName);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::AttributeSet,
      .node = node,
      .attributeName = ownedName,
      .value = ownedValue,
      .scope = ReparseScope::AttributeValue,
  });
  NoteConstructedSourceChange(*this, result, node);
  return result;
}

ApplySourceEditResult XMLDocument::removeAttribute(XMLNode node, const XMLQualifiedNameRef& name) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::OpeningTag;

  const XMLQualifiedName ownedName = MakeOwnedName(name);
  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(node);
  if (!IsDocumentNode(*this, node)) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot remove attribute from a node in another document", diagnosticRange);
    return result;
  }

  XMLSourceStore* store = sourceStore();
  if (store == nullptr) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot remove source-backed attribute without source text", diagnosticRange);
    return result;
  }

  std::optional<SourceEditRange> removalRange = GetAttributeRemovalRange(*this, node, ownedName);
  if (!removalRange.has_value() && !node.hasAttribute(ownedName)) {
    return result;
  }

  if (removalRange.has_value()) {
    std::optional<XMLSourceDelta> delta = store->replace(
        removalRange->start, removalRange->end - removalRange->start, std::string_view());
    if (!delta.has_value()) {
      result.diagnostic =
          MakeEditDiagnostic("Invalid source replacement for attribute removal", diagnosticRange);
      return result;
    }
    result.sourceDeltas.push_back(*delta);
  } else if (!SourceLacksAttribute(*this, node, ownedName)) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot remove attribute without a source range", diagnosticRange);
    return result;
  }

  result.applied = true;

  node.removeAttribute(ownedName);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::AttributeRemoved,
      .node = node,
      .attributeName = ownedName,
      .value = std::nullopt,
      .scope = ReparseScope::OpeningTag,
  });
  NoteConstructedSourceChange(*this, result, node);
  return result;
}

namespace {

SourceEditRange ComputeEffectiveRemovalRange(std::string_view source,
                                             const SourceEditRange& removalRange) {
  SourceEditRange effectiveRemoval = removalRange;
  if (std::optional<std::string_view> nodeIndent = LineIndentBefore(source, removalRange.start);
      nodeIndent.has_value()) {
    const std::size_t lineStart = removalRange.start - nodeIndent->size();
    if (lineStart > 0 && source[lineStart - 1] == '\n') {
      effectiveRemoval.start = lineStart - 1;
    }
  }
  return effectiveRemoval;
}

bool ApplyMovedNodeSourceDeltas(XMLDocument& document, XMLSourceStore* store, XMLNode parent,
                                const SourceEditRange& removalRange,
                                const SourceEditRange& effectiveRemoval,
                                const std::string& replacement,
                                NodeInsertionPlan& appliedInsertionPlan,
                                const SourceRange& diagnosticRange, ApplySourceEditResult& result) {
  const std::size_t effectiveRemovalLength = effectiveRemoval.end - effectiveRemoval.start;
  if (appliedInsertionPlan.replacementOffset < removalRange.start) {
    std::optional<XMLSourceDelta> insertDelta =
        store->replace(appliedInsertionPlan.replacementOffset,
                       appliedInsertionPlan.replacementLength, replacement);
    if (!insertDelta.has_value()) {
      result.diagnostic =
          MakeEditDiagnostic("Invalid source replacement for node move", diagnosticRange);
      return false;
    }
    result.sourceDeltas.push_back(*insertDelta);
    const std::size_t replacementNetLength =
        replacement.size() - appliedInsertionPlan.replacementLength;
    std::optional<XMLSourceDelta> removeDelta = store->replace(
        effectiveRemoval.start + replacementNetLength, effectiveRemovalLength, std::string_view());
    if (!removeDelta.has_value()) {
      result.diagnostic =
          MakeEditDiagnostic("Invalid source removal for node move", diagnosticRange);
      NotePartialSourceChange(document, result, parent);
      return false;
    }
    result.sourceDeltas.push_back(*removeDelta);
    return true;
  }

  std::optional<XMLSourceDelta> removeDelta =
      store->replace(effectiveRemoval.start, effectiveRemovalLength, std::string_view());
  if (!removeDelta.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Invalid source removal for node move", diagnosticRange);
    return false;
  }
  result.sourceDeltas.push_back(*removeDelta);
  if (!ShiftPlanLeft(appliedInsertionPlan, effectiveRemovalLength)) {
    result.diagnostic =
        MakeEditDiagnostic("Invalid source insertion plan for node move", diagnosticRange);
    NotePartialSourceChange(document, result, parent);
    return false;
  }
  std::optional<XMLSourceDelta> insertDelta = store->replace(
      appliedInsertionPlan.replacementOffset, appliedInsertionPlan.replacementLength, replacement);
  if (!insertDelta.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Invalid source replacement for node move", diagnosticRange);
    NotePartialSourceChange(document, result, parent);
    return false;
  }
  result.sourceDeltas.push_back(*insertDelta);
  return true;
}

}  // namespace

ApplySourceEditResult XMLDocument::insertNode(XMLNode parent, XMLNode node,
                                              std::optional<XMLNode> referenceNode) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::ElementSubtree;

  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(parent);
  if (!IsDocumentNode(*this, parent) || !IsDocumentNode(*this, node) ||
      (referenceNode.has_value() && !IsDocumentNode(*this, *referenceNode))) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot insert a node from another document", diagnosticRange);
    return result;
  }

  XMLSourceStore* store = sourceStore();
  if (store == nullptr) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot insert source-backed node without source text", diagnosticRange);
    return result;
  }

  if (parent.type() != XMLNode::Type::Element) {
    result.diagnostic = MakeEditDiagnostic("Cannot insert under a non-element node",
                                           MakeNodeDiagnosticRange(parent));
    return result;
  }

  if (node.type() == XMLNode::Type::Document) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot insert XML document root", MakeNodeDiagnosticRange(node));
    return result;
  }

  // Rebuilding the children of the node removes them before it reuses or reads them. Nodes that an
  // earlier edit removed stay until the end, because an argument can be one of them.
  auto& treeMutations = registry_->ctx().get<donner::components::TreeMutationContext>();
  std::shared_ptr<void> removedNodes = treeMutations.retainRemovedNodes();

  std::optional<XMLNode> currentParent = node.parentElement();
  std::optional<SourceRange> existingNodeLocation = node.getNodeLocation();
  if (currentParent.has_value() || existingNodeLocation.has_value()) {
    if (!currentParent.has_value() || !existingNodeLocation.has_value()) {
      result.diagnostic = MakeEditDiagnostic("Cannot move a partially source-backed node",
                                             MakeNodeDiagnosticRange(node));
      return result;
    }

    if (node.type() != XMLNode::Type::Element) {
      result.diagnostic = MakeEditDiagnostic("Moving non-element nodes is not implemented",
                                             MakeNodeDiagnosticRange(node));
      return result;
    }

    if (referenceNode.has_value() && *referenceNode == node) {
      return result;
    }

    std::optional<XMLNode> nextSibling = node.nextSibling();
    if (*currentParent == parent && ((!referenceNode.has_value() && !nextSibling.has_value()) ||
                                     (referenceNode.has_value() && nextSibling.has_value() &&
                                      *nextSibling == *referenceNode))) {
      return result;
    }

    if (IsAncestorOf(node, parent)) {
      result.diagnostic = MakeEditDiagnostic("Cannot move a node into its descendant",
                                             MakeNodeDiagnosticRange(node));
      return result;
    }

    std::optional<SourceEditRange> removalRange = ResolveEditRange(*existingNodeLocation, source());
    if (!removalRange.has_value()) {
      result.diagnostic = MakeEditDiagnostic("Cannot move node without a source range",
                                             MakeNodeDiagnosticRange(node));
      return result;
    }

    const std::string serialized(
        source().substr(removalRange->start, removalRange->end - removalRange->start));

    // Absorb the newline and indentation that put the node on its own line so moving it out
    // does not leave an orphaned, over-indented blank line behind. The serialized bytes above
    // are the node itself; the expanded range is only what gets deleted from the old spot.
    const SourceEditRange effectiveRemoval = ComputeEffectiveRemovalRange(source(), *removalRange);

    std::optional<NodeInsertionPlan> insertionPlan = GetNodeInsertionPlan(
        *this, parent, referenceNode, serialized, InsertionFormatting::kStructural);
    if (!insertionPlan.has_value()) {
      result.diagnostic =
          MakeEditDiagnostic("Cannot move node without a source insertion point", diagnosticRange);
      return result;
    }

    if (removalRange->start < insertionPlan->replacementOffset &&
        insertionPlan->replacementOffset < removalRange->end) {
      result.diagnostic =
          MakeEditDiagnostic("Cannot move a node inside its own source range", diagnosticRange);
      return result;
    }

    ParseResult<StructuralReparse> parsedMoved = ParseStructuralSubtree(
        *this, parent, node, serialized, *removalRange, MakeNodeDiagnosticRange(node),
        "Moved source did not produce an element",
        CollectDescendantRanges(node, removalRange->start));
    if (parsedMoved.hasError()) {
      result.diagnostic = std::move(parsedMoved).error();
      return result;
    }
    const XMLNode& parsedNode = parsedMoved.result().node;
    const bool syncByPosition = parsedMoved.result().syncByPosition;

    NodeInsertionPlan appliedInsertionPlan = *insertionPlan;
    const std::string replacement =
        appliedInsertionPlan.prefix + serialized + appliedInsertionPlan.suffix;
    if (!ApplyMovedNodeSourceDeltas(*this, store, parent, *removalRange, effectiveRemoval,
                                    replacement, appliedInsertionPlan, diagnosticRange, result)) {
      return result;
    }

    result.applied = true;
    ClearSourceLocationsRecursive(node);
    ApplyParentInsertionPlan(parent, appliedInsertionPlan);
    if (syncByPosition) {
      SyncSourceLocationsFromParsedByPosition(node, parsedNode,
                                              appliedInsertionPlan.insertedNodeOffset);
    } else {
      SyncMovedNode(*this, node, parsedMoved.result(), appliedInsertionPlan.insertedNodeOffset);
    }
    parent.insertBeforeWithoutReport(node, referenceNode);
    result.mutations.push_back(XMLMutation{
        .kind = XMLMutation::Kind::NodeRemoved,
        .node = node,
        .attributeName = XMLQualifiedName(""),
        .value = std::nullopt,
        .scope = ReparseScope::ElementSubtree,
    });
    result.mutations.push_back(XMLMutation{
        .kind = XMLMutation::Kind::NodeInserted,
        .node = node,
        .attributeName = XMLQualifiedName(""),
        .value = std::nullopt,
        .scope = ReparseScope::ElementSubtree,
    });
    NoteConstructedSourceChange(*this, result, parent);
    removedNodes.reset();
    treeMutations.freeRemovedNodes();
    return result;
  }

  const Expected<std::string, WriteError> written = WriteXmlNode(node);
  if (!written.has_value()) {
    result.diagnostic = MakeEditDiagnostic(written.error().message, diagnosticRange);
    return result;
  }
  const std::string& serialized = written.value();
  std::optional<NodeInsertionPlan> insertionPlan = GetNodeInsertionPlan(
      *this, parent, referenceNode, serialized, InsertionFormatting::kStructural);
  if (!insertionPlan.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot insert node without a source insertion point", diagnosticRange);
    return result;
  }

  ParseResult<StructuralReparse> parsedInserted =
      ParseStructuralSubtree(*this, parent, node, serialized,
                             SourceEditRange{.start = insertionPlan->insertedNodeOffset,
                                             .end = insertionPlan->insertedNodeOffset},
                             diagnosticRange, "Serialized node did not produce an element");
  if (parsedInserted.hasError()) {
    result.diagnostic = std::move(parsedInserted).error();
    return result;
  }
  const XMLNode& parsedNode = parsedInserted.result().node;
  const bool syncByPosition = parsedInserted.result().syncByPosition;

  const std::string replacement = insertionPlan->prefix + serialized + insertionPlan->suffix;
  std::optional<XMLSourceDelta> delta = store->replace(
      insertionPlan->replacementOffset, insertionPlan->replacementLength, replacement);
  if (!delta.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Invalid source replacement for node insertion", diagnosticRange);
    return result;
  }

  result.applied = true;
  result.sourceDeltas.push_back(*delta);

  ApplyParentInsertionPlan(parent, *insertionPlan);

  if (syncByPosition) {
    SyncSourceLocationsFromParsedByPosition(node, parsedNode, insertionPlan->insertedNodeOffset);
  } else {
    SyncNodeFromParsed(*this, node, parsedNode, insertionPlan->insertedNodeOffset);
  }
  parent.insertBeforeWithoutReport(node, referenceNode);
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeInserted,
      .node = node,
      .attributeName = XMLQualifiedName(""),
      .value = std::nullopt,
      .scope = ReparseScope::ElementSubtree,
  });
  NoteConstructedSourceChange(*this, result, parent);
  removedNodes.reset();
  treeMutations.freeRemovedNodes();
  return result;
}

ApplySourceEditResult XMLDocument::removeNode(XMLNode node) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::ElementSubtree;

  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(node);
  if (!IsDocumentNode(*this, node)) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot remove a node from another document", diagnosticRange);
    return result;
  }

  XMLSourceStore* store = sourceStore();
  if (store == nullptr) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot remove source-backed node without source text", diagnosticRange);
    return result;
  }

  if (node.type() == XMLNode::Type::Document) {
    result.diagnostic = MakeEditDiagnostic("Cannot remove XML document root", diagnosticRange);
    return result;
  }

  std::optional<SourceRange> nodeLocation = node.getNodeLocation();
  std::optional<SourceEditRange> removalRange =
      nodeLocation.has_value() ? ResolveEditRange(*nodeLocation, source()) : std::nullopt;
  if (!removalRange.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot remove node without a source range", diagnosticRange);
    return result;
  }

  std::optional<XMLSourceDelta> delta = store->replace(
      removalRange->start, removalRange->end - removalRange->start, std::string_view());
  if (!delta.has_value()) {
    result.diagnostic =
        MakeEditDiagnostic("Invalid source replacement for node removal", diagnosticRange);
    return result;
  }

  result.applied = true;
  result.sourceDeltas.push_back(*delta);

  ClearSourceLocationsRecursive(node);
  node.remove();
  result.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeRemoved,
      .node = node,
      .attributeName = XMLQualifiedName(""),
      .value = std::nullopt,
      .scope = ReparseScope::ElementSubtree,
  });
  NoteConstructedSourceChange(*this, result, node);
  return result;
}

namespace internal {

bool IsAttachedWithoutSelectedAncestor(const Registry& registry, Entity entity, Entity rootEntity,
                                       const std::unordered_set<Entity>& entities) {
  Entity current = registry.get<donner::components::TreeComponent>(entity).parent();
  while (current != entt::null) {
    if (entities.contains(current)) {
      return false;
    }
    if (current == rootEntity) {
      return true;
    }
    current = registry.get<donner::components::TreeComponent>(current).parent();
  }
  return false;
}

struct PendingNodeRemoval {
  XMLNode node;
  SourceEditRange range;
};

std::pair<std::vector<XMLNode>, std::unordered_set<Entity>> FilterRemovableNodes(
    const XMLDocument& document, std::span<const XMLNode> nodes) {
  std::vector<XMLNode> candidates;
  candidates.reserve(nodes.size());
  std::unordered_set<Entity> candidateEntities;
  candidateEntities.reserve(nodes.size());
  for (const XMLNode& node : nodes) {
    if (!IsDocumentNode(document, node) || !node.entityHandle().valid() ||
        node.type() == XMLNode::Type::Document ||
        node.entityHandle().get<donner::components::TreeComponent>().parent() == entt::null) {
      continue;
    }
    if (candidateEntities.insert(node.entityHandle().entity()).second) {
      candidates.push_back(node);
    }
  }
  return {std::move(candidates), std::move(candidateEntities)};
}

std::optional<std::vector<PendingNodeRemoval>> ResolveTopLevelRemovals(
    const XMLDocument& document, const Registry& registry, std::span<const XMLNode> candidates,
    const std::unordered_set<Entity>& candidateEntities, std::optional<ParseDiagnostic>& error) {
  std::vector<PendingNodeRemoval> surviving;
  surviving.reserve(candidates.size());
  const Entity rootEntity = document.rootEntityHandle().entity();
  for (const XMLNode& node : candidates) {
    if (!IsAttachedWithoutSelectedAncestor(registry, node.entityHandle().entity(), rootEntity,
                                           candidateEntities)) {
      continue;
    }
    std::optional<SourceRange> nodeLocation = node.getNodeLocation();
    std::optional<SourceEditRange> removalRange =
        nodeLocation.has_value() ? ResolveEditRange(*nodeLocation, document.source())
                                 : std::nullopt;
    if (!removalRange.has_value()) {
      error = MakeEditDiagnostic("Cannot remove node without a source range",
                                 MakeNodeDiagnosticRange(node));
      return std::nullopt;
    }
    surviving.push_back(PendingNodeRemoval{.node = node, .range = *removalRange});
  }
  std::sort(surviving.begin(), surviving.end(),
            [](const PendingNodeRemoval& lhs, const PendingNodeRemoval& rhs) {
              return lhs.range.start < rhs.range.start;
            });
  return surviving;
}

}  // namespace internal

ApplySourceEditResult XMLDocument::removeNodes(std::span<const XMLNode> nodes) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::ElementSubtree;
  if (nodes.empty()) {
    return result;
  }

  auto [candidates, candidateEntities] = internal::FilterRemovableNodes(*this, nodes);
  if (candidates.empty()) {
    return result;
  }

  XMLSourceStore* store = sourceStore();
  if (store == nullptr) {
    result.diagnostic = MakeEditDiagnostic("Cannot remove source-backed nodes without source text",
                                           MakeNodeDiagnosticRange(candidates.front()));
    return result;
  }

  auto surviving = internal::ResolveTopLevelRemovals(*this, *registry_, candidates,
                                                     candidateEntities, result.diagnostic);
  if (!surviving.has_value() || surviving->empty()) {
    return result;
  }

  std::vector<SourceEditRange> ranges;
  ranges.reserve(surviving->size());
  for (const internal::PendingNodeRemoval& entry : *surviving) {
    ranges.push_back(entry.range);
  }

  std::optional<std::vector<XMLSourceDelta>> deltas = store->removeRanges(ranges);
  if (!deltas.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Invalid source replacement for node removal",
                                           MakeNodeDiagnosticRange(surviving->front().node));
    return result;
  }

  result.applied = true;
  result.sourceDeltas = std::move(*deltas);
  result.mutations.reserve(surviving->size());
  for (internal::PendingNodeRemoval& entry : *surviving) {
    ClearSourceLocationsRecursive(entry.node);
    entry.node.remove();
    result.mutations.push_back(XMLMutation{
        .kind = XMLMutation::Kind::NodeRemoved,
        .node = entry.node,
        .attributeName = XMLQualifiedName(""),
        .value = std::nullopt,
        .scope = ReparseScope::ElementSubtree,
    });
  }
  NoteConstructedSourceChange(*this, result, surviving->front().node);
  return result;
}

namespace internal {

/// True when \p entry can be the insertion that produced source version \p expectedVersion.
bool IsRevertibleInsertion(const XMLDocument& document, const XMLDocument::NodeInsertion& entry,
                           std::uint64_t expectedVersion, std::size_t remainingBytes) {
  const XMLSourceDelta& delta = entry.insertion;
  return IsDocumentNode(document, entry.node) && entry.node.type() != XMLNode::Type::Document &&
         entry.node.parentElement().has_value() && delta.removedLength == 0 &&
         delta.insertedLength != 0 && delta.offset <= document.source().size() &&
         delta.insertedLength <= remainingBytes && delta.sourceVersion == expectedVersion;
}

/// Move earlier insertion regions to account for a later pure insertion. An insertion at an
/// earlier region's start lands before it; one strictly inside it grows it.
void ShiftEarlierInsertionRegions(std::vector<SourceEditRange>& regions,
                                  const XMLSourceDelta& later) {
  for (SourceEditRange& earlier : regions) {
    if (later.offset <= earlier.start) {
      earlier.start += later.insertedLength;
      earlier.end += later.insertedLength;
    } else if (later.offset < earlier.end) {
      earlier.end += later.insertedLength;
    }
  }
}

/// Where each insertion's bytes sit in the current source, or nullopt when \p insertions are not
/// the latest consecutive pure insertions.
std::optional<std::vector<SourceEditRange>> LatestInsertionRegions(
    const XMLDocument& document, std::span<const XMLDocument::NodeInsertion> insertions,
    std::uint64_t currentVersion) {
  const std::size_t count = insertions.size();
  if (count - 1 > currentVersion) {
    return std::nullopt;
  }
  std::vector<SourceEditRange> regions;
  regions.reserve(count);
  std::size_t insertedTotal = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const XMLDocument::NodeInsertion& entry = insertions[i];
    if (!IsRevertibleInsertion(document, entry, currentVersion - (count - 1 - i),
                               document.source().size() - insertedTotal)) {
      return std::nullopt;
    }
    insertedTotal += entry.insertion.insertedLength;
    ShiftEarlierInsertionRegions(regions, entry.insertion);
    regions.push_back(
        SourceEditRange{.start = entry.insertion.offset,
                        .end = entry.insertion.offset + entry.insertion.insertedLength});
  }
  return regions;
}

/// True when every inserted node's source range lies within the bytes its insertion added.
bool InsertedNodesLieInRegions(std::string_view source,
                               std::span<const XMLDocument::NodeInsertion> insertions,
                               const std::vector<SourceEditRange>& regions) {
  for (std::size_t i = 0; i < insertions.size(); ++i) {
    const std::optional<SourceRange> location = insertions[i].node.getNodeLocation();
    const std::optional<SourceEditRange> nodeRange =
        location.has_value() ? ResolveEditRange(*location, source) : std::nullopt;
    if (!nodeRange.has_value() || regions[i].end > source.size() ||
        nodeRange->start < regions[i].start || nodeRange->end > regions[i].end) {
      return false;
    }
  }
  return true;
}

/// Remove one insertion's bytes and detach its node, appending the edit to \p result.
bool RevertNodeInsertion(XMLDocument& document, XMLSourceStore& store,
                         const XMLDocument::NodeInsertion& entry, ApplySourceEditResult& result) {
  XMLNode node = entry.node;
  std::optional<XMLSourceDelta> delta =
      store.replace(entry.insertion.offset, entry.insertion.insertedLength, std::string_view());
  if (!delta.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Invalid source replacement for insertion revert",
                                           MakeNodeDiagnosticRange(node));
    return false;
  }

  ApplySourceEditResult step;
  step.scope = ReparseScope::ElementSubtree;
  step.sourceDeltas.push_back(*delta);
  ClearSourceLocationsRecursive(node);
  node.remove();
  step.mutations.push_back(XMLMutation{
      .kind = XMLMutation::Kind::NodeRemoved,
      .node = node,
      .attributeName = XMLQualifiedName(""),
      .value = std::nullopt,
      .scope = ReparseScope::ElementSubtree,
  });
  NoteConstructedSourceChange(document, step, node);
  result.applied = true;
  result.sourceDeltas.insert(result.sourceDeltas.end(), step.sourceDeltas.begin(),
                             step.sourceDeltas.end());
  result.mutations.insert(result.mutations.end(), step.mutations.begin(), step.mutations.end());
  return true;
}

}  // namespace internal

ApplySourceEditResult XMLDocument::revertNodeInsertions(std::span<const NodeInsertion> insertions) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::ElementSubtree;
  if (insertions.empty()) {
    return result;
  }

  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(insertions.back().node);
  XMLSourceStore* store = sourceStore();
  if (store == nullptr) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot revert node insertions without source text", diagnosticRange);
    return result;
  }

  const std::optional<std::vector<SourceEditRange>> regions =
      LatestInsertionRegions(*this, insertions, store->sourceVersion());
  if (!regions.has_value()) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot revert node insertions that are not the latest source edits", diagnosticRange);
    return result;
  }
  if (!InsertedNodesLieInRegions(source(), insertions, *regions)) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot revert a node that lies outside its source insertion", diagnosticRange);
    return result;
  }

  // Newest first: each revert returns the source to the state its insertion was applied to, so
  // every older delta's offset is valid again when its turn comes.
  for (std::size_t i = insertions.size(); i-- > 0;) {
    if (!RevertNodeInsertion(*this, *store, insertions[i], result)) {
      break;
    }
  }
  return result;
}

namespace {

/// Which nodes a new text replaces.
enum class ReplacedNodes { KeepElements, All };

/// Whether each opening tag in \p content has its closing tag there and the other way around.
/// Entity references are not expanded.
bool HasPairedTags(std::string_view content) {
  std::vector<std::string_view> open;
  bool paired = true;
  bool closing = false;
  Tokenize(content, [&](const XMLToken& token) {
    const std::string_view text = token.text(content);
    if (token.type == XMLTokenType::ErrorRecovery) {
      paired = false;
    } else if (token.type == XMLTokenType::TagOpen) {
      closing = text == "</";
    } else if (token.type == XMLTokenType::TagName && !closing) {
      open.push_back(text);
    } else if (token.type == XMLTokenType::TagName && (open.empty() || open.back() != text)) {
      paired = false;
    } else if (token.type == XMLTokenType::TagName || token.type == XMLTokenType::TagSelfClose) {
      open.pop_back();
    }
  });
  return paired && open.empty();
}

/**
 * Whether \p range, which a new text of an element replaces, is only content of that element. If an
 * edit split the element, the range can reach into another element, which would be removed.
 */
bool IsWithinOneElement(const XMLDocument& document, const SourceRange& range) {
  const std::string_view source = document.source();
  const std::optional<SourceEditRange> content = ResolveEditRange(range, source);
  return content.has_value() &&
         HasPairedTags(source.substr(content->start, content->end - content->start));
}

ApplySourceEditResult ReplaceElementText(XMLDocument& document, XMLNode element,
                                         std::string_view text, ReplacedNodes replacedNodes) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::TextNode;

  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(element);
  if (!IsDocumentNode(document, element)) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot set text on a node from another document", diagnosticRange);
    return result;
  }

  if (document.sourceStore() == nullptr) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot set text on a node without source text", diagnosticRange);
    return result;
  }

  if (element.type() != XMLNode::Type::Element) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot set text on a non-element node", diagnosticRange);
    return result;
  }

  const RcString ownedText(text);
  text = std::string_view(ownedText);
  const std::optional<RcString> escaped = EscapeTextContent(text);
  if (!escaped.has_value()) {
    result.diagnostic = MakeEditDiagnostic("Text content cannot be represented in well-formed XML",
                                           diagnosticRange);
    return result;
  }

  const ElementTextReplacement replacement =
      GetElementTextReplacement(element, replacedNodes == ReplacedNodes::All);
  if (replacement.invalid || !HasUsableContentPosition(document, element) ||
      (replacement.location.has_value() && !IsWithinOneElement(document, *replacement.location))) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot set text without complete source boundaries", diagnosticRange);
    return result;
  }
  if (replacement.location) {
    return ReplaceExistingElementText(document, element, text, std::string_view(*escaped),
                                      replacement);
  }

  return InsertElementText(document, element, text, std::string_view(*escaped),
                           replacement.allText);
}

}  // namespace

ApplySourceEditResult XMLDocument::setElementText(XMLNode element, std::string_view text) {
  return ReplaceElementText(*this, element, text, ReplacedNodes::KeepElements);
}

ApplySourceEditResult XMLDocument::replaceElementContent(XMLNode element, std::string_view text) {
  return ReplaceElementText(*this, element, text, ReplacedNodes::All);
}

namespace {

std::optional<XMLNode> ResolveTextSpanTarget(const XMLNode& element,
                                             std::optional<std::size_t> childIndex) {
  if (!childIndex.has_value()) {
    return element;
  }
  std::size_t index = 0;
  for (std::optional<XMLNode> child = element.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() != XMLNode::Type::Data && child->type() != XMLNode::Type::CData) {
      continue;
    }
    if (index == *childIndex) {
      return child;
    }
    ++index;
  }
  return std::nullopt;
}

std::optional<SourceRange> TextSpanBaseLocation(const XMLNode& target) {
  if (target.type() == XMLNode::Type::Element) {
    const std::optional<SourceRange> opening = target.getOpeningTagLocation();
    const std::optional<SourceRange> closing = target.getClosingTagLocation();
    if (opening.has_value() && closing.has_value()) {
      return SourceRange{opening->end, closing->start};
    }
  }
  if (std::optional<SourceRange> loc = target.getValueLocation()) {
    return loc;
  }
  if (target.type() == XMLNode::Type::Data) {
    return target.getNodeLocation();
  }
  return std::nullopt;
}

struct ValidatedTextSpanEdit {
  std::size_t start = 0;
  std::size_t end = 0;
  const std::string* replacement = nullptr;
};

std::optional<ValidatedTextSpanEdit> ResolveOneTextSpanEdit(const XMLNode& element,
                                                            const XMLTextSpanEdit& edit) {
  const std::optional<XMLNode> target = ResolveTextSpanTarget(element, edit.childIndex);
  if (!target.has_value()) {
    return std::nullopt;
  }
  const std::optional<SourceRange> baseLoc = TextSpanBaseLocation(*target);
  if (!baseLoc.has_value() || !baseLoc->start.offset.has_value() ||
      !baseLoc->end.offset.has_value()) {
    return std::nullopt;
  }
  const std::size_t baseStart = *baseLoc->start.offset;
  const std::size_t baseEnd = *baseLoc->end.offset;
  if (baseEnd < baseStart || edit.startOffset > edit.endOffset ||
      edit.endOffset > baseEnd - baseStart) {
    return std::nullopt;
  }
  return ValidatedTextSpanEdit{
      .start = baseStart + edit.startOffset,
      .end = baseStart + edit.endOffset,
      .replacement = &edit.replacement,
  };
}

std::optional<std::vector<ValidatedTextSpanEdit>> ResolveValidatedTextSpanEdits(
    const XMLNode& element, std::span<const XMLTextSpanEdit> edits) {
  std::vector<ValidatedTextSpanEdit> resolved;
  resolved.reserve(edits.size());
  std::size_t previousEnd = 0;
  for (const XMLTextSpanEdit& edit : edits) {
    const std::optional<ValidatedTextSpanEdit> validated = ResolveOneTextSpanEdit(element, edit);
    if (!validated.has_value() || (!resolved.empty() && validated->start < previousEnd)) {
      return std::nullopt;
    }
    previousEnd = validated->end;
    resolved.push_back(*validated);
  }
  return resolved;
}

void AppendSpanStepResult(ApplySourceEditResult& combined, ApplySourceEditResult step) {
  if (static_cast<std::uint8_t>(step.scope) > static_cast<std::uint8_t>(combined.scope)) {
    combined.scope = step.scope;
  }
  combined.sourceDeltas.insert(combined.sourceDeltas.end(), step.sourceDeltas.begin(),
                               step.sourceDeltas.end());
  combined.mutations.insert(combined.mutations.end(),
                            std::make_move_iterator(step.mutations.begin()),
                            std::make_move_iterator(step.mutations.end()));
  if (step.diagnostic.has_value() && !combined.diagnostic.has_value()) {
    combined.diagnostic = std::move(step.diagnostic);
  }
}

}  // namespace

ApplySourceEditResult XMLDocument::replaceElementTextSpans(XMLNode element,
                                                           std::span<const XMLTextSpanEdit> edits) {
  ApplySourceEditResult result;
  result.scope = ReparseScope::TextNode;

  const SourceRange diagnosticRange = MakeNodeDiagnosticRange(element);
  if (!IsDocumentNode(*this, element)) {
    result.diagnostic = MakeEditDiagnostic(
        "Cannot replace text spans on a node from another document", diagnosticRange);
    return result;
  }
  if (sourceStore() == nullptr) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot replace text spans without source text", diagnosticRange);
    return result;
  }
  if (element.type() != XMLNode::Type::Element) {
    result.diagnostic =
        MakeEditDiagnostic("Cannot replace text spans on a non-element node", diagnosticRange);
    return result;
  }
  if (edits.empty()) {
    return result;
  }

  const std::optional<std::vector<ValidatedTextSpanEdit>> resolved =
      ResolveValidatedTextSpanEdits(element, edits);
  if (!resolved.has_value() || !HasUsableContentPosition(*this, element)) {
    result.diagnostic = MakeEditDiagnostic("Invalid text span edit range", diagnosticRange);
    return result;
  }

  for (auto it = resolved->rbegin(); it != resolved->rend(); ++it) {
    ApplySourceEditResult step = applySourceEdit(XMLEditIntent{
        .range = SourceRange{FileOffset::Offset(it->start), FileOffset::Offset(it->end)},
        .replacement = *it->replacement,
        .sourceVersion = sourceVersion(),
    });
    const bool stepApplied = step.applied;
    AppendSpanStepResult(result, std::move(step));
    if (!stepApplied) {
      result.applied = false;
      return result;
    }
  }

  result.applied = true;
  return result;
}

void XMLDocument::setSource(std::string source, std::size_t maximumSourceSize) {
  XMLDocumentContext& context = registry_->ctx().get<XMLDocumentContext>();
  const XMLSourceStore* previousStore = context.sourceStoreHolder->store.get();
  std::uint64_t nextVersion = 0;
  if (previousStore != nullptr) {
    UTILS_RELEASE_ASSERT_MSG(
        previousStore->sourceVersion() != std::numeric_limits<std::uint64_t>::max(),
        "XML source version exhausted");
    nextVersion = previousStore->sourceVersion() + 1;
  }
  std::shared_ptr<XMLSourceStore> nextStore =
      std::make_shared<XMLSourceStore>(std::move(source), maximumSourceSize, nextVersion);

  // The existing tree has not been reparsed against these bytes. Drop source
  // locations from attached and detached nodes while the old store still owns
  // their anchors, so reused anchor ids cannot resolve into the new source.
  for (Entity entity : registry_->view<donner::components::TreeComponent>()) {
    if (std::optional<XMLNode> node = XMLNode::TryCast(EntityHandle(*registry_, entity))) {
      node->clearSourceLocation();
    }
  }

  context.sourceStoreHolder->store = std::move(nextStore);
  context.unreparsedSpans.clear();
  context.declaredDoctypeInternalSubset = false;
  context.sourceRequiresDocumentEntityParser = false;
  context.sourceRequiresDocumentReparse = false;
  context.sourceParserOptions.reset();
}

Expected<std::string, WriteError> WriteXmlDocument(const XMLDocument& document) {
  return internal::WriteXmlEntity(document.rootEntityHandle());
}

}  // namespace donner::xml
