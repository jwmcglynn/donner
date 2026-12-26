#include "donner/svg/components/shadow/ShadowTreeSystem.h"

#include <algorithm>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/GeometryPreparationResourceBudget.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/shadow/OffscreenShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowBranch.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/DoNotInheritFillOrStrokeTag.h"
#include "donner/svg/graph/Reference.h"

namespace donner::svg::components {

namespace {

bool IsExternalNestedShadow(const ShadowTreeComponent& nestedShadow) {
  const std::optional<RcString> href = nestedShadow.mainHref();
  return href.has_value() && Reference(*href).isExternal();
}

enum class NestedShadowPreflight : uint8_t {
  None,
  Skip,
  ExternalLeaf,
  SameDocumentTarget,
};

NestedShadowPreflight ClassifyNestedShadow(Registry& registry, Entity entity,
                                           const std::set<Entity>& shadowHostParents,
                                           const std::unordered_set<Entity>& activeReferences,
                                           std::optional<ResolvedReference>& outTarget) {
  const auto* nestedShadow = registry.try_get<ShadowTreeComponent>(entity);
  if (nestedShadow == nullptr) {
    return NestedShadowPreflight::None;
  }
  outTarget = nestedShadow->mainTargetEntity(registry);
  if (!outTarget.has_value()) {
    return IsExternalNestedShadow(*nestedShadow) ? NestedShadowPreflight::ExternalLeaf
                                                 : NestedShadowPreflight::Skip;
  }
  if (shadowHostParents.count(outTarget->handle) != 0 ||
      activeReferences.count(outTarget->handle) != 0) {
    return NestedShadowPreflight::Skip;
  }
  return NestedShadowPreflight::SameDocumentTarget;
}

// A null copy marks a source copied into an offscreen or otherwise unsupported branch.
struct StyleOccurrence {
  Entity light;
  Entity copy;
};

struct StyleOccurrences {
  std::vector<StyleOccurrence> byLight;
  std::size_t cloneCount = 0;
  bool complete = false;
};

bool AddStyleOccurrences(const Registry& registry,
                         const ComputedShadowTreeComponent::BranchStorage& branch, bool retainable,
                         StyleOccurrences& result) {
  if (branch.shadowEntities.size() > result.cloneCount - result.byLight.size()) {
    return false;
  }
  for (Entity entity : branch.shadowEntities) {
    const auto* shadow = registry.try_get<ShadowEntityComponent>(entity);
    if (!shadow || !registry.valid(shadow->lightEntity)) {
      return false;
    }
    result.byLight.push_back({shadow->lightEntity, retainable ? entity : entt::null});
  }
  return true;
}

StyleOccurrences IndexStyleOccurrences(const Registry& registry, std::size_t cloneCount) {
  StyleOccurrences result;
  result.cloneCount = cloneCount;
  if (cloneCount > ShadowTreeResourceBudget::kMaximumGeneratedEntities) {
    return result;
  }
  result.byLight.reserve(cloneCount);
  for (const auto& [host, shadow] : registry.view<const ComputedShadowTreeComponent>().each()) {
    const auto* type = registry.try_get<ElementTypeComponent>(host);
    const bool use = type && type->type() == ElementType::Use;
    if (shadow.mainBranch && !AddStyleOccurrences(registry, *shadow.mainBranch, use, result)) {
      return result;
    }
    for (const auto& branch : shadow.branches) {
      if (!AddStyleOccurrences(registry, branch, false, result)) {
        return result;
      }
    }
  }
  result.complete = result.byLight.size() == cloneCount;
  std::ranges::sort(result.byLight, {}, &StyleOccurrence::light);
  return result;
}

void InvalidateStyleOccurrenceIndex(Registry& registry) {
  if (auto* frame = registry.ctx().find<RenderTreeState>();
      frame && frame->invalidateStyleOccurrences) {
    frame->invalidateStyleOccurrences(registry);
  }
}

void ReleaseShadowGeometry(Registry& registry, Entity entity) {
  if (auto* budget = registry.ctx().find<GeometryPreparationResourceBudget>()) {
    budget->release(entity);
  }
}

struct ShadowExpansionCost {
  std::size_t generatedEntities = 0;
  std::size_t maximumReferenceDepth = 0;
  std::size_t maximumTraversalDepth = 0;
};

struct ShadowPreflightWorkItem {
  Entity entity = entt::null;
  Entity leavingReference = entt::null;
  std::size_t referenceDepth = 0;
  std::size_t traversalDepth = 0;
};

void PushElementChildren(const Registry& registry, const ShadowPreflightWorkItem& work,
                         std::vector<ShadowPreflightWorkItem>& stack) {
  const auto& tree = registry.get<donner::components::TreeComponent>(work.entity);
  for (Entity child = tree.lastChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).previousSibling()) {
    if (!registry.all_of<ElementTypeComponent>(child)) {
      continue;
    }
    stack.push_back({.entity = child,
                     .referenceDepth = work.referenceDepth,
                     .traversalDepth = work.traversalDepth + 1});
  }
}

std::optional<ShadowExpansionCost> PreflightShadowExpansion(
    Registry& registry, Entity lightTarget, const std::set<Entity>& shadowHostParents) {
  std::vector<ShadowPreflightWorkItem> stack = {
      {.entity = lightTarget, .referenceDepth = 0, .traversalDepth = 1}};
  std::unordered_set<Entity> activeReferences = {lightTarget};
  ShadowExpansionCost cost;

  while (!stack.empty()) {
    const ShadowPreflightWorkItem work = stack.back();
    stack.pop_back();
    if (work.leavingReference != entt::null) {
      activeReferences.erase(work.leavingReference);
      continue;
    }
    if (work.entity == entt::null) {
      continue;
    }
    if (work.traversalDepth > ShadowTreeResourceBudget::kMaximumTraversalDepth) {
      return std::nullopt;
    }

    std::optional<ResolvedReference> nestedTarget;
    const NestedShadowPreflight nestedKind = ClassifyNestedShadow(
        registry, work.entity, shadowHostParents, activeReferences, nestedTarget);
    if (nestedKind == NestedShadowPreflight::Skip) {
      continue;
    }

    if (cost.generatedEntities >= ShadowTreeResourceBudget::kMaximumGeneratedEntities) {
      return std::nullopt;
    }
    ++cost.generatedEntities;
    cost.maximumReferenceDepth = std::max(cost.maximumReferenceDepth, work.referenceDepth);
    cost.maximumTraversalDepth = std::max(cost.maximumTraversalDepth, work.traversalDepth);

    if (nestedKind == NestedShadowPreflight::ExternalLeaf) {
      continue;
    }

    if (nestedTarget.has_value()) {
      const std::size_t nextReferenceDepth = work.referenceDepth + 1;
      if (nextReferenceDepth > ShadowTreeResourceBudget::kMaximumReferenceDepth) {
        return std::nullopt;
      }
      activeReferences.insert(nestedTarget->handle);
      stack.push_back({.leavingReference = nestedTarget->handle});
      stack.push_back({.entity = nestedTarget->handle,
                       .referenceDepth = nextReferenceDepth,
                       .traversalDepth = work.traversalDepth + 1});
      continue;
    }

    PushElementChildren(registry, work, stack);
  }

  return cost;
}

/**
 * Check that following a reference to \p targetEntity does not recurse into a shadow host parent or
 * a reference already followed, and warn when it would.
 *
 * @return true when the reference may be followed.
 */
bool ValidateNoRecursion(const RcString& href, Entity targetEntity, const RecursionGuard& guard,
                         const std::set<Entity>& shadowHostParents, ParseWarningSink& warningSink) {
  if (shadowHostParents.count(targetEntity)) {
    ParseDiagnostic err;
    err.reason = std::string(
        "Shadow tree indirect recursion detected, element "
        "references a shadow host parent: '" +
        href + "'");
    warningSink.add(std::move(err));
    return false;
  }
  if (guard.hasRecursion(targetEntity)) {
    ParseDiagnostic err;
    err.reason =
        std::string("Shadow tree recursion detected, ignoring shadow tree for '" + href + '"');
    warningSink.add(std::move(err));
    return false;
  }
  return true;
}

std::set<Entity> CollectShadowHostParents(EntityHandle entity) {
  std::set<Entity> parents;
  for (Entity current = entity.get<donner::components::TreeComponent>().parent();
       current != entt::null;
       current = entity.registry()->get<donner::components::TreeComponent>(current).parent()) {
    parents.insert(current);
  }
  return parents;
}

bool AdmitShadowExpansion(Registry& registry, Entity lightTarget,
                          const std::set<Entity>& shadowHostParents,
                          ShadowTreeResourceBudget& resourceBudget) {
  const auto cost = PreflightShadowExpansion(registry, lightTarget, shadowHostParents);
  if (!cost) {
    resourceBudget.reject();
    return false;
  }
  if (!resourceBudget.reserve(cost->generatedEntities, cost->maximumReferenceDepth,
                              cost->maximumTraversalDepth)) {
    resourceBudget.reject();
    return false;
  }
  return true;
}

bool PrepareShadowHostParents(EntityHandle entity, ShadowBranchType branchType, Entity lightTarget,
                              const RcString& href, std::set<Entity>& shadowHostParents,
                              ParseWarningSink& warningSink) {
  if (lightTarget == entity) {
    ParseDiagnostic err;
    err.reason =
        std::string("Shadow tree recursion detected, element references itself: '" + href + '"');
    warningSink.add(std::move(err));
    return false;
  }
  if (branchType != ShadowBranchType::Main) {
    return true;
  }
  shadowHostParents = CollectShadowHostParents(entity);
  if (shadowHostParents.count(lightTarget)) {
    ParseDiagnostic err;
    err.reason = std::string(
        "Shadow tree recursion detected, element directly references parent: '" + href + '"');
    warningSink.add(std::move(err));
    return false;
  }
  return true;
}

}  // namespace

