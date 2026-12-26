#include "donner/base/xml/XMLNode.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/FileOffset.h"
#include "donner/base/MathUtils.h"
#include "donner/base/Utf8.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLNodeTypeComponent.h"
#include "donner/base/xml/XMLParser.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/TreeMutationContext.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/base/xml/components/XMLValueComponent.h"

namespace donner::xml {

using components::XMLDocumentContext;
using components::XMLNamespaceContext;
using components::XMLNodeTypeComponent;
using donner::components::AttributesComponent;
using donner::components::TreeComponent;

namespace {

// TODO: Move to its own header
struct SourceOffsetComponent {
  std::optional<FileOffset> startOffset;
  std::optional<FileOffset> endOffset;
  std::optional<SourceAnchorSpan> anchorSpan;
  std::optional<SourceAnchorSpan> openingTagSpan;
  std::optional<SourceAnchorSpan> closingTagSpan;
  std::optional<SourceAnchorSpan> valueSpan;
  std::uint64_t anchorSourceVersion = 0;
};

struct ProjectionRecordBudget {
  std::size_t liveRecords = 0;
  std::size_t liveBytes = 0;
};

/// Owns an existing source span after its projected XML node can be collected.
struct ProjectedTextRecord {
  std::shared_ptr<XMLSourceStore> store;
  std::shared_ptr<ProjectionRecordBudget> budget;
  SourceAnchorSpan span;
  std::optional<SourceAnchorSpan> valueSpan;
  ResolvedSourceSpan range;
  std::size_t prefixEnd = 0;
  Entity originalNode;
  XMLNode::Type type;
  RcString value;

  ProjectedTextRecord(std::shared_ptr<XMLSourceStore> sourceStore,
                      std::shared_ptr<ProjectionRecordBudget> recordBudget,
                      SourceAnchorSpan sourceSpan, std::optional<SourceAnchorSpan> payloadSpan,
                      ResolvedSourceSpan sourceRange, Entity node, XMLNode::Type nodeType,
                      RcString text)
      : store(std::move(sourceStore)),
        budget(std::move(recordBudget)),
        span(sourceSpan),
        valueSpan(payloadSpan),
        range(sourceRange),
        originalNode(node),
        type(nodeType),
        value(std::move(text)) {
    ++budget->liveRecords;
    budget->liveBytes += value.size();
  }
  ProjectedTextRecord(const ProjectedTextRecord&) = delete;
  ProjectedTextRecord& operator=(const ProjectedTextRecord&) = delete;
  ProjectedTextRecord(ProjectedTextRecord&&) noexcept = default;
  ProjectedTextRecord& operator=(ProjectedTextRecord&& other) noexcept {
    std::swap(store, other.store);
    std::swap(budget, other.budget);
    std::swap(span, other.span);
    std::swap(valueSpan, other.valueSpan);
    std::swap(range, other.range);
    std::swap(prefixEnd, other.prefixEnd);
    std::swap(originalNode, other.originalNode);
    std::swap(type, other.type);
    std::swap(value, other.value);
    return *this;
  }
  ~ProjectedTextRecord() {
    if (store) {
      store->invalidateAnchor(span.start);
      store->invalidateAnchor(span.end);
      if (valueSpan) {
        store->invalidateAnchor(valueSpan->start);
        store->invalidateAnchor(valueSpan->end);
      }
    }
    if (budget) {
      --budget->liveRecords;
      budget->liveBytes -= value.size();
    }
  }
};
static_assert(!std::is_copy_constructible_v<ProjectedTextRecord>);
static_assert(std::is_nothrow_move_constructible_v<ProjectedTextRecord>);
static_assert(std::is_nothrow_move_assignable_v<ProjectedTextRecord>);

struct ProjectedTextRecordsComponent {
  ProjectedTextRecordsComponent() = default;
  ProjectedTextRecordsComponent(const ProjectedTextRecordsComponent&) = delete;
  ProjectedTextRecordsComponent& operator=(const ProjectedTextRecordsComponent&) = delete;
  ProjectedTextRecordsComponent(ProjectedTextRecordsComponent&&) noexcept = default;
  ProjectedTextRecordsComponent& operator=(ProjectedTextRecordsComponent&&) noexcept = default;
  std::vector<ProjectedTextRecord> records;
  std::uint64_t spanResolutions = 0;
  XMLSourceStore* indexedStore = nullptr;
  std::optional<std::uint64_t> indexedVersion;
};
static_assert(!std::is_copy_constructible_v<ProjectedTextRecordsComponent>);
static_assert(std::is_nothrow_move_constructible_v<ProjectedTextRecordsComponent>);
static_assert(std::is_nothrow_move_assignable_v<ProjectedTextRecordsComponent>);

/// Maintain the interval index after insertion or erasure; chronological capture appends once.
void UpdateProjectionPrefix(ProjectedTextRecordsComponent& component, std::size_t start) {
  std::size_t end = start == 0 ? 0 : component.records[start - 1].prefixEnd;
  for (std::size_t i = start; i < component.records.size(); ++i) {
    end = std::max(end, component.records[i].range.end);
    component.records[i].prefixEnd = end;
  }
}

/// Only a surviving raw XML handle needs this link to invalidate its parent-owned record.
struct ProjectedTextParentComponent {
  Entity parent;
};

void ClearTextProjectionProvenance(EntityHandle handle) {
  if (const auto* link = handle.try_get<ProjectedTextParentComponent>();
      link && handle.registry()->valid(link->parent)) {
    if (auto* records = handle.registry()->try_get<ProjectedTextRecordsComponent>(link->parent)) {
      const Entity original = handle.entity();
      if (std::erase_if(records->records, [original](const auto& record) {
            return record.originalNode == original;
          }) != 0) {
        UpdateProjectionPrefix(*records, 0);
      }
    }
  }
  handle.remove<ProjectedTextParentComponent>();
}

/// Serialize an XMLQualifiedNameRef to XML syntax (ns:name or just name).
void AppendQualifiedName(std::string& out, const XMLQualifiedNameRef& qname) {
  if (!qname.namespacePrefix.empty()) {
    out.append(qname.namespacePrefix);
    out.push_back(':');
  }
  out.append(qname.name);
}

/// Returns true if any direct child is a non-Data/non-CData element (i.e. an Element node).
/// Used to decide whether to apply block-level indentation.
bool HasElementChildren(const XMLNode& node) {
  for (std::optional<XMLNode> child = node.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() == XMLNode::Type::Element) {
      return true;
    }
  }
  return false;
}

XMLSourceStore* GetSourceStore(EntityHandle handle) {
  return handle.registry()->ctx().get<XMLDocumentContext>().sourceStoreHolder->store.get();
}

void InvalidateAnchors(XMLSourceStore& sourceStore, SourceAnchorSpan span) {
  sourceStore.invalidateAnchor(span.start);
  sourceStore.invalidateAnchor(span.end);
}

void InvalidateOptionalAnchors(XMLSourceStore& sourceStore, std::optional<SourceAnchorSpan>& span) {
  if (span.has_value()) {
    InvalidateAnchors(sourceStore, *span);
    span = std::nullopt;
  }
}

SourceAnchorId ToAnchorId(std::uint32_t value) {
  return SourceAnchorId{value};
}

SourceAnchorSpan FullSpan(const AttributesComponent::AttributeSourceAnchors& anchors) {
  return SourceAnchorSpan{
      .start = ToAnchorId(anchors.fullStartAnchorId),
      .end = ToAnchorId(anchors.fullEndAnchorId),
  };
}

SourceAnchorSpan ValueSpan(const AttributesComponent::AttributeSourceAnchors& anchors) {
  return SourceAnchorSpan{
      .start = ToAnchorId(anchors.valueStartAnchorId),
      .end = ToAnchorId(anchors.valueEndAnchorId),
  };
}

void InvalidateAttributeAnchors(XMLSourceStore& sourceStore,
                                const AttributesComponent::AttributeSourceAnchors& anchors) {
  sourceStore.invalidateAnchor(ToAnchorId(anchors.fullStartAnchorId));
  sourceStore.invalidateAnchor(ToAnchorId(anchors.fullEndAnchorId));
  sourceStore.invalidateAnchor(ToAnchorId(anchors.valueStartAnchorId));
  sourceStore.invalidateAnchor(ToAnchorId(anchors.valueEndAnchorId));
}

std::optional<SourceRange> ResolveSourceRange(XMLSourceStore& sourceStore, SourceAnchorSpan span) {
  std::optional<ResolvedSourceSpan> resolved = sourceStore.resolveSpan(span);
  if (!resolved.has_value()) {
    return std::nullopt;
  }

  return SourceRange{
      FileOffset::Offset(resolved->start),
      FileOffset::Offset(resolved->end),
  };
}

std::optional<SourceRange> ResolveAuxiliarySourceRange(
    EntityHandle handle, const std::optional<SourceAnchorSpan>& span) {
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceStore == nullptr || !span.has_value()) {
    return std::nullopt;
  }

  return ResolveSourceRange(*sourceStore, *span);
}

