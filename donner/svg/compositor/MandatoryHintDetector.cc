#include "donner/svg/compositor/MandatoryHintDetector.h"

#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/compositor/DrawnContent.h"

namespace donner::svg::compositor {

bool MandatoryHintDetector::qualifies(const components::RenderingInstanceComponent& instance,
                                      MandatoryHintScope scope) {
  // Three signals force isolated compositing:
  //   - isolatedLayer: subsumes opacity < 1, mix-blend-mode != normal, isolation: isolate
  //   - resolvedFilter.has_value(): `filter` applied
  //   - mask.has_value(): `mask` applied
  // FilterOnly narrows to the filter signal; the others render through the
  // driver's inline isolation path instead of a retained layer.
  if (scope == MandatoryHintScope::FilterOnly) {
    return instance.resolvedFilter.has_value();
  }
  return instance.isolatedLayer || instance.resolvedFilter.has_value() || instance.mask.has_value();
}

namespace {

/// Returns true if any ancestor of @p entity establishes a compositing group
/// (`clip-path`, `mask`, `filter`, or `isolatedLayer` covering `opacity < 1`,
/// non-normal `mix-blend-mode`, and `isolation: isolate`).
///
/// Under `MandatoryHintScope::All`, an isolated ancestor is itself promoted and
/// `RendererDriver::drawEntityRange` rasterizes its entire subtree inside that
/// group's context, so promoting a descendant into a second layer would
/// composite the descendant twice and escape the ancestor's opacity or blend
/// mode. Under `MandatoryHintScope::FilterOnly`, unpromoted isolation ancestors
/// render inline, so extracting a descendant filter would split the group.
bool HasCompositingBreakingAncestor(Registry& registry, Entity entity) {
  const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
  if (tree == nullptr) {
    return false;
  }
  Entity cursor = tree->parent();
  while (cursor != entt::null && registry.valid(cursor)) {
    if (const auto* ancestorInstance =
            registry.try_get<components::RenderingInstanceComponent>(cursor)) {
      if (ancestorInstance->hasClipPath() || ancestorInstance->mask.has_value() ||
          ancestorInstance->resolvedFilter.has_value() || ancestorInstance->isolatedLayer) {
        return true;
      }
    }
    const auto* ancestorTree = registry.try_get<donner::components::TreeComponent>(cursor);
    if (ancestorTree == nullptr) {
      break;
    }
    cursor = ancestorTree->parent();
  }
  return false;
}

}  // namespace

void MandatoryHintDetector::reconcile(Registry& registry) {
  stats_ = {};

  auto view = registry.view<components::RenderingInstanceComponent>();
  const std::vector<std::pair<int, int>> drawnContent = DrawnContentDrawOrders(registry);

  // Snapshot the entities that currently qualify.
  std::unordered_set<Entity> qualifying;
  for (auto entity : view) {
    ++stats_.candidatesEvaluated;
    const auto& instance = view.get<components::RenderingInstanceComponent>(entity);
    if (!qualifies(instance, scope_)) {
      continue;
    }
    // Mask, marker and pattern content reaches the frame only through the element that draws it.
    // A layer of its own would be composed onto the frame as document content.
    if (InDrawOrderRanges(drawnContent, instance.drawOrder)) {
      continue;
    }
    // Don't auto-promote if an ancestor's compositing group would be split or
    // double-composited by extracting the subtree into its own cached layer.
    if (HasCompositingBreakingAncestor(registry, entity)) {
      continue;
    }
    qualifying.insert(entity);
  }

  // Drop hints for entities that no longer qualify, or whose entity is no
  // longer valid (destroyed between reconciles).
  std::vector<Entity> stale;
  stale.reserve(hints_.size());
  for (const auto& [entity, hint] : hints_) {
    if (!registry.valid(entity) || qualifying.count(entity) == 0) {
      stale.push_back(entity);
    }
  }
  for (Entity entity : stale) {
    hints_.erase(entity);
    ++stats_.hintsDropped;
  }

  // Publish hints for newly-qualifying entities.
  for (Entity entity : qualifying) {
    if (hints_.count(entity) == 0) {
      hints_.emplace(entity, ScopedCompositorHint::Mandatory(registry, entity));
      ++stats_.hintsPublished;
    }
  }

  stats_.hintsActive = static_cast<uint32_t>(hints_.size());
}

}  // namespace donner::svg::compositor