bool ShadowTreeResourceBudget::reserve(std::size_t generatedEntities, std::size_t referenceDepth,
                                       std::size_t traversalDepth) {
  if (rejected_ || instances_ >= kMaximumInstances ||
      generatedEntities > kMaximumGeneratedEntities - generatedEntities_ ||
      referenceDepth > kMaximumReferenceDepth || traversalDepth > kMaximumTraversalDepth) {
    rejected_ = true;
    return false;
  }

  ++instances_;
  generatedEntities_ += generatedEntities;
  return true;
}

void ShadowTreeSystem::beginRebuild(Registry& registry) {
  InvalidateStyleOccurrenceIndex(registry);
  if (registry.ctx().contains<ShadowTreeResourceBudget>()) {
    registry.ctx().get<ShadowTreeResourceBudget>().reset();
  } else {
    registry.ctx().emplace<ShadowTreeResourceBudget>();
  }
}

namespace {

std::optional<std::vector<Entity>> StyleOccurrenceRoots(const StyleOccurrences& index,
                                                        const std::vector<Entity>& entities) {
  std::vector<Entity> copies;
  for (Entity entity : entities) {
    for (auto it = std::ranges::lower_bound(index.byLight, entity, {}, &StyleOccurrence::light);
         it != index.byLight.end() && it->light == entity; ++it) {
      if (it->copy == entt::null) {
        return std::nullopt;
      }
      copies.push_back(it->copy);
    }
  }
  return copies;
}

bool CollectStyleOccurrenceSubtrees(const Registry& registry, const std::vector<Entity>& entities,
                                    std::vector<Entity> copies, std::size_t maximumCopies,
                                    std::vector<Entity>& affected) {
  using Tree = donner::components::TreeComponent;
  std::unordered_set<Entity> seen(entities.begin(), entities.end());
  while (!copies.empty()) {
    const Entity entity = copies.back();
    copies.pop_back();
    if (!seen.insert(entity).second) {
      continue;
    }
    const auto* shadow = registry.try_get<ShadowEntityComponent>(entity);
    const auto* tree = registry.try_get<Tree>(entity);
    if (!shadow || !tree || affected.size() == maximumCopies) {
      return false;
    }
    affected.push_back(entity);
    for (Entity child = tree->firstChild(); child != entt::null;
         child = registry.get<Tree>(child).nextSibling()) {
      copies.push_back(child);
    }
  }
  return true;
}

}  // namespace