void SetAuxiliarySourceAnchorSpan(EntityHandle handle, std::optional<SourceAnchorSpan>& target,
                                  SourceRange range, SourceAnchorBias startBias,
                                  SourceAnchorBias endBias) {
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceStore == nullptr || !range.start.offset.has_value() || !range.end.offset.has_value() ||
      *range.end.offset < *range.start.offset) {
    if (sourceStore != nullptr) {
      InvalidateOptionalAnchors(*sourceStore, target);
    }
    target = std::nullopt;
    return;
  }

  InvalidateOptionalAnchors(*sourceStore, target);
  target = sourceStore->createSpan(*range.start.offset, *range.end.offset, startBias, endBias);
}

void UpdateSourceAnchorSpan(EntityHandle handle, SourceOffsetComponent& offset) {
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceStore == nullptr || !offset.startOffset.has_value() || !offset.endOffset.has_value() ||
      !offset.startOffset->offset.has_value() || !offset.endOffset->offset.has_value()) {
    return;
  }

  if (offset.anchorSpan.has_value()) {
    InvalidateAnchors(*sourceStore, *offset.anchorSpan);
    offset.anchorSpan = std::nullopt;
  }

  const XMLNode::Type nodeType = handle.get<XMLNodeTypeComponent>().type();
  const SourceAnchorBias startBias =
      nodeType == XMLNode::Type::Data ? SourceAnchorBias::Before : SourceAnchorBias::After;
  const SourceAnchorBias endBias =
      nodeType == XMLNode::Type::Data ? SourceAnchorBias::After : SourceAnchorBias::Before;
  offset.anchorSpan = sourceStore->createSpan(offset.startOffset->offset.value(),
                                              offset.endOffset->offset.value(), startBias, endBias);
  if (offset.anchorSpan.has_value()) {
    offset.anchorSourceVersion = sourceStore->sourceVersion();
  }
}

/**
 * Replace the stored offsets with the node's current position if the source has changed since they
 * were stored, so that setting one endpoint keeps the other where it is now. An endpoint whose text
 * was deleted is cleared.
 */
void MoveStoredOffsetsToCurrentSource(EntityHandle handle, SourceOffsetComponent& offset) {
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceStore == nullptr || !offset.anchorSpan.has_value() ||
      sourceStore->sourceVersion() == offset.anchorSourceVersion) {
    return;
  }

  const auto resolve = [sourceStore](SourceAnchorId anchor) {
    const std::optional<std::size_t> resolved = sourceStore->resolveAnchor(anchor);
    return resolved.has_value() ? std::make_optional(FileOffset::Offset(*resolved)) : std::nullopt;
  };
  offset.startOffset = resolve(offset.anchorSpan->start);
  offset.endOffset = resolve(offset.anchorSpan->end);
  InvalidateAnchors(*sourceStore, *offset.anchorSpan);
  offset.anchorSpan = std::nullopt;
}

/// Attach line and column numbers to a node offset recorded by the parser. The parser stores
/// plain byte offsets because resolving line numbers for every node costs more than the rest of
/// the parse; node offsets are the ones surfaced in diagnostics, so they are resolved on read.
std::optional<FileOffset> AddLineInfo(std::optional<FileOffset> offset,
                                      XMLSourceStore* sourceStore) {
  if (sourceStore == nullptr || !offset.has_value()) {
    return offset;
  }

  return sourceStore->resolveLineInfo(*offset);
}

std::optional<FileOffset> ResolveStartOffset(const SourceOffsetComponent& offset,
                                             XMLSourceStore* sourceStore) {
  if (sourceStore != nullptr && offset.anchorSpan.has_value() &&
      sourceStore->sourceVersion() != offset.anchorSourceVersion) {
    std::optional<std::size_t> resolved = sourceStore->resolveAnchor(offset.anchorSpan->start);
    if (!resolved.has_value()) {
      return std::nullopt;
    }

    return FileOffset::Offset(*resolved);
  }

  return AddLineInfo(offset.startOffset, sourceStore);
}

std::optional<FileOffset> ResolveEndOffset(const SourceOffsetComponent& offset,
                                           XMLSourceStore* sourceStore) {
  if (sourceStore != nullptr && offset.anchorSpan.has_value() &&
      sourceStore->sourceVersion() != offset.anchorSourceVersion) {
    std::optional<std::size_t> resolved = sourceStore->resolveAnchor(offset.anchorSpan->end);
    if (!resolved.has_value()) {
      return std::nullopt;
    }

    return FileOffset::Offset(*resolved);
  }

  return AddLineInfo(offset.endOffset, sourceStore);
}

}  // namespace

namespace internal {

/// Actual source-span resolutions performed by this parent's projection bookkeeping.
std::uint64_t ProjectedTextSpanResolutionCountForTesting(const XMLNode& parent) {
  const auto* records = parent.entityHandle().try_get<ProjectedTextRecordsComponent>();
  return records ? records->spanResolutions : 0;
}

}  // namespace internal

XMLNode::XMLNode(EntityHandle handle) : handle_(handle) {}

XMLNode XMLNode::CreateDocumentNode(XMLDocument& document) {
  const Entity entity = CreateEntity(document.registry(), Type::Document);
  return XMLNode(EntityHandle(document.registry(), entity));
}

