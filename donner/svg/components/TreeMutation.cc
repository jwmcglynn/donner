#include "donner/svg/components/TreeMutation.h"

#include <algorithm>
#include <optional>
#include <string_view>

#include "donner/base/Utils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/TreeMutationContext.h"
#include "donner/base/xml/components/XMLValueComponent.h"
#include "donner/svg/components/CurrentView.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/NodeLifetimeCollector.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/style/MatchedPropertiesCache.h"
#include "donner/svg/components/text/TextContentProjection.h"

namespace donner::svg::components {
namespace {

void CheckValid(EntityHandle handle, const char* name) {
  UTILS_RELEASE_ASSERT_MSG(handle, name);
  UTILS_RELEASE_ASSERT_MSG(handle.valid(), name);
  UTILS_RELEASE_ASSERT_MSG(handle.all_of<donner::components::TreeComponent>(), name);
}

void CheckSameRegistry(EntityHandle lhs, EntityHandle rhs) {
  UTILS_RELEASE_ASSERT_MSG(lhs.registry() == rhs.registry(),
                           "TreeMutation entities must belong to the same Registry");
}

Entity ParentOf(EntityHandle handle) {
  return handle.get<donner::components::TreeComponent>().parent();
}

bool IsAncestorOf(EntityHandle ancestor, EntityHandle node) {
  Registry& registry = *ancestor.registry();
  for (Entity cursor = ParentOf(node); cursor != entt::null;
       cursor = registry.get<donner::components::TreeComponent>(cursor).parent()) {
    if (cursor == ancestor.entity()) {
      return true;
    }
  }

  return false;
}

void CheckCanInsert(EntityHandle parent, EntityHandle newNode) {
  CheckValid(parent, "parent is invalid");
  CheckValid(newNode, "newNode is invalid");
  CheckSameRegistry(parent, newNode);
  UTILS_RELEASE_ASSERT_MSG(parent.entity() != newNode.entity(),
                           "Cannot insert an entity as a child of itself");
  UTILS_RELEASE_ASSERT_MSG(!IsAncestorOf(newNode, parent),
                           "Cannot insert an ancestor as a child of its descendant");
}

components::RenderTreeState& GetRenderTreeState(EntityHandle handle) {
  auto& registry = *handle.registry();
  if (!registry.ctx().contains<components::RenderTreeState>()) {
    registry.ctx().emplace<components::RenderTreeState>();
  }
  return registry.ctx().get<components::RenderTreeState>();
}

void MarkNeedsFullRebuild(EntityHandle handle) {
  MatchedPropertiesCache::discardComputedStyles(*handle.registry());
  handle.registry()->clear<components::ComputedAbsoluteTransformComponent>();
  auto& renderState = GetRenderTreeState(handle);
  renderState.needsFullRebuild = true;
  renderState.requestFullStyleRecompute();
}

void MarkDirty(EntityHandle handle, uint16_t flags) {
  if ((flags & (components::DirtyFlagsComponent::Transform |
                components::DirtyFlagsComponent::WorldTransform)) != 0) {
    handle.remove<components::ComputedAbsoluteTransformComponent>();
  }
  handle.get_or_emplace<components::DirtyFlagsComponent>().mark(flags);
}

void BumpMutationRevision(EntityHandle handle) {
  if (auto* context = handle.registry()->ctx().find<components::SVGDocumentContext>()) {
    context->bumpMutationRevision();
  }
}

std::optional<DocumentWriteAccess> AcquireWriteAccess(EntityHandle handle) {
  auto* context = handle.registry()->ctx().find<components::SVGDocumentContext>();
  if (context == nullptr) {
    return std::nullopt;
  }

  return context->writeAccess();
}

template <typename Func>
void ForSubtreeInclusive(EntityHandle root, const Func& func) {
  donner::components::ForAllChildrenRecursive(root, func);
}

void MarkDirtySubtree(EntityHandle root, uint16_t flags) {
  ForSubtreeInclusive(root, [flags](EntityHandle node) { MarkDirty(node, flags); });
}

DetachedNodeState* FindDetachedNodeState(Registry& registry) {
  auto* context = registry.ctx().find<components::SVGDocumentContext>();
  return context != nullptr ? &context->detachedNodeState() : nullptr;
}

/// Resolve the document's current view again if an element in \p root has its ID, after the subtree
/// was attached or detached.
void UpdateCurrentViewInSubtree(EntityHandle root) {
  Registry& registry = *root.registry();
  const auto* context = registry.ctx().find<const SVGDocumentContext>();
  if (context == nullptr || context->currentViewId.empty()) {
    return;
  }
  bool found = false;
  ForSubtreeInclusive(root, [&](EntityHandle node) {
    const auto* id = node.try_get<IdComponent>();
    found = found || (id != nullptr && id->id() == context->currentViewId);
  });
  if (found) {
    UpdateCurrentView(registry, context->currentViewId);
  }
}

void MarkAttachedSubtree(EntityHandle root) {
  DetachedNodeState* detachedNodeState = FindDetachedNodeState(*root.registry());
  ForSubtreeInclusive(root, [detachedNodeState](EntityHandle node) {
    auto& lifetime = node.get_or_emplace<components::NodeLifetimeComponent>();
    if (detachedNodeState != nullptr && !lifetime.isAttached()) {
      const Entity detachedRoot =
          lifetime.detachedRoot != entt::null ? lifetime.detachedRoot : node.entity();
      if (detachedRoot == node.entity()) {
        detachedNodeState->removeDetachedRoot(detachedRoot);
        node.remove<CreatedRootComponent>();
      }
    }
    lifetime.markAttached();
  });
  UpdateCurrentViewInSubtree(root);
}

void MarkDetachedSubtree(EntityHandle root, Entity detachedRoot) {
  DetachedNodeState* detachedNodeState = FindDetachedNodeState(*root.registry());
  ForSubtreeInclusive(root, [detachedNodeState, detachedRoot](EntityHandle node) {
    auto& lifetime = node.get_or_emplace<components::NodeLifetimeComponent>();
    if (detachedNodeState != nullptr && !lifetime.isAttached()) {
      const Entity oldDetachedRoot =
          lifetime.detachedRoot != entt::null ? lifetime.detachedRoot : node.entity();
      if (oldDetachedRoot != detachedRoot && oldDetachedRoot == node.entity()) {
        detachedNodeState->removeDetachedRoot(oldDetachedRoot);
        node.remove<CreatedRootComponent>();
      }
    }
    lifetime.markDetached(detachedRoot);
  });
  UpdateCurrentViewInSubtree(root);
}

void MarkDetachedSubtree(EntityHandle root) {
  MarkDetachedSubtree(root, root.entity());
  components::NodeLifetimeCollector::EnqueueDetachedRoot(*root.registry(), root.entity());
}

void AdoptParentLifetime(EntityHandle parent, EntityHandle child) {
  const auto* parentLifetime = parent.try_get<components::NodeLifetimeComponent>();
  if (parentLifetime == nullptr || parentLifetime->isAttached()) {
    MarkAttachedSubtree(child);
    return;
  }

  const Entity detachedRoot =
      parentLifetime->detachedRoot != entt::null ? parentLifetime->detachedRoot : parent.entity();
  MarkDetachedSubtree(child, detachedRoot);
}

void MarkOldParentDirty(EntityHandle node) {
  const Entity oldParent = ParentOf(node);
  if (oldParent == entt::null) {
    return;
  }

  EntityHandle oldParentHandle(*node.registry(), oldParent);
  MarkNeedsFullRebuild(oldParentHandle);
  MarkDirty(oldParentHandle, components::DirtyFlagsComponent::All);
}

std::optional<EntityHandle> TextValueParent(EntityHandle node) {
  const auto xmlNode = xml::XMLNode::TryCast(node);
  if (!xmlNode || (xmlNode->type() != xml::XMLNode::Type::Data &&
                   xmlNode->type() != xml::XMLNode::Type::CData)) {
    return std::nullopt;
  }
  const Entity parent = ParentOf(node);
  if (parent == entt::null || !node.registry()->all_of<ElementTypeComponent>(parent)) {
    return std::nullopt;
  }
  return EntityHandle(*node.registry(), parent);
}

bool HasNonWhitespaceValue(EntityHandle node) {
  const auto* value = node.try_get<donner::xml::components::XMLValueComponent>();
  return value &&
         std::string_view(value->value.data(), value->value.size()).find_first_not_of(" \t\r\n") !=
             std::string_view::npos;
}

/// Invalidate \p parent after \p removed leaves it. Only element children feed structural
/// selectors and the render tree; a removed text or CDATA node changes at most the parent's text
/// content, and a comment or other non-element node changes neither.
void MarkChildRemoved(EntityHandle parent, EntityHandle removed) {
  const auto xmlNode = xml::XMLNode::TryCast(removed);
  if (!xmlNode || xmlNode->type() == xml::XMLNode::Type::Element) {
    MarkNeedsFullRebuild(parent);
  } else if ((xmlNode->type() == xml::XMLNode::Type::Data ||
              xmlNode->type() == xml::XMLNode::Type::CData) &&
             HasNonWhitespaceValue(removed)) {
    TreeMutation::InvalidateTextContentStyles(parent);
  }
  MarkDirty(parent, components::DirtyFlagsComponent::All);
}

/// Invalidate \p parent and \p child after \p child was inserted, and update the lifetime state.
void UpdateAfterInsertion(EntityHandle parent, EntityHandle child) {
  MarkNeedsFullRebuild(parent);
  MarkDirty(parent, components::DirtyFlagsComponent::All);
  MarkDirtySubtree(child, components::DirtyFlagsComponent::All);
  AdoptParentLifetime(parent, child);
  BumpMutationRevision(parent);
}

void CheckReferenceChild(EntityHandle parent, EntityHandle referenceNode) {
  if (!referenceNode) {
    return;
  }

  CheckValid(referenceNode, "referenceNode is invalid");
  CheckSameRegistry(parent, referenceNode);
  UTILS_RELEASE_ASSERT_MSG(ParentOf(referenceNode) == parent.entity(),
                           "referenceNode must be a child of parent");
}

}  // namespace

void TreeMutation::SetValue(EntityHandle node, const RcStringOrRef& value) {
  [[maybe_unused]] std::optional<DocumentWriteAccess> access = AcquireWriteAccess(node);
  if (const auto* current = node.try_get<donner::xml::components::XMLValueComponent>();
      current && std::string_view(current->value) == std::string_view(value)) {
    return;
  }
  const auto parent = TextValueParent(node);
  const bool hadText = HasNonWhitespaceValue(node);
  donner::components::TreeMutationContext::DefaultSetValue(node, value);
  if (parent) {
    BumpMutationRevision(*parent);
    if (hadText != HasNonWhitespaceValue(node)) {
      InvalidateTextContentStyles(*parent);
    }
  }
}

void TreeMutation::InvalidateTextContentStyles(EntityHandle element) {
  const auto stylesheets = element.registry()->view<StylesheetComponent>();
  if (std::none_of(stylesheets.begin(), stylesheets.end(), [&stylesheets](Entity entity) {
        const auto& stylesheet = stylesheets.get<StylesheetComponent>(entity);
        return stylesheet.isActive() && stylesheet.dependencySummary.dependsOnTextContent();
      })) {
    return;
  }

  MarkNeedsFullRebuild(element);
  MarkDirty(element, components::DirtyFlagsComponent::All);
}

void TreeMutation::InsertBefore(EntityHandle parent, EntityHandle newNode,
                                EntityHandle referenceNode) {
  CheckCanInsert(parent, newNode);
  CheckReferenceChild(parent, referenceNode);
  [[maybe_unused]] std::optional<DocumentWriteAccess> access = AcquireWriteAccess(parent);

  const auto left = NodeLifetimeCollector::NeighborInDetachedTree(newNode);
  MarkOldParentDirty(newNode);

  parent.get<donner::components::TreeComponent>().insertBefore(
      *parent.registry(), newNode.entity(), referenceNode ? referenceNode.entity() : entt::null);
  SplitDirectTextAtInsertedChild(newNode);
  UpdateAfterInsertion(parent, newNode);
  NodeLifetimeCollector::CollectLeft(*parent.registry(), left);
}

void TreeMutation::UndoRemove(EntityHandle parent, EntityHandle node, EntityHandle nextSibling) {
  CheckCanInsert(parent, node);
  CheckReferenceChild(parent, nextSibling);
  UTILS_RELEASE_ASSERT_MSG(ParentOf(node) == entt::null, "node must not have a parent");
  [[maybe_unused]] std::optional<DocumentWriteAccess> access = AcquireWriteAccess(parent);

  parent.get<donner::components::TreeComponent>().insertBefore(
      *parent.registry(), node.entity(), nextSibling ? nextSibling.entity() : entt::null);
  UpdateAfterInsertion(parent, node);
}

void TreeMutation::AppendChild(EntityHandle parent, EntityHandle child) {
  CheckCanInsert(parent, child);
  [[maybe_unused]] std::optional<DocumentWriteAccess> access = AcquireWriteAccess(parent);

  const auto left = NodeLifetimeCollector::NeighborInDetachedTree(child);
  MarkOldParentDirty(child);

  parent.get<donner::components::TreeComponent>().appendChild(*parent.registry(), child.entity());
  SplitDirectTextAtInsertedChild(child);
  UpdateAfterInsertion(parent, child);
  NodeLifetimeCollector::CollectLeft(*parent.registry(), left);
}

void TreeMutation::ReplaceChild(EntityHandle parent, EntityHandle newChild, EntityHandle oldChild) {
  CheckCanInsert(parent, newChild);
  CheckValid(oldChild, "oldChild is invalid");
  CheckSameRegistry(parent, oldChild);
  UTILS_RELEASE_ASSERT_MSG(ParentOf(oldChild) == parent.entity(),
                           "oldChild must be a child of parent");
  [[maybe_unused]] std::optional<DocumentWriteAccess> access = AcquireWriteAccess(parent);

  const auto left = NodeLifetimeCollector::NeighborInDetachedTree(newChild);
  const auto leftByOldChild = NodeLifetimeCollector::NeighborInDetachedTree(oldChild);
  MarkOldParentDirty(newChild);

  parent.get<donner::components::TreeComponent>().replaceChild(
      *parent.registry(), newChild.entity(), oldChild.entity());
  SplitDirectTextAtReplacedChild(newChild, oldChild);

  MarkNeedsFullRebuild(parent);
  MarkDirty(parent, components::DirtyFlagsComponent::All);
  MarkDirtySubtree(newChild, components::DirtyFlagsComponent::All);
  AdoptParentLifetime(parent, newChild);
  if (newChild.entity() != oldChild.entity()) {
    MarkDetachedSubtree(oldChild);
  }
  BumpMutationRevision(parent);
  NodeLifetimeCollector::CollectLeft(*parent.registry(), left);
  NodeLifetimeCollector::CollectLeft(*parent.registry(), leftByOldChild);
  if (newChild.entity() != oldChild.entity()) {
    NodeLifetimeCollector::Collect(*parent.registry());
  }
}

void TreeMutation::RemoveChild(EntityHandle parent, EntityHandle child) {
  CheckValid(parent, "parent is invalid");
  CheckValid(child, "child is invalid");
  CheckSameRegistry(parent, child);
  UTILS_RELEASE_ASSERT_MSG(ParentOf(child) == parent.entity(), "child must be a child of parent");
  [[maybe_unused]] std::optional<DocumentWriteAccess> access = AcquireWriteAccess(parent);

  const auto left = NodeLifetimeCollector::NeighborInDetachedTree(child);
  parent.get<donner::components::TreeComponent>().removeChild(*parent.registry(), child.entity());

  MarkChildRemoved(parent, child);
  MarkDetachedSubtree(child);
  BumpMutationRevision(parent);
  NodeLifetimeCollector::CollectLeft(*parent.registry(), left);
  NodeLifetimeCollector::Collect(*parent.registry());
}

void TreeMutation::Remove(EntityHandle entity) {
  CheckValid(entity, "entity is invalid");
  [[maybe_unused]] std::optional<DocumentWriteAccess> access = AcquireWriteAccess(entity);

  const Entity parentEntity = ParentOf(entity);
  if (parentEntity == entt::null) {
    return;
  }

  EntityHandle parent(*entity.registry(), parentEntity);
  const auto left = NodeLifetimeCollector::NeighborInDetachedTree(entity);
  entity.get<donner::components::TreeComponent>().remove(*entity.registry());

  MarkChildRemoved(parent, entity);
  MarkDetachedSubtree(entity);
  BumpMutationRevision(parent);
  NodeLifetimeCollector::CollectLeft(*parent.registry(), left);
  NodeLifetimeCollector::Collect(*parent.registry());
}

}  // namespace donner::svg::components