bool ShadowTreeSystem::appendStyleOccurrences(Registry& registry, std::vector<Entity>& entities) {
  const std::size_t cloneCount = registry.view<const ShadowEntityComponent>().size();
  if (cloneCount == 0 && registry.view<const ComputedShadowTreeComponent>().empty()) {
    return true;
  }
  auto* frame = registry.ctx().find<RenderTreeState>();
  if (!frame) {
    frame = &registry.ctx().emplace<RenderTreeState>();
  }
  if (!frame->invalidateStyleOccurrences) {
    registry.ctx().erase<StyleOccurrences>();
    frame->invalidateStyleOccurrences = [](Registry& state) {
      state.ctx().erase<StyleOccurrences>();
    };
  }
  auto* index = registry.ctx().find<StyleOccurrences>();
  if (!index || index->cloneCount != cloneCount) {
    index = &registry.ctx().insert_or_assign(IndexStyleOccurrences(registry, cloneCount));
  }
  if (!index->complete) {
    return false;
  }
  auto copies = StyleOccurrenceRoots(*index, entities);
  if (!copies) {
    return false;
  }
  if (copies->empty()) {
    return true;
  }
  std::vector<Entity> affected;
  if (!CollectStyleOccurrenceSubtrees(registry, entities, std::move(*copies), cloneCount,
                                      affected)) {
    return false;
  }
  entities.insert(entities.end(), affected.begin(), affected.end());
  return true;
}