namespace {

/**
 * Returns true if \p entity holds XML node data, i.e. it is part of the authored XML document.
 *
 * @param registry Registry holding the tree.
 * @param entity Entity to test, which may be \c entt::null.
 * @return Whether \p entity is an XML node.
 */
bool IsXmlNodeEntity(const Registry& registry, Entity entity) {
  return entity != entt::null && registry.all_of<TreeComponent, XMLNodeTypeComponent>(entity);
}

std::optional<ResolvedSourceSpan> ResolvedNodeSpan(EntityHandle node) {
  const auto* source = node.try_get<SourceOffsetComponent>();
  if (source == nullptr) {
    return std::nullopt;
  }
  XMLSourceStore* store = GetSourceStore(node);
  const auto start = ResolveStartOffset(*source, store);
  const auto end = ResolveEndOffset(*source, store);
  if (!start || !end || !start->offset || !end->offset || *start->offset >= *end->offset) {
    return std::nullopt;
  }
  return ResolvedSourceSpan{*start->offset, *end->offset};
}

bool ContainsSpan(const ResolvedSourceSpan& outer, const ResolvedSourceSpan& inner) {
  return outer.start <= inner.start && inner.end <= outer.end;
}

/// Source range of the nearest sibling after or before \p text that is not text, if it lies in
/// \p span, the range of \p text. Ranges of text nodes can overlap, so they do not count.
std::optional<ResolvedSourceSpan> SiblingInTextSpan(EntityHandle text,
                                                    const ResolvedSourceSpan& span, bool forward) {
  Registry& registry = *text.registry();
  const auto next = [&registry, forward](Entity entity) {
    const TreeComponent& tree = registry.get<TreeComponent>(entity);
    return forward ? tree.nextSibling() : tree.previousSibling();
  };
  for (Entity entity = next(text.entity()); entity != entt::null; entity = next(entity)) {
    if (!IsXmlNodeEntity(registry, entity)) {
      continue;
    }
    const EntityHandle sibling(registry, entity);
    const auto siblingSpan = ResolvedNodeSpan(sibling);
    if (!siblingSpan) {
      continue;
    }
    if (sibling.get<XMLNodeTypeComponent>().type() != XMLNode::Type::Data) {
      return ContainsSpan(span, *siblingSpan) ? siblingSpan : std::nullopt;
    }
    if (forward ? siblingSpan->start >= span.end : siblingSpan->end <= span.start) {
      break;
    }
  }
  return std::nullopt;
}

/// Characters inserted at an edge of a text node belong to it, so its anchors move outwards. Leave
/// a sibling that was inserted there out of \p range.
SourceRange TextRangeWithoutSiblings(EntityHandle text, const SourceRange& range) {
  if (!range.start.offset || !range.end.offset || *range.start.offset >= *range.end.offset) {
    return range;
  }
  const ResolvedSourceSpan span{*range.start.offset, *range.end.offset};
  const auto before = SiblingInTextSpan(text, span, false);
  const auto after = SiblingInTextSpan(text, span, true);
  // Siblings that were reordered only in the tree can be on the wrong side.
  if (before && after && before->end > after->start) {
    return range;
  }
  // Only a position that changes loses its line information.
  return SourceRange{before ? FileOffset::Offset(before->end) : range.start,
                     after ? FileOffset::Offset(after->start) : range.end};
}

/// Source ranges of the children of \p parent that are not text, in document order, without those
/// before \p start.
std::vector<ResolvedSourceSpan> NonTextChildSpans(EntityHandle parent, std::size_t start) {
  std::vector<ResolvedSourceSpan> result;
  Registry& registry = *parent.registry();
  for (Entity child = parent.get<TreeComponent>().lastChild(); child != entt::null;
       child = registry.get<TreeComponent>(child).previousSibling()) {
    if (!IsXmlNodeEntity(registry, child)) {
      continue;
    }
    const EntityHandle handle(registry, child);
    if (handle.get<XMLNodeTypeComponent>().type() == XMLNode::Type::Data) {
      continue;
    }
    if (const auto span = ResolvedNodeSpan(handle)) {
      if (span->start < start) {
        break;
      }
      result.push_back(*span);
    }
  }
  std::ranges::reverse(result);
  return result;
}

/// Like \ref TextRangeWithoutSiblings, for text whose range only its parent has.
ResolvedSourceSpan TextSpanWithoutChildren(ResolvedSourceSpan text,
                                           std::span<const ResolvedSourceSpan> children) {
  auto child = std::lower_bound(
      children.begin(), children.end(), text.start,
      [](const ResolvedSourceSpan& span, std::size_t start) { return span.start < start; });
  for (; child != children.end() && ContainsSpan(text, *child); ++child) {
    if (child->start != text.start) {
      text.end = child->start;
      break;
    }
    text.start = child->end;
  }
  return text;
}

/// \ref TextSpanWithoutChildren for one text of \p parent. Both ends of \p text must have an
/// offset.
SourceRange TextRangeWithoutChildren(EntityHandle parent, const SourceRange& text) {
  const ResolvedSourceSpan span{*text.start.offset, *text.end.offset};
  const ResolvedSourceSpan result =
      TextSpanWithoutChildren(span, NonTextChildSpans(parent, span.start));
  return SourceRange{FileOffset::Offset(result.start), FileOffset::Offset(result.end)};
}

void PruneProjectedTextRecords(ProjectedTextRecordsComponent& component, XMLSourceStore* store) {
  const std::uint64_t version = store ? store->sourceVersion() : 0;
  if (component.indexedStore == store && component.indexedVersion == version) {
    return;
  }
  std::erase_if(component.records, [store, &component](auto& record) {
    if (record.store.get() != store) {
      return true;
    }
    ++component.spanResolutions;
    const auto span = store->resolveSpan(record.span);
    if (!span.has_value() || span->start >= span->end) {
      return true;
    }
    record.range = *span;
    return false;
  });
  donner::CompactSort(
      component.records.begin(), component.records.end(),
      [](const auto& left, const auto& right) { return left.range.start < right.range.start; });
  UpdateProjectionPrefix(component, 0);
  component.indexedStore = store;
  component.indexedVersion = version;
}

void EraseOverlappingProjections(ProjectedTextRecordsComponent& component,
                                 const ResolvedSourceSpan& span) {
  const auto first = std::lower_bound(
      component.records.begin(), component.records.end(), span.start,
      [](const auto& record, std::size_t start) { return record.prefixEnd <= start; });
  const auto last = std::lower_bound(
      first, component.records.end(), span.end,
      [](const auto& record, std::size_t end) { return record.range.start < end; });
  const std::size_t index = std::distance(component.records.begin(), first);
  const auto retainedEnd = std::remove_if(first, last, [&](const auto& record) {
    return record.range.start < span.end && span.start < record.range.end;
  });
  if (retainedEnd != last) {
    component.records.erase(retainedEnd, last);
    UpdateProjectionPrefix(component, index);
  }
}

/// A retained incarnation supersedes any older projected text overlapping its source span.
void ClearOverlappingTextProjection(EntityHandle child, Entity parent) {
  if (parent == entt::null || !child.registry()->valid(parent) ||
      !child.all_of<XMLNodeTypeComponent>()) {
    return;
  }
  const XMLNode::Type type = child.get<XMLNodeTypeComponent>().type();
  if (type != XMLNode::Type::Data && type != XMLNode::Type::CData) {
    return;
  }
  auto* records = child.registry()->try_get<ProjectedTextRecordsComponent>(parent);
  if (records == nullptr) {
    return;
  }
  XMLSourceStore* store = GetSourceStore(child);
  PruneProjectedTextRecords(*records, store);
  if (const auto span = ResolvedNodeSpan(child); span.has_value()) {
    EraseOverlappingProjections(*records, *span);
  }
}

std::shared_ptr<ProjectionRecordBudget> GetProjectionRecordBudget(Registry& registry) {
  using Budget = std::shared_ptr<ProjectionRecordBudget>;
  if (!registry.ctx().contains<Budget>()) {
    registry.ctx().emplace<Budget>(std::make_shared<ProjectionRecordBudget>());
  }
  return registry.ctx().get<Budget>();
}

void CaptureProjectedText(EntityHandle child, EntityHandle parent) {
  auto& context = child.registry()->ctx().get<XMLDocumentContext>();
  const auto store = context.sourceStoreHolder->store;
  auto* source = child.try_get<SourceOffsetComponent>();
  if (!store || !source || !source->anchorSpan) {
    return;
  }
  auto& records = parent.get_or_emplace<ProjectedTextRecordsComponent>();
  ++records.spanResolutions;
  const auto span = store->resolveSpan(*source->anchorSpan);
  if (!span || span->start >= span->end) {
    return;
  }
  PruneProjectedTextRecords(records, store.get());
  const auto budget = GetProjectionRecordBudget(*child.registry());
  if (budget->liveRecords >= context.maximumSourceEditTreeNodes) {
    return;
  }
  const RcString& value = child.get<components::XMLValueComponent>().value;
  const std::size_t maximumBytes = store->resourceLimits().maximumSourceSize;
  if (budget->liveBytes > maximumBytes || value.size() > maximumBytes - budget->liveBytes) {
    return;
  }
  // The record takes ownership before clearing the child's source metadata.
  const SourceAnchorSpan anchors = *std::exchange(source->anchorSpan, std::nullopt);
  const auto type = child.get<XMLNodeTypeComponent>().type();
  const auto valueAnchors =
      type == XMLNode::Type::CData ? std::exchange(source->valueSpan, std::nullopt) : std::nullopt;
  const auto position = std::lower_bound(
      records.records.begin(), records.records.end(), span->start,
      [](const auto& record, std::size_t start) { return record.range.start < start; });
  const std::size_t index = std::distance(records.records.begin(), position);
  records.records.emplace(position, store, budget, anchors, valueAnchors, *span, child.entity(),
                          type, value);
  UpdateProjectionPrefix(records, index);
}

}  // namespace

XMLNode XMLNode::CreateElementNode(XMLDocument& document, const XMLQualifiedNameRef& tagName) {
  const Entity entity = CreateEntity(document.registry(), Type::Element, tagName);
  return XMLNode(EntityHandle(document.registry(), entity));
}

XMLNode XMLNode::CreateElementNodeOn(XMLDocument& document, EntityHandle handle,
                                     const XMLQualifiedNameRef& tagName) {
  UTILS_RELEASE_ASSERT_MSG(handle.registry() == &document.registry(),
                           "Cannot create XMLNode on an entity from another document");
  UTILS_RELEASE_ASSERT_MSG(handle.valid(), "Cannot create XMLNode on an entity that was freed");

  if (handle.all_of<TreeComponent>()) {
    UTILS_RELEASE_ASSERT(handle.get<TreeComponent>().tagName() == tagName);
  } else {
    handle.emplace<TreeComponent>(tagName);
  }

  if (handle.all_of<XMLNodeTypeComponent>()) {
    UTILS_RELEASE_ASSERT(handle.get<XMLNodeTypeComponent>().type() == Type::Element);
  } else {
    handle.emplace<XMLNodeTypeComponent>(Type::Element);
  }

  return XMLNode(handle);
}

XMLNode XMLNode::CreateDataNode(XMLDocument& document, const RcStringOrRef& value) {
  const Entity entity = CreateEntity(document.registry(), Type::Data);
  auto& xmlValue = document.registry().emplace<components::XMLValueComponent>(entity);
  xmlValue.value = RcString(value);
  return XMLNode(EntityHandle(document.registry(), entity));
}

XMLNode XMLNode::CreateCDataNode(XMLDocument& document, const RcStringOrRef& value) {
  const Entity entity = CreateEntity(document.registry(), Type::CData);
  auto& xmlValue = document.registry().emplace<components::XMLValueComponent>(entity);
  xmlValue.value = RcString(value);
  return XMLNode(EntityHandle(document.registry(), entity));
}

XMLNode XMLNode::CreateCommentNode(XMLDocument& document, const RcStringOrRef& value) {
  const Entity entity = CreateEntity(document.registry(), Type::Comment);
  auto& xmlValue = document.registry().emplace<components::XMLValueComponent>(entity);
  xmlValue.value = RcString(value);
  return XMLNode(EntityHandle(document.registry(), entity));
}

XMLNode XMLNode::CreateDocTypeNode(XMLDocument& document, const RcStringOrRef& value) {
  const Entity entity = CreateEntity(document.registry(), Type::DocType);
  auto& xmlValue = document.registry().emplace<components::XMLValueComponent>(entity);
  xmlValue.value = RcString(value);
  return XMLNode(EntityHandle(document.registry(), entity));
}

XMLNode XMLNode::CreateProcessingInstructionNode(XMLDocument& document, const RcStringOrRef& target,
                                                 const RcStringOrRef& value) {
  const Entity entity = CreateEntity(document.registry(), Type::ProcessingInstruction, target);
  auto& xmlValue = document.registry().emplace<components::XMLValueComponent>(entity);
  xmlValue.value = RcString(value);
  return XMLNode(EntityHandle(document.registry(), entity));
}

XMLNode XMLNode::CreateXMLDeclarationNode(XMLDocument& document) {
  const Entity entity = CreateEntity(document.registry(), Type::XMLDeclaration);
  return XMLNode(EntityHandle(document.registry(), entity));
}

