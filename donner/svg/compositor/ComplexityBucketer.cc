#include "donner/svg/compositor/ComplexityBucketer.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/compositor/DrawnContent.h"
#include "donner/svg/renderer/common/RenderingInstanceView.h"

namespace donner::svg::compositor {

namespace {

struct Candidate {
  Entity entity;
  uint64_t cost;
};

/// Returns the last rendered entity of a subtree rooted at \p root.
Entity SubtreeEndEntity(const components::RenderingInstanceComponent& instance, Entity root) {
  return instance.subtreeInfo.has_value() ? instance.subtreeInfo->lastRenderedEntity : root;
}

/// Returns whether \p instance is a non-isolated container (e.g. a plain `<g>`)
/// with rendered descendants. Such containers do not establish a `SubtreeInfo`
/// layer scope, so emitting them as candidates would overlap their descendants.
bool IsNonIsolatedContainer(const components::RenderingInstanceComponent& instance, Entity entity) {
  return !instance.subtreeInfo.has_value() && instance.subtreeLastEntity != entt::null &&
         instance.subtreeLastEntity != entity;
}

/// Computes the cost of a single rendered instance.
uint64_t InstanceCost(const components::RenderingInstanceComponent& instance,
                      const ComplexityBucketerConfig& config) {
  uint64_t cost = 1;
  if (instance.resolvedFilter.has_value()) {
    cost += config.filterPenalty;
  }
  if (instance.mask.has_value()) {
    cost += config.maskPenalty;
  }
  return cost;
}

/// Walks top-level children of the root in draw order and collects bucket
/// candidates meeting `config.minCostToBucket`.
std::vector<Candidate> CollectTopLevelCandidates(Registry& registry,
                                                 const std::vector<Entity>& drawOrder,
                                                 const ComplexityBucketerConfig& config,
                                                 ComplexityBucketerStats& stats) {
  std::vector<Candidate> candidates;
  size_t i = 1;
  while (i < drawOrder.size()) {
    const Entity childRoot = drawOrder[i];
    const auto& childInstance = registry.get<components::RenderingInstanceComponent>(childRoot);
    if (IsNonIsolatedContainer(childInstance, childRoot)) {
      ++stats.entitiesEvaluated;
      ++i;
      continue;
    }
    const Entity subtreeEnd = SubtreeEndEntity(childInstance, childRoot);

    uint64_t cost = 0;
    while (i < drawOrder.size()) {
      const Entity current = drawOrder[i];
      cost += InstanceCost(registry.get<components::RenderingInstanceComponent>(current), config);
      ++stats.entitiesEvaluated;
      ++i;
      if (current == subtreeEnd) {
        break;
      }
    }

    // Skip candidates whose subtree cost is below the bucketing threshold.
    // Cheap subtrees (a lone `<rect>` fill background) aren't worth their own
    // layer; carving them out also exposes correctness gaps in
    // `RendererDriver::drawEntityRange` for standalone top-level elements.
    if (cost >= config.minCostToBucket) {
      candidates.push_back(Candidate{childRoot, cost});
      ++stats.candidatesConsidered;
    }
  }
  return candidates;
}

/// Selects the top \p config bucket winners, sorted by cost descending and
/// entity ID ascending for deterministic tie-breaking.
std::vector<Entity> SelectWinners(std::vector<Candidate>& candidates,
                                  const ComplexityBucketerConfig& config) {
  donner::CompactSort(candidates.begin(), candidates.end(),
                      [](const Candidate& a, const Candidate& b) {
                        if (a.cost != b.cost) {
                          return a.cost > b.cost;
                        }
                        return static_cast<uint32_t>(a.entity) < static_cast<uint32_t>(b.entity);
                      });

  const uint32_t budget = config.targetBucketCount > config.reservedSlots
                              ? config.targetBucketCount - config.reservedSlots
                              : 0;
  std::vector<Entity> winners;
  winners.reserve(std::min<size_t>(budget, candidates.size()));
  for (const Candidate& c : candidates) {
    if (winners.size() >= budget) {
      break;
    }
    winners.push_back(c.entity);
  }
  return winners;
}

/// Returns whether \p rootInstance establishes a root-level compositing group
/// (`isolatedLayer`, `clip-path`, `mask`, or `filter`) that must stay atomic.
/// Bucketing top-level children under such a root would either double-paint
/// them over a promoted root layer or split an inline root group.
bool RootEstablishesCompositingGroup(const components::RenderingInstanceComponent& rootInstance) {
  return rootInstance.isolatedLayer || rootInstance.hasClipPath() ||
         rootInstance.mask.has_value() || rootInstance.resolvedFilter.has_value();
}

/// Removes the candidates that are mask, marker or pattern content drawn for another element.
/// That content reaches the frame only through the element that draws it, so it is never bucketed
/// into a layer of its own.
void EraseDrawnContentCandidates(Registry& registry, std::vector<Candidate>& candidates) {
  const std::vector<std::pair<int, int>> drawnContent = DrawnContentDrawOrders(registry);
  std::erase_if(candidates, [&](const Candidate& candidate) {
    return InDrawOrderRanges(
        drawnContent,
        registry.get<components::RenderingInstanceComponent>(candidate.entity).drawOrder);
  });
}

}  // namespace

void ComplexityBucketer::reconcile(Registry& registry) {
  stats_ = {};

  // Collect entities in draw order. `RenderingContext` sorts
  // `RenderingInstanceComponent` storage by ascending `drawOrder`, so
  // `RenderingInstanceView` already yields the document root first followed by
  // its descendants in draw order.
  std::vector<Entity> drawOrder;
  {
    RenderingInstanceView view(registry);
    while (!view.done()) {
      drawOrder.push_back(view.currentEntity());
      view.advance();
    }
  }

  if (drawOrder.empty()) {
    // Empty document - drop any lingering hints and exit.
    const uint32_t droppedCount = static_cast<uint32_t>(bucketHints_.size());
    bucketHints_.clear();
    stats_.bucketsDropped = droppedCount;
    return;
  }

  // The first entity (in draw order) is the document root. Skip it as a
  // candidate; when the root itself establishes a compositing group, publish no
  // child buckets so the root group stays atomic.
  ++stats_.entitiesEvaluated;

  const auto& rootInstance =
      registry.get<components::RenderingInstanceComponent>(drawOrder.front());
  std::vector<Candidate> candidates;
  if (!RootEstablishesCompositingGroup(rootInstance)) {
    candidates = CollectTopLevelCandidates(registry, drawOrder, config_, stats_);
    EraseDrawnContentCandidates(registry, candidates);
  }
  const std::vector<Entity> winners = SelectWinners(candidates, config_);

  // Drop hints for entities that are no longer winners or whose entity is
  // gone.
  std::vector<Entity> stale;
  stale.reserve(bucketHints_.size());
  for (const auto& [entity, hint] : bucketHints_) {
    const bool invalid = !registry.valid(entity);
    const bool evicted = std::find(winners.begin(), winners.end(), entity) == winners.end();
    if (invalid || evicted) {
      stale.push_back(entity);
    }
  }
  for (Entity entity : stale) {
    bucketHints_.erase(entity);
    ++stats_.bucketsDropped;
  }

  // Publish hints for newly-winning entities.
  for (Entity entity : winners) {
    if (bucketHints_.count(entity) == 0) {
      bucketHints_.emplace(
          entity, ScopedCompositorHint(registry, entity, HintSource::ComplexityBucket, 0x4000));
      ++stats_.bucketsPublished;
    }
  }

  stats_.bucketsActive = static_cast<uint32_t>(bucketHints_.size());
}

}  // namespace donner::svg::compositor