void ShadowTreeSystem::teardown(Registry& registry, ComputedShadowTreeComponent& shadow) {
  InvalidateStyleOccurrenceIndex(registry);
  // TODO(jwmcglynn): Ideally TreeComponents should automatically cleanup when the Entity is
  // deleted.
  struct TeardownFrame {
    std::vector<ComputedShadowTreeComponent::BranchStorage> branches;
    std::size_t branchIndex = 0;
    std::size_t entityIndex = 0;
  };
  const auto detach = [](ComputedShadowTreeComponent& component) {
    TeardownFrame frame;
    frame.branches.reserve(component.branches.size() + (component.mainBranch ? 1 : 0));
    if (component.mainBranch) {
      frame.branches.push_back(std::move(*component.mainBranch));
    }
    for (auto& branch : component.branches) {
      frame.branches.push_back(std::move(branch));
    }
    component.mainBranch.reset();
    component.branches.clear();
    return frame;
  };

  std::vector<TeardownFrame> pending;
  pending.push_back(detach(shadow));
  while (!pending.empty()) {
    const size_t frameIndex = pending.size() - 1;
    bool pushedNested = false;
    while (pending[frameIndex].branchIndex < pending[frameIndex].branches.size()) {
      Entity entity = entt::null;
      {
        auto& frame = pending[frameIndex];
        auto& branch = frame.branches[frame.branchIndex];
        if (frame.entityIndex == branch.shadowEntities.size()) {
          ++frame.branchIndex;
          frame.entityIndex = 0;
          continue;
        }
        entity = branch.shadowEntities[frame.entityIndex++];
      }
      if (auto* nested = registry.try_get<ComputedShadowTreeComponent>(entity)) {
        TeardownFrame nestedFrame = detach(*nested);
        pending.push_back(std::move(nestedFrame));
        pushedNested = true;
        break;
      }
    }
    if (pushedNested) {
      continue;
    }

    TeardownFrame completed = std::move(pending.back());
    pending.pop_back();
    for (auto& branch : completed.branches) {
      for (const Entity entity : branch.shadowEntities) {
        ReleaseShadowGeometry(registry, entity);
        registry.get<donner::components::TreeComponent>(entity).remove(registry);
      }
      registry.destroy(branch.shadowEntities.begin(), branch.shadowEntities.end());
    }
  }
}

void ShadowTreeSystem::teardownInstances(EntityHandle handle) {
  if (auto* shadow = handle.try_get<ComputedShadowTreeComponent>()) {
    teardown(*handle.registry(), *shadow);
  }
}

void ShadowTreeSystem::destroyOrphanedInstances(Registry& registry) {
  const auto view = registry.view<ShadowEntityComponent>();
  const std::vector<Entity> orphans(view.begin(), view.end());
  if (orphans.empty()) {
    return;
  }
  InvalidateStyleOccurrenceIndex(registry);
  for (const Entity entity : orphans) {
    ReleaseShadowGeometry(registry, entity);
    registry.get<donner::components::TreeComponent>(entity).remove(registry);
  }
  registry.destroy(orphans.begin(), orphans.end());
}