std::optional<XMLNode> XMLNode::TryCast(EntityHandle handle) {
  if (handle.all_of<TreeComponent, XMLNodeTypeComponent>()) {
    return std::make_optional(XMLNode(handle));
  } else {
    return std::nullopt;
  }
}

XMLNode::XMLNode(const XMLNode& other) = default;
XMLNode::XMLNode(XMLNode&& other) noexcept {
  *this = std::move(other);
}

XMLNode& XMLNode::operator=(const XMLNode& other) = default;
XMLNode& XMLNode::operator=(XMLNode&& other) noexcept {
  handle_ = other.handle_;
  other.handle_ = EntityHandle();
  return *this;
}

EntityHandle XMLNode::liveHandle() const {
  UTILS_RELEASE_ASSERT_MSG(handle_.valid(),
                           "XMLNode used after its node was freed. An XMLNode does not keep its "
                           "node alive; hold a handle of the document model that owns the node");
  return handle_;
}

XMLNode::Type XMLNode::type() const {
  return liveHandle().get<XMLNodeTypeComponent>().type();
}

const XMLQualifiedName& XMLNode::tagName() const {
  return liveHandle().get<TreeComponent>().tagName();
}

std::optional<RcString> XMLNode::value() const {
  if (const auto* xmlValue = liveHandle().try_get<components::XMLValueComponent>()) {
    return xmlValue->value;
  } else {
    return std::nullopt;
  }
}

void XMLNode::setValue(const RcStringOrRef& value) {
  const EntityHandle handle = liveHandle();
  ClearTextProjectionProvenance(handle);
  handle.registry()->ctx().get<donner::components::TreeMutationContext>().setValue(handle, value);
}

bool XMLNode::hasAttribute(const XMLQualifiedNameRef& name) const {
  const auto* attributes = liveHandle().try_get<AttributesComponent>();
  return attributes != nullptr && attributes->hasAttribute(name);
}

std::optional<RcString> XMLNode::getAttribute(const XMLQualifiedNameRef& name) const {
  const auto* attributes = liveHandle().try_get<AttributesComponent>();
  return attributes != nullptr ? attributes->getAttribute(name) : std::nullopt;
}

std::optional<SourceRange> XMLNode::getNodeLocation() const {
  const EntityHandle handle = liveHandle();
  if (const auto* offset = handle.try_get<SourceOffsetComponent>()) {
    std::optional<FileOffset> start = ResolveStartOffset(*offset, GetSourceStore(handle));
    std::optional<FileOffset> end = ResolveEndOffset(*offset, GetSourceStore(handle));
    if (start.has_value() && end.has_value()) {
      const SourceRange range{*start, *end};
      return type() == Type::Data ? TextRangeWithoutSiblings(handle, range) : range;
    }
  }

  return std::nullopt;
}

std::optional<SourceRange> XMLNode::getOpeningTagLocation() const {
  const EntityHandle handle = liveHandle();
  if (const auto* offset = handle.try_get<SourceOffsetComponent>()) {
    return ResolveAuxiliarySourceRange(handle, offset->openingTagSpan);
  }

  return std::nullopt;
}

std::optional<SourceRange> XMLNode::getClosingTagLocation() const {
  const EntityHandle handle = liveHandle();
  if (const auto* offset = handle.try_get<SourceOffsetComponent>()) {
    return ResolveAuxiliarySourceRange(handle, offset->closingTagSpan);
  }

  return std::nullopt;
}

std::optional<SourceRange> XMLNode::getValueLocation() const {
  const EntityHandle handle = liveHandle();
  if (const auto* offset = handle.try_get<SourceOffsetComponent>()) {
    const std::optional<SourceRange> range = ResolveAuxiliarySourceRange(handle, offset->valueSpan);
    if (!range) {
      return std::nullopt;
    }
    if (type() == Type::Data) {
      return TextRangeWithoutSiblings(handle, *range);
    }
    if (type() == Type::Element) {
      return TextRangeWithoutChildren(handle, *range);
    }
    return range;
  }

  return std::nullopt;
}

std::optional<SourceRange> XMLNode::getAttributeLocation(std::string_view xmlInput,
                                                         const XMLQualifiedNameRef& name) const {
  const EntityHandle handle = liveHandle();
  if (std::optional<XMLAttributeSourceLocation> sourceLocation = getAttributeSourceLocation(name)) {
    return sourceLocation->fullRange;
  }

  if (const auto* offset = handle.try_get<SourceOffsetComponent>()) {
    std::optional<FileOffset> start = ResolveStartOffset(*offset, GetSourceStore(handle));
    if (start.has_value()) {
      if (auto maybeLocation = XMLParser::GetAttributeLocation(xmlInput, start.value(), name)) {
        return maybeLocation;
      }
    }
  }

  return std::nullopt;
}

std::optional<XMLAttributeSourceLocation> XMLNode::getAttributeSourceLocation(
    const XMLQualifiedNameRef& name) const {
  const EntityHandle handle = liveHandle();
  const auto* attributes = handle.try_get<AttributesComponent>();
  if (attributes == nullptr) {
    return std::nullopt;
  }

  std::optional<AttributesComponent::AttributeSourceAnchors> anchors =
      attributes->getAttributeSourceAnchors(name);
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (!anchors.has_value() || !anchors->isValid() || sourceStore == nullptr) {
    return std::nullopt;
  }

  std::optional<SourceRange> fullRange = ResolveSourceRange(*sourceStore, FullSpan(*anchors));
  std::optional<SourceRange> valueRange = ResolveSourceRange(*sourceStore, ValueSpan(*anchors));
  if (!fullRange.has_value() || !valueRange.has_value()) {
    return std::nullopt;
  }

  return XMLAttributeSourceLocation{
      .fullRange = *fullRange,
      .valueRange = *valueRange,
      .quote = anchors->quote,
  };
}

namespace {

constexpr std::array<std::pair<std::string_view, char32_t>, 5> kXmlCharacterReferences{{
    {"&amp;", U'&'},
    {"&apos;", U'\''},
    {"&quot;", U'"'},
    {"&lt;", U'<'},
    {"&gt;", U'>'},
}};

std::optional<char32_t> DecodeSourceCharacterReference(std::string_view text) {
  const auto builtin =
      std::ranges::find(kXmlCharacterReferences, text, [](const auto& ref) { return ref.first; });
  if (builtin != kXmlCharacterReferences.end()) {
    return builtin->second;
  }
  if (!text.starts_with("&#")) {
    return std::nullopt;
  }
  text.remove_prefix(2);
  text.remove_suffix(1);
  const bool hex = text.starts_with('x');
  if (hex) {
    text.remove_prefix(1);
  }
  std::uint32_t value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value, hex ? 16 : 10);
  if (result.ec != std::errc() || result.ptr != text.data() + text.size() ||
      !Utf8::IsValidCodepoint(value)) {
    return std::nullopt;
  }
  return static_cast<char32_t>(value);
}

struct DecodedSourceUnit {
  std::size_t rawBytes;
  std::size_t decodedBytes;
};

std::optional<DecodedSourceUnit> MatchDecodedSourceUnit(std::string_view raw,
                                                        std::string_view decoded) {
  if (raw.front() != '&') {
    return !decoded.empty() && raw.front() == decoded.front()
               ? std::optional(DecodedSourceUnit{1, 1})
               : std::nullopt;
  }
  const auto semicolon = raw.find(';');
  if (semicolon == std::string_view::npos) {
    return std::nullopt;
  }
  const auto codepoint = DecodeSourceCharacterReference(raw.substr(0, semicolon + 1));
  if (!codepoint) {
    return std::nullopt;
  }
  char utf8[4];
  const auto* end = Utf8::Append(*codepoint, utf8);
  const std::string_view translated(utf8, static_cast<std::size_t>(end - utf8));
  return decoded.starts_with(translated)
             ? std::optional(DecodedSourceUnit{semicolon + 1, translated.size()})
             : std::nullopt;
}

std::optional<SourceRange> ProjectDecodedXmlRange(std::string_view raw, std::string_view decoded,
                                                  std::size_t start, std::size_t end,
                                                  std::size_t rawStart) {
  const auto makeRange = [&](std::size_t first, std::size_t last) {
    return SourceRange{FileOffset::Offset(rawStart + first), FileOffset::Offset(rawStart + last)};
  };
  if (raw == decoded) {
    return makeRange(start, end);
  }
  std::optional<std::size_t> mappedStart, mappedEnd;
  std::size_t rawOffset = 0;
  std::size_t decodedOffset = 0;
  for (;;) {
    if (decodedOffset == start) {
      mappedStart = rawOffset;
    }
    if (decodedOffset == end) {
      mappedEnd = rawOffset;
    }
    if (rawOffset == raw.size()) {
      break;
    }
    const auto unit = MatchDecodedSourceUnit(raw.substr(rawOffset), decoded.substr(decodedOffset));
    if (!unit) {
      return std::nullopt;
    }
    rawOffset += unit->rawBytes;
    decodedOffset += unit->decodedBytes;
  }
  if (decodedOffset != decoded.size() || !mappedStart || !mappedEnd) {
    return std::nullopt;
  }
  return makeRange(*mappedStart, *mappedEnd);
}

std::optional<SourceRange> MapDecodedRange(std::string_view source, const SourceRange& authored,
                                           std::string_view decoded,
                                           const SourceRange& decodedRange) {
  const auto start = decodedRange.start.offset;
  const auto end = decodedRange.end.offset;
  if (!start || !end || *start > *end || *end > decoded.size() || !authored.start.offset ||
      !authored.end.offset) {
    return std::nullopt;
  }
  const std::size_t rawStart = *authored.start.offset;
  const std::size_t rawEnd = *authored.end.offset;
  if (rawStart > rawEnd || rawEnd > source.size()) {
    return std::nullopt;
  }
  return ProjectDecodedXmlRange(source.substr(rawStart, rawEnd - rawStart), decoded, *start, *end,
                                rawStart);
}

std::optional<SourceRange> ProjectedRecordValueRange(std::string_view source,
                                                     const XMLSourceStore& store,
                                                     const ProjectedTextRecord& record) {
  if (record.store.get() != &store) {
    return std::nullopt;
  }
  if (record.type == XMLNode::Type::CData && !record.valueSpan) {
    return std::nullopt;
  }
  const auto span = store.resolveSpan(record.valueSpan.value_or(record.span));
  if (!span || span->start > span->end || span->end > source.size()) {
    return std::nullopt;
  }
  return SourceRange{FileOffset::Offset(span->start), FileOffset::Offset(span->end)};
}

std::optional<SourceRange> MapProjectedRecords(EntityHandle parent, const XMLSourceStore& store,
                                               std::string_view decoded, std::size_t start,
                                               std::size_t end) {
  const auto& records = parent.get<ProjectedTextRecordsComponent>();
  const std::string_view source = store.source();
  std::size_t position = 0;
  std::optional<SourceRange> result;
  for (const auto& record : records.records) {
    const std::string_view value(record.value);
    if (!decoded.substr(position).starts_with(value)) {
      return std::nullopt;
    }
    if (start >= position && end - position <= value.size()) {
      auto authored = ProjectedRecordValueRange(source, store, record);
      if (!authored) {
        return std::nullopt;
      }
      if (record.type == XMLNode::Type::Data) {
        authored = TextRangeWithoutChildren(parent, *authored);
      }
      result = MapDecodedRange(
          source, *authored, value,
          {FileOffset::Offset(start - position), FileOffset::Offset(end - position)});
    }
    position += value.size();
  }
  return position == decoded.size() ? result : std::nullopt;
}

}  // namespace

std::optional<SourceRange> XMLNode::mapDecodedAttributeRange(
    const XMLQualifiedNameRef& name, const SourceRange& decodedRange) const {
  const auto decoded = getAttribute(name);
  const auto location = getAttributeSourceLocation(name);
  const auto* store = GetSourceStore(liveHandle());
  return decoded && location && store
             ? MapDecodedRange(store->source(), location->valueRange, *decoded, decodedRange)
             : std::nullopt;
}

std::optional<SourceRange> XMLNode::mapDecodedTextRange(const SourceRange& decodedRange) const {
  const auto* store = GetSourceStore(liveHandle());
  if (!store || (type() != Type::Data && type() != Type::CData)) {
    return std::nullopt;
  }
  auto location = getValueLocation();
  if (!location && type() == Type::Data) {
    location = getNodeLocation();
  }
  const auto decoded = value();
  return decoded && location ? MapDecodedRange(store->source(), *location, *decoded, decodedRange)
                             : std::nullopt;
}

std::optional<SourceRange> XMLNode::mapProjectedTextRange(std::string_view decodedText,
                                                          const SourceRange& decodedRange) const {
  const EntityHandle handle = liveHandle();
  const auto* store = GetSourceStore(handle);
  const auto start = decodedRange.start.offset;
  const auto end = decodedRange.end.offset;
  if (!store || !start || !end || *start >= *end || *end > decodedText.size()) {
    return std::nullopt;
  }
  const auto valueRange = getValueLocation();
  if (const auto decoded = value();
      valueRange && decoded && std::string_view(*decoded) == decodedText) {
    return MapDecodedRange(store->source(), *valueRange, decodedText, decodedRange);
  }
  return handle.all_of<ProjectedTextRecordsComponent>()
             ? MapProjectedRecords(handle, *store, decodedText, *start, *end)
             : std::nullopt;
}

void XMLDecodedTextSourceMap::addChunk(std::string_view source,
                                       const std::optional<SourceRange>& authored,
                                       std::string_view decoded, std::size_t start) {
  if (decoded.empty()) {
    return;
  }
  auto& chunk = chunks_.emplace_back(Chunk{start, start + decoded.size(), {}});
  if (!authored || !authored->start.offset || !authored->end.offset) {
    return;
  }
  const auto sourceStart = *authored->start.offset;
  const auto sourceEnd = *authored->end.offset;
  if (sourceStart > sourceEnd || sourceEnd > source.size()) {
    return;
  }
  const auto raw = source.substr(sourceStart, sourceEnd - sourceStart);
  if (raw == decoded) {
    chunk.runs.push_back({start, start + decoded.size(), sourceStart, sourceEnd});
    return;
  }

  addDecodedRuns(chunk, raw, decoded, sourceStart);
}

void XMLDecodedTextSourceMap::addDecodedRuns(Chunk& chunk, std::string_view raw,
                                             std::string_view decoded, std::size_t sourceStart) {
  const auto start = chunk.decodedStart;
  std::size_t rawPos = 0;
  std::size_t decodedPos = 0;
  while (rawPos < raw.size()) {
    const auto remainder = raw.substr(rawPos);
    const auto nextEntity = remainder.find('&');
    const auto literal = remainder.substr(0, nextEntity);
    const auto decodedRemainder = decoded.substr(decodedPos);
    if (!decodedRemainder.starts_with(literal)) {
      break;
    }
    const auto unit = literal.empty()
                          ? MatchDecodedSourceUnit(remainder, decodedRemainder)
                          : std::optional(DecodedSourceUnit{literal.size(), literal.size()});
    if (!unit) {
      break;
    }
    chunk.runs.push_back({start + decodedPos, start + decodedPos + unit->decodedBytes,
                          sourceStart + rawPos, sourceStart + rawPos + unit->rawBytes});
    rawPos += unit->rawBytes;
    decodedPos += unit->decodedBytes;
  }
  if (rawPos != raw.size() || decodedPos != decoded.size()) {
    chunk.runs.clear();
  }
}

std::optional<FileOffset> XMLDecodedTextSourceMap::mapBoundary(const Chunk& chunk,
                                                               std::size_t offset) {
  const auto run = std::ranges::lower_bound(chunk.runs, offset, {}, &Run::decodedEnd);
  if (run == chunk.runs.end()) {
    return std::nullopt;
  }
  if (offset == run->decodedEnd) {
    return FileOffset::Offset(run->sourceEnd);
  }
  const auto relative = offset - run->decodedStart;
  if (relative == 0 || run->sourceEnd - run->sourceStart == run->decodedEnd - run->decodedStart) {
    return FileOffset::Offset(run->sourceStart + relative);
  }
  return std::nullopt;
}

std::optional<SourceRange> XMLDecodedTextSourceMap::mapInsertion(std::size_t offset) const {
  const auto chunk = std::ranges::lower_bound(chunks_, offset, {}, &Chunk::decodedEnd);
  if (chunk == chunks_.end() || offset < chunk->decodedStart) {
    return std::nullopt;
  }
  const auto point = mapBoundary(*chunk, offset);
  if (!point) {
    return std::nullopt;
  }
  const auto next = std::next(chunk);
  if (next != chunks_.end() && next->decodedStart == offset &&
      mapBoundary(*next, offset) != point) {
    return std::nullopt;
  }
  return SourceRange{*point, *point};
}

std::size_t XMLDecodedTextSourceMap::retainedCapacityBytes() const {
  std::size_t bytes = chunks_.capacity() * sizeof(Chunk);
  for (const Chunk& chunk : chunks_) {
    if (chunk.runs.capacity() > (std::numeric_limits<std::size_t>::max() - bytes) / sizeof(Run)) {
      return std::numeric_limits<std::size_t>::max();
    }
    bytes += chunk.runs.capacity() * sizeof(Run);
  }
  return bytes;
}

std::optional<SourceRange> XMLDecodedTextSourceMap::mapRange(const SourceRange& range) const {
  const auto start = range.start.offset;
  const auto end = range.end.offset;
  if (!start || !end || *end < *start) {
    return std::nullopt;
  }
  if (*start == *end) {
    return mapInsertion(*start);
  }
  const auto chunk = std::ranges::upper_bound(chunks_, *start, {}, &Chunk::decodedEnd);
  if (chunk == chunks_.end() || *start < chunk->decodedStart || *end > chunk->decodedEnd) {
    return std::nullopt;
  }
  const auto first = mapBoundary(*chunk, *start);
  const auto last = mapBoundary(*chunk, *end);
  return first && last ? std::optional(SourceRange{*first, *last}) : std::nullopt;
}