std::optional<size_t> ShadowTreeSystem::populateInstance(EntityHandle entity,
                                                         ComputedShadowTreeComponent& shadow,
                                                         ShadowBranchType branchType,
                                                         Entity lightTarget, const RcString& href,
                                                         ParseWarningSink& warningSink) {
  assert((!shadow.mainBranch || branchType != ShadowBranchType::Main) &&
         "Only one main branch is allowed.");

  ComputedShadowTreeComponent::BranchStorage storage;
  storage.branchType = branchType;
  storage.lightTarget = lightTarget;

  std::set<Entity> shadowHostParents;
  if (!PrepareShadowHostParents(entity, branchType, lightTarget, href, shadowHostParents,
                                warningSink)) {
    return std::nullopt;
  }

  Registry& registry = *entity.registry();

  auto& resourceBudget = registry.ctx().contains<ShadowTreeResourceBudget>()
                             ? registry.ctx().get<ShadowTreeResourceBudget>()
                             : registry.ctx().emplace<ShadowTreeResourceBudget>();
  if (!AdmitShadowExpansion(registry, lightTarget, shadowHostParents, resourceBudget)) {
    ParseDiagnostic err;
    err.reason = "Shadow tree resource budget exceeded for '" + std::string(href) + "'";
    warningSink.add(std::move(err));
    return std::nullopt;
  }

  InvalidateStyleOccurrenceIndex(registry);
  RecursionGuard guard;
  guard.add(lightTarget);
  Entity shadowEntity = createShadowAndChildren(registry, branchType, storage, guard, entity,
                                                lightTarget, shadowHostParents, warningSink);

  if (shadowEntity != entt::null) {
    registry.emplace<ShadowTreeRootComponent>(shadowEntity, entity);
  }

  // Handle sized element inheritance for &lt;use&gt; -> &lt;symbol&gt; shadow trees.
  if (shadowEntity != entt::null && branchType == ShadowBranchType::Main && sizedElementHandler_) {
    // Use the provided sized element handler callback to process sized elements
    // This avoids a direct dependency on the LayoutSystem
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    sizedElementHandler_(registry, shadowEntity, entity, lightTarget, branchType, disabledSink);
  }

  if (branchType == ShadowBranchType::Main) {
    assert(!shadow.mainBranch);
    shadow.mainBranch = std::move(storage);
    return std::nullopt;
  } else {
    const size_t result = shadow.branches.size();
    shadow.branches.emplace_back(std::move(storage));
    return result;
  }
}

Entity ShadowTreeSystem::createShadowEntity(Registry& registry, ShadowBranchType branchType,
                                            ComputedShadowTreeComponent::BranchStorage& storage,
                                            Entity lightTarget, Entity shadowParent) {
  const Entity shadow = registry.create();
  const auto& lightTargetTree = registry.get<donner::components::TreeComponent>(lightTarget);
  registry.emplace<donner::components::TreeComponent>(shadow, lightTargetTree.tagName());
  registry.emplace<ShadowEntityComponent>(shadow, lightTarget);
  registry.emplace<ComputedStyleComponent>(shadow);

  // This property is special, and is copied into the shadow tree to be used for style
  // inheritance.
  if (registry.all_of<DoNotInheritFillOrStrokeTag>(lightTarget)) {
    registry.emplace<DoNotInheritFillOrStrokeTag>(shadow);
  }

  // Don't attach to the parent if this is the start of an offscreen tree.
  if (branchType == ShadowBranchType::Main || lightTarget != storage.lightTarget) {
    registry.get<donner::components::TreeComponent>(shadowParent).appendChild(registry, shadow);
  } else {
    registry.emplace<OffscreenBranchPlaceComponent>(
        shadow, branchType == ShadowBranchType::OffscreenFeImage ? shadowParent : lightTarget);
  }

  storage.shadowEntities.push_back(shadow);
  return shadow;
}