std::optional<std::size_t> XMLNode::decodedAttributeSourceWork(
    const XMLQualifiedNameRef& name) const {
  const auto authored = getAttributeSourceLocation(name);
  const auto decoded = getAttribute(name);
  if (!authored || !decoded) {
    return std::nullopt;
  }
  const auto start = authored->valueRange.start.offset;
  const auto end = authored->valueRange.end.offset;
  if (!start || !end || *end < *start) {
    return std::nullopt;
  }
  const auto bytes = *end - *start;
  return decoded->size() <= std::numeric_limits<std::size_t>::max() - bytes
             ? std::optional(bytes + decoded->size())
             : std::nullopt;
}

std::optional<XMLDecodedTextSourceMap> XMLNode::decodedAttributeSourceMap(
    const XMLQualifiedNameRef& name) const {
  const auto* store = GetSourceStore(liveHandle());
  const auto decoded = getAttribute(name);
  const auto authored = getAttributeSourceLocation(name);
  if (!store || !decoded || !authored) {
    return std::nullopt;
  }
  XMLDecodedTextSourceMap mapping;
  mapping.addChunk(store->source(), authored->valueRange, *decoded, 0);
  return mapping;
}

std::optional<XMLDecodedTextSourceMap> XMLNode::decodedTextSourceMap(
    std::string_view decodedText) const {
  const auto* store = GetSourceStore(liveHandle());
  if (!store) {
    return std::nullopt;
  }
  if (firstChild()) {
    return attachedDecodedTextSourceMap(store->source(), decodedText);
  }

  const auto valueRange = getValueLocation();
  if (const auto decoded = value();
      valueRange && decoded && std::string_view(*decoded) == decodedText) {
    XMLDecodedTextSourceMap mapping;
    mapping.addChunk(store->source(), valueRange, decodedText, 0);
    return mapping;
  }
  return projectedDecodedTextSourceMap(*store, decodedText);
}

std::optional<XMLDecodedTextSourceMap> XMLNode::attachedDecodedTextSourceMap(
    std::string_view source, std::string_view decodedText) const {
  XMLDecodedTextSourceMap mapping;
  std::size_t offset = 0;
  for (auto child = firstChild(); child; child = child->nextSibling()) {
    if (child->type() != Type::Data && child->type() != Type::CData) {
      continue;
    }
    const auto decoded = child->value();
    if (!decoded) {
      continue;
    }
    if (!decodedText.substr(offset).starts_with(*decoded)) {
      return std::nullopt;
    }
    auto authored = child->getValueLocation();
    if (!authored && child->type() == Type::Data) {
      authored = child->getNodeLocation();
    }
    mapping.addChunk(source, authored, *decoded, offset);
    offset += decoded->size();
  }
  return offset == decodedText.size() ? std::optional(std::move(mapping)) : std::nullopt;
}

std::optional<XMLDecodedTextSourceMap> XMLNode::projectedDecodedTextSourceMap(
    const XMLSourceStore& store, std::string_view decodedText) const {
  XMLDecodedTextSourceMap mapping;
  const auto source = store.source();
  std::size_t offset = 0;
  const auto* records = liveHandle().try_get<ProjectedTextRecordsComponent>();
  if (!records) {
    return std::nullopt;
  }
  for (const auto& record : records->records) {
    const std::string_view decoded(record.value);
    if (!decodedText.substr(offset).starts_with(decoded)) {
      return std::nullopt;
    }
    mapping.addChunk(source, ProjectedRecordValueRange(source, store, record), decoded, offset);
    offset += decoded.size();
  }
  return offset == decodedText.size() ? std::optional(std::move(mapping)) : std::nullopt;
}

void XMLNode::setAttributeSourceLocation(const XMLQualifiedNameRef& name, SourceRange fullRange,
                                         SourceRange valueRange, char quote) {
  const EntityHandle handle = liveHandle();
  auto& attributes = handle.get_or_emplace<AttributesComponent>();

  // Every step below - the existence check, the read of the previous anchors, the write of the new
  // ones, and the clear on each failure path - concerns the same attribute. Resolve it once; the
  // attribute set is not modified in between, so the slot stays valid for the whole function.
  std::optional<AttributesComponent::AttributeSourceAnchors>* anchorSlot =
      attributes.attributeSourceAnchorsSlot(name);
  if (anchorSlot == nullptr) {
    return;
  }

  XMLSourceStore* sourceStore = GetSourceStore(handle);

  // Drop whatever anchors the attribute currently has, releasing them from the source store.
  const auto clearAnchors = [sourceStore, anchorSlot]() {
    if (sourceStore != nullptr && anchorSlot->has_value()) {
      InvalidateAttributeAnchors(*sourceStore, **anchorSlot);
    }
    anchorSlot->reset();
  };

  if (sourceStore == nullptr || !fullRange.start.offset.has_value() ||
      !fullRange.end.offset.has_value() || !valueRange.start.offset.has_value() ||
      !valueRange.end.offset.has_value()) {
    clearAnchors();
    return;
  }

  const std::size_t fullStart = *fullRange.start.offset;
  const std::size_t fullEnd = *fullRange.end.offset;
  const std::size_t valueStart = *valueRange.start.offset;
  const std::size_t valueEnd = *valueRange.end.offset;
  if (fullEnd < fullStart || valueEnd < valueStart || valueStart < fullStart ||
      valueEnd > fullEnd) {
    clearAnchors();
    return;
  }

  std::optional<SourceAnchorSpan> fullSpan = sourceStore->createSpan(
      fullStart, fullEnd, SourceAnchorBias::After, SourceAnchorBias::Before);
  if (!fullSpan.has_value()) {
    clearAnchors();
    return;
  }

  std::optional<SourceAnchorSpan> valueSpan = sourceStore->createSpan(
      valueStart, valueEnd, SourceAnchorBias::Before, SourceAnchorBias::After);
  if (!valueSpan.has_value()) {
    InvalidateAnchors(*sourceStore, *fullSpan);
    clearAnchors();
    return;
  }

  if (anchorSlot->has_value()) {
    InvalidateAttributeAnchors(*sourceStore, **anchorSlot);
  }

  *anchorSlot = AttributesComponent::AttributeSourceAnchors{
      .fullStartAnchorId = fullSpan->start.value,
      .fullEndAnchorId = fullSpan->end.value,
      .valueStartAnchorId = valueSpan->start.value,
      .valueEndAnchorId = valueSpan->end.value,
      .quote = (quote == '\'' || quote == '"') ? quote : '"',
  };
}

void XMLNode::clearAttributeSourceLocation(const XMLQualifiedNameRef& name) {
  const EntityHandle handle = liveHandle();
  auto* attributes = handle.try_get<AttributesComponent>();
  if (attributes == nullptr) {
    return;
  }

  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceStore != nullptr) {
    if (std::optional<AttributesComponent::AttributeSourceAnchors> anchors =
            attributes->getAttributeSourceAnchors(name)) {
      InvalidateAttributeAnchors(*sourceStore, *anchors);
    }
  }

  attributes->clearAttributeSourceAnchors(name);
}

SmallVector<XMLQualifiedNameRef, 10> XMLNode::attributes() const {
  const auto* attributes = liveHandle().try_get<AttributesComponent>();
  return attributes != nullptr ? attributes->attributes() : SmallVector<XMLQualifiedNameRef, 10>();
}

std::optional<RcString> XMLNode::getNamespaceUri(const RcString& prefix) const {
  const EntityHandle handle = liveHandle();
  return handle.registry()->ctx().get<XMLNamespaceContext>().getNamespaceUri(
      *handle.registry(), handle.entity(), prefix);
}

void XMLNode::setAttribute(const XMLQualifiedNameRef& name, std::string_view value) {
  const EntityHandle handle = liveHandle();
  return handle.get_or_emplace<AttributesComponent>().setAttribute(*handle.registry(), name,
                                                                   RcString(value));
}

void XMLNode::removeAttribute(const XMLQualifiedNameRef& name) {
  const EntityHandle handle = liveHandle();
  clearAttributeSourceLocation(name);
  handle.get_or_emplace<AttributesComponent>().removeAttribute(*handle.registry(), name);
}

namespace {

/**
 * Advance from \p entity along \p step until reaching an entity that is part of the authored XML
 * document, or running off the end of the tree.
 *
 * Tree storage is shared with the layers above XML, which attach entities that hold no XML node
 * data: elements created through the SVG DOM before they are projected, and the shadow-tree
 * entities rendering attaches under their host element. Every XML accessor on those is invalid, so
 * the tree accessors below step over them instead of handing them to callers.
 *
 * @param registry Registry holding the tree.
 * @param entity Entity to start from, which may be \c entt::null.
 * @param step Tree link to follow, e.g. \ref TreeComponent::nextSibling.
 * @return The first XML node at or beyond \p entity, or \c entt::null if there is none.
 */
Entity XmlNodeAtOrBeyond(const Registry& registry, Entity entity,
                         Entity (TreeComponent::*step)() const) {
  while (entity != entt::null) {
    const auto* tree = registry.try_get<TreeComponent>(entity);
    if (tree == nullptr) {
      return entt::null;
    }
    if (registry.all_of<XMLNodeTypeComponent>(entity)) {
      return entity;
    }
    entity = (tree->*step)();
  }
  return entt::null;
}

}  // namespace

std::optional<XMLNode> XMLNode::toOptionalNode(Entity entity) const {
  return entity != entt::null ? std::make_optional(XMLNode(toHandle(entity))) : std::nullopt;
}

std::optional<XMLNode> XMLNode::parentElement() const {
  const Entity parent = liveHandle().get<TreeComponent>().parent();
  return toOptionalNode(IsXmlNodeEntity(registry(), parent) ? parent : entt::null);
}

std::optional<XMLNode> XMLNode::firstChild() const {
  const Entity entity = liveHandle().get<TreeComponent>().firstChild();
  return toOptionalNode(XmlNodeAtOrBeyond(registry(), entity, &TreeComponent::nextSibling));
}

std::optional<XMLNode> XMLNode::lastChild() const {
  const Entity entity = liveHandle().get<TreeComponent>().lastChild();
  return toOptionalNode(XmlNodeAtOrBeyond(registry(), entity, &TreeComponent::previousSibling));
}

std::optional<XMLNode> XMLNode::previousSibling() const {
  const Entity entity = liveHandle().get<TreeComponent>().previousSibling();
  return toOptionalNode(XmlNodeAtOrBeyond(registry(), entity, &TreeComponent::previousSibling));
}

std::optional<XMLNode> XMLNode::nextSibling() const {
  const Entity entity = liveHandle().get<TreeComponent>().nextSibling();
  return toOptionalNode(XmlNodeAtOrBeyond(registry(), entity, &TreeComponent::nextSibling));
}

// `TreeMutationContext` is an invariant of any registry created through the document facades
// (XMLDocument's ctor installs the basic XML defaults; a document model built on top may override
// them). We can therefore call through the context unconditionally instead of
// gating on `find<TreeMutationContext>()` + falling back to a direct TreeComponent path.
void XMLNode::insertBeforeWithoutReport(const XMLNode& newNode,
                                        std::optional<XMLNode> referenceNode) {
  const EntityHandle handle = liveHandle();
  ClearTextProjectionProvenance(newNode.liveHandle());
  ClearOverlappingTextProjection(newNode.liveHandle(), handle.entity());
  auto& mutations = handle.registry()->ctx().get<donner::components::TreeMutationContext>();
  mutations.insertBefore(handle, newNode.liveHandle(),
                         referenceNode ? referenceNode->liveHandle() : EntityHandle());
}

void XMLNode::appendChildWithoutReport(const XMLNode& child) {
  const EntityHandle handle = liveHandle();
  ClearTextProjectionProvenance(child.liveHandle());
  ClearOverlappingTextProjection(child.liveHandle(), handle.entity());
  auto& mutations = handle.registry()->ctx().get<donner::components::TreeMutationContext>();
  mutations.appendChild(handle, child.liveHandle());
}

void XMLNode::replaceChildWithoutReport(const XMLNode& newChild, const XMLNode& oldChild) {
  const EntityHandle handle = liveHandle();
  ClearTextProjectionProvenance(newChild.liveHandle());
  ClearTextProjectionProvenance(oldChild.liveHandle());
  ClearOverlappingTextProjection(newChild.liveHandle(), handle.entity());
  ClearOverlappingTextProjection(oldChild.liveHandle(), handle.entity());
  auto& mutations = handle.registry()->ctx().get<donner::components::TreeMutationContext>();
  mutations.replaceChild(handle, newChild.liveHandle(), oldChild.liveHandle());
}

namespace {

/// Make an insertion of \p inserted, and report it through
/// \ref donner::components::TreeMutationContext::directChange. \p change checks that the nodes
/// still exist, because the callback can lock the document first.
void ReportInsertion(const XMLNode& inserted, const std::function<void()>& change) {
  const Registry* registry = inserted.entityHandle().registry();
  // An XMLNode that was moved from has no registry.
  const auto* mutations =
      registry ? &registry->ctx().get<donner::components::TreeMutationContext>() : nullptr;
  if (mutations && mutations->directChange) {
    mutations->directChange(change, XMLMutation{.kind = XMLMutation::Kind::NodeInserted,
                                                .node = inserted,
                                                .attributeName = XMLQualifiedName("")});
  } else {
    change();
  }
}

}  // namespace

void XMLNode::insertBefore(const XMLNode& newNode, std::optional<XMLNode> referenceNode) {
  ReportInsertion(newNode, [&] { insertBeforeWithoutReport(newNode, referenceNode); });
}

void XMLNode::appendChild(const XMLNode& child) {
  ReportInsertion(child, [&] { appendChildWithoutReport(child); });
}

void XMLNode::replaceChild(const XMLNode& newChild, const XMLNode& oldChild) {
  ReportInsertion(newChild, [&] { replaceChildWithoutReport(newChild, oldChild); });
}

void XMLNode::removeChild(const XMLNode& child) {
  const EntityHandle handle = liveHandle();
  ClearTextProjectionProvenance(child.liveHandle());
  ClearOverlappingTextProjection(child.liveHandle(), handle.entity());
  auto& mutations = handle.registry()->ctx().get<donner::components::TreeMutationContext>();
  mutations.removeChild(handle, child.liveHandle());
}

void XMLNode::remove() {
  const EntityHandle handle = liveHandle();
  ClearTextProjectionProvenance(handle);
  ClearOverlappingTextProjection(handle, handle.get<TreeComponent>().parent());
  auto& mutations = handle.registry()->ctx().get<donner::components::TreeMutationContext>();
  mutations.remove(handle);
}

void XMLNode::removeForProjection() {
  const EntityHandle handle = liveHandle();
  const bool isText = type() == Type::Data || type() == Type::CData;
  const auto parent = parentElement();
  ClearTextProjectionProvenance(handle);
  ClearOverlappingTextProjection(handle, handle.get<TreeComponent>().parent());
  if (isText && parent.has_value()) {
    CaptureProjectedText(handle, parent->liveHandle());
  }
  // The SVG mutation callback can collect this node synchronously. Do not access it afterward.
  clearSourceLocation();
  if (isText && parent.has_value()) {
    handle.emplace_or_replace<ProjectedTextParentComponent>(parent->liveHandle().entity());
  }
  auto& mutations = handle.registry()->ctx().get<donner::components::TreeMutationContext>();
  mutations.remove(handle);
}

std::vector<XMLNode::ProjectedTextChild> XMLNode::projectedTextChildren() const {
  const EntityHandle handle = liveHandle();
  std::vector<ProjectedTextChild> result;
  auto* records = handle.try_get<ProjectedTextRecordsComponent>();
  if (records == nullptr) {
    return result;
  }
  XMLSourceStore* store = GetSourceStore(handle);
  PruneProjectedTextRecords(*records, store);
  if (records->records.empty()) {
    return result;
  }
  result.reserve(records->records.size());
  const std::vector<ResolvedSourceSpan> children =
      NonTextChildSpans(handle, records->records.front().range.start);
  for (const auto& record : records->records) {
    const ResolvedSourceSpan range =
        record.type == Type::Data ? TextSpanWithoutChildren(record.range, children) : record.range;
    result.push_back(ProjectedTextChild{record.type, record.value, range.start, range.end});
  }
  return result;
}

std::vector<XMLNode> XMLNode::replaceDirectText(std::span<const DirectTextPiece> pieces) {
  std::vector<XMLNode> oldText;
  std::vector<XMLNode> elements;
  for (std::optional<XMLNode> child = firstChild(); child; child = child->nextSibling()) {
    if (child->type() == Type::Element) {
      elements.push_back(*child);
    } else if (child->type() == Type::Data || child->type() == Type::CData) {
      oldText.push_back(*child);
    }
  }
  for (XMLNode& text : oldText) {
    text.remove();
  }

  Registry& registry = *liveHandle().registry();
  if (registry.view<XMLNodeTypeComponent>().size() + pieces.size() >
      registry.ctx().get<XMLDocumentContext>().maximumSourceEditTreeNodes) {
    return {};
  }
  std::vector<XMLNode> newText;
  for (const DirectTextPiece& piece : pieces) {
    const XMLNode text(EntityHandle(registry, CreateEntity(registry, Type::Data)));
    text.liveHandle().emplace<components::XMLValueComponent>().value = piece.value;
    insertBeforeWithoutReport(text, piece.elementsBefore < elements.size()
                                        ? std::make_optional(elements[piece.elementsBefore])
                                        : std::nullopt);
    newText.push_back(text);
  }
  return newText;
}

std::optional<FileOffset> XMLNode::sourceStartOffset() const {
  const EntityHandle handle = liveHandle();
  if (const std::optional<SourceRange> location = getNodeLocation()) {
    return location->start;
  }
  if (const auto* offset = handle.try_get<SourceOffsetComponent>()) {
    return ResolveStartOffset(*offset, GetSourceStore(handle));
  } else {
    return std::nullopt;
  }
}

void XMLNode::setSourceStartOffset(FileOffset offset) {
  const EntityHandle handle = liveHandle();
  auto& sourceOffset = handle.get_or_emplace<SourceOffsetComponent>();
  MoveStoredOffsetsToCurrentSource(handle, sourceOffset);
  sourceOffset.startOffset = offset;
  UpdateSourceAnchorSpan(handle, sourceOffset);
  ClearOverlappingTextProjection(handle, handle.get<TreeComponent>().parent());
}