Entity ShadowTreeSystem::createShadowAndChildren(
    Registry& registry, ShadowBranchType branchType,
    ComputedShadowTreeComponent::BranchStorage& storage, RecursionGuard& guard, Entity shadowParent,
    Entity lightTarget, const std::set<Entity>& shadowHostParents, ParseWarningSink& warningSink) {
  // Iterate over all children and create Entities and ShadowEntityComponents for each of them for
  // the main shadow tree.
  if (const auto* nestedShadow = registry.try_get<ShadowTreeComponent>(lightTarget)) {
    if (auto targetEntity = nestedShadow->mainTargetEntity(registry)) {
      if (!ValidateNoRecursion(nestedShadow->mainHref().value_or(""), targetEntity.value(), guard,
                               shadowHostParents, warningSink)) {
        return entt::null;
      }

      // TODO: Factor out common functionality to create a new tree w/ populateInstance
      const Entity shadow =
          createShadowEntity(registry, branchType, storage, lightTarget, shadowParent);

      RecursionGuard childGuard = guard.with(targetEntity.value());
      const Entity nestedShadowEntity =
          createShadowAndChildren(registry, branchType, storage, childGuard, shadow,
                                  targetEntity->handle, shadowHostParents, warningSink);

      // Handle sized element inheritance for <use> -> <symbol> shadow trees
      if (nestedShadowEntity != entt::null && sizedElementHandler_) {
        // Use the provided sized element handler callback to process sized elements
        // This avoids a direct dependency on the LayoutSystem. The instance of a nested <use> is
        // that element's main branch, even inside an offscreen branch, such as that of a pattern,
        // mask, marker or feImage target.
        ParseWarningSink disabledSink = ParseWarningSink::Disabled();
        sizedElementHandler_(registry, nestedShadowEntity, EntityHandle(registry, lightTarget),
                             targetEntity.value(), ShadowBranchType::Main, disabledSink);
      }

      // Set the sourceEntity as the element in the light tree (i.e. the original <use>)
      if (nestedShadowEntity != entt::null) {
        registry.emplace<ShadowTreeRootComponent>(nestedShadowEntity, lightTarget);
      }

      return shadow;
    } else if (IsExternalNestedShadow(*nestedShadow)) {
      // An external `<use>` resolves against an external sub-document rather than a same-document
      // shadow target; create a shadow leaf referencing the light `<use>` so rendering dispatches
      // its `ExternalUseComponent`.
      return createShadowEntity(registry, branchType, storage, lightTarget, shadowParent);
    } else {
      ParseDiagnostic err;
      err.reason = std::string("Failed to find target entity for nested shadow tree '") +
                   nestedShadow->mainHref().value_or("") + "'";
      warningSink.add(std::move(err));
      return entt::null;
    }
  } else {
    const Entity shadow =
        createShadowEntity(registry, branchType, storage, lightTarget, shadowParent);

    for (auto child = registry.get<donner::components::TreeComponent>(lightTarget).firstChild();
         child != entt::null;
         child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
      if (!registry.all_of<ElementTypeComponent>(child)) {
        continue;
      }
      // The guard tracks href targets, not ordinary source-tree traversal. Adding a child here
      // makes a legal descent back through a referenced container look like a duplicate before
      // the nested href can be checked, and RecursionGuard::with() asserts. The nested-shadow path
      // above atomically checks and adds every followed target.
      std::ignore = createShadowAndChildren(registry, branchType, storage, guard, shadow, child,
                                            shadowHostParents, warningSink);
    }

    return shadow;
  }

  UTILS_UNREACHABLE();
}

Entity ReferencedPatternOrMarkerRoot(const Registry& registry, Entity entity) {
  while (registry.all_of<ShadowTreeRootComponent, ShadowEntityComponent>(entity)) {
    const auto* type = registry.try_get<ElementTypeComponent>(
        registry.get<ShadowEntityComponent>(entity).lightEntity);
    const bool isPattern = type && type->type() == ElementType::Pattern;
    if (!isPattern && !(type && type->type() == ElementType::Marker)) {
      return entt::null;
    }
    const Entity parent = registry.get<donner::components::TreeComponent>(entity).parent();
    if (parent == entt::null) {
      return entity;
    }
    if (!isPattern) {
      return entt::null;
    }
    entity = parent;
  }
  return entt::null;
}

}  // namespace donner::svg::components