std::optional<FileOffset> XMLNode::sourceEndOffset() const {
  const EntityHandle handle = liveHandle();
  if (const std::optional<SourceRange> location = getNodeLocation()) {
    return location->end;
  }
  if (const auto* offset = handle.try_get<SourceOffsetComponent>()) {
    return ResolveEndOffset(*offset, GetSourceStore(handle));
  } else {
    return std::nullopt;
  }
}

void XMLNode::setSourceEndOffset(FileOffset offset) {
  const EntityHandle handle = liveHandle();
  auto& sourceOffset = handle.get_or_emplace<SourceOffsetComponent>();
  MoveStoredOffsetsToCurrentSource(handle, sourceOffset);
  sourceOffset.endOffset = offset;
  UpdateSourceAnchorSpan(handle, sourceOffset);
  ClearOverlappingTextProjection(handle, handle.get<TreeComponent>().parent());
}

void XMLNode::setOpeningTagLocation(SourceRange range) {
  const EntityHandle handle = liveHandle();
  auto& sourceOffset = handle.get_or_emplace<SourceOffsetComponent>();
  SetAuxiliarySourceAnchorSpan(handle, sourceOffset.openingTagSpan, range, SourceAnchorBias::After,
                               SourceAnchorBias::Before);
}

void XMLNode::clearOpeningTagLocation() {
  const EntityHandle handle = liveHandle();
  auto* sourceOffset = handle.try_get<SourceOffsetComponent>();
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceOffset != nullptr && sourceStore != nullptr) {
    InvalidateOptionalAnchors(*sourceStore, sourceOffset->openingTagSpan);
  } else if (sourceOffset != nullptr) {
    sourceOffset->openingTagSpan = std::nullopt;
  }
}

void XMLNode::setClosingTagLocation(SourceRange range) {
  const EntityHandle handle = liveHandle();
  auto& sourceOffset = handle.get_or_emplace<SourceOffsetComponent>();
  SetAuxiliarySourceAnchorSpan(handle, sourceOffset.closingTagSpan, range, SourceAnchorBias::After,
                               SourceAnchorBias::Before);
}

void XMLNode::clearClosingTagLocation() {
  const EntityHandle handle = liveHandle();
  auto* sourceOffset = handle.try_get<SourceOffsetComponent>();
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceOffset != nullptr && sourceStore != nullptr) {
    InvalidateOptionalAnchors(*sourceStore, sourceOffset->closingTagSpan);
  } else if (sourceOffset != nullptr) {
    sourceOffset->closingTagSpan = std::nullopt;
  }
}

void XMLNode::setValueLocation(SourceRange range) {
  const EntityHandle handle = liveHandle();
  auto& sourceOffset = handle.get_or_emplace<SourceOffsetComponent>();
  SetAuxiliarySourceAnchorSpan(handle, sourceOffset.valueSpan, range, SourceAnchorBias::Before,
                               SourceAnchorBias::After);
}

void XMLNode::clearValueLocation() {
  const EntityHandle handle = liveHandle();
  auto* sourceOffset = handle.try_get<SourceOffsetComponent>();
  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceOffset != nullptr && sourceStore != nullptr) {
    InvalidateOptionalAnchors(*sourceStore, sourceOffset->valueSpan);
  } else if (sourceOffset != nullptr) {
    sourceOffset->valueSpan = std::nullopt;
  }
}

void XMLNode::clearSourceLocation() {
  const EntityHandle handle = liveHandle();
  ClearTextProjectionProvenance(handle);
  handle.remove<ProjectedTextRecordsComponent>();
  if (auto* attributes = handle.try_get<AttributesComponent>()) {
    SmallVector<XMLQualifiedNameRef, 10> names = attributes->attributes();
    for (const XMLQualifiedNameRef& name : names) {
      clearAttributeSourceLocation(name);
    }
  }

  auto* sourceOffset = handle.try_get<SourceOffsetComponent>();
  if (sourceOffset == nullptr) {
    return;
  }

  XMLSourceStore* sourceStore = GetSourceStore(handle);
  if (sourceStore != nullptr) {
    InvalidateOptionalAnchors(*sourceStore, sourceOffset->anchorSpan);
    InvalidateOptionalAnchors(*sourceStore, sourceOffset->openingTagSpan);
    InvalidateOptionalAnchors(*sourceStore, sourceOffset->closingTagSpan);
    InvalidateOptionalAnchors(*sourceStore, sourceOffset->valueSpan);
  }

  handle.remove<SourceOffsetComponent>();
}

RcString XMLNode::serializeToString(int indentLevel, bool prettyPrint) const {
  std::string indent(prettyPrint ? static_cast<size_t>(indentLevel) * 2 : 0, ' ');
  std::string out;

  switch (type()) {
    case Type::Document: {
      // Serialize all children of the document node directly.
      for (std::optional<XMLNode> child = firstChild(); child.has_value();
           child = child->nextSibling()) {
        out.append(child->serializeToString(indentLevel, prettyPrint));
        if (prettyPrint) {
          out.push_back('\n');
        }
      }
      break;
    }

    case Type::Element: {
      const XMLQualifiedNameRef tag = tagName();
      out.append(indent);
      out.push_back('<');
      AppendQualifiedName(out, tag);

      // Emit attributes.
      for (const XMLQualifiedNameRef& attrName : attributes()) {
        std::optional<RcString> attrValue = getAttribute(attrName);
        if (!attrValue.has_value()) {
          continue;
        }
        std::optional<RcString> escaped = EscapeAttributeValue(*attrValue, '"');
        if (!escaped.has_value()) {
          // Cannot represent this value in well-formed XML; skip attribute.
          continue;
        }
        out.push_back(' ');
        AppendQualifiedName(out, attrName);
        out.append("=\"");
        out.append(*escaped);
        out.push_back('"');
      }

      const std::optional<XMLNode> firstChildNode = firstChild();
      if (!firstChildNode.has_value()) {
        // Self-closing empty element.
        out.append("/>");
      } else {
        out.push_back('>');

        // Decide whether to apply block indentation.  If all children are text/cdata we keep
        // everything inline; if any child is an Element we indent.
        const bool blockIndent = prettyPrint && HasElementChildren(*this);

        for (std::optional<XMLNode> child = firstChildNode; child.has_value();
             child = child->nextSibling()) {
          if (blockIndent) {
            out.push_back('\n');
            out.append(child->serializeToString(indentLevel + 1, prettyPrint));
          } else {
            out.append(child->serializeToString(0, prettyPrint));
          }
        }

        if (blockIndent) {
          out.push_back('\n');
          out.append(indent);
        }
        out.append("</");
        AppendQualifiedName(out, tag);
        out.push_back('>');
      }
      break;
    }

    case Type::Data: {
      const std::optional<RcString> val = value();
      if (val.has_value()) {
        out.append(indent);
        if (std::optional<RcString> escaped = donner::xml::EscapeTextContent(*val);
            escaped.has_value()) {
          out.append(*escaped);
        } else {
          // Best-effort serialization for values that are not representable in
          // well-formed XML character data.
          out.append(*val);
        }
      }
      break;
    }

    case Type::CData: {
      const std::optional<RcString> val = value();
      out.append(indent);
      out.append("<![CDATA[");
      if (val.has_value()) {
        out.append(*val);
      }
      out.append("]]>");
      break;
    }

    case Type::Comment: {
      const std::optional<RcString> val = value();
      out.append(indent);
      out.append("<!--");
      if (val.has_value()) {
        out.append(*val);
      }
      out.append("-->");
      break;
    }

    case Type::DocType: {
      const std::optional<RcString> val = value();
      out.append(indent);
      out.append("<!DOCTYPE ");
      if (val.has_value()) {
        out.append(*val);
      }
      out.push_back('>');
      break;
    }

    case Type::ProcessingInstruction: {
      const std::optional<RcString> val = value();
      out.append(indent);
      out.append("<?");
      AppendQualifiedName(out, tagName());
      if (val.has_value() && !val->empty()) {
        out.push_back(' ');
        out.append(*val);
      }
      out.append("?>");
      break;
    }

    case Type::XMLDeclaration: {
      out.append(indent);
      out.append("<?xml");
      for (const XMLQualifiedNameRef& attrName : attributes()) {
        std::optional<RcString> attrValue = getAttribute(attrName);
        if (!attrValue.has_value()) {
          continue;
        }
        std::optional<RcString> escaped = EscapeAttributeValue(*attrValue, '"');
        if (!escaped.has_value()) {
          continue;
        }
        out.push_back(' ');
        AppendQualifiedName(out, attrName);
        out.append("=\"");
        out.append(*escaped);
        out.push_back('"');
      }
      out.append("?>");
      break;
    }
  }

  return RcString(out);
}

Entity XMLNode::CreateEntity(Registry& registry, Type type, const XMLQualifiedNameRef& tagName) {
  Entity entity = registry.create();
  registry.emplace<TreeComponent>(entity, tagName);
  registry.emplace<XMLNodeTypeComponent>(entity, type);
  return EntityHandle(registry, entity);
}

}  // namespace donner::xml
