#include "donner/svg/compositor/LayerResolver.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/compositor/CompositorHintComponent.h"
#include "donner/svg/compositor/ComputedLayerAssignmentComponent.h"

namespace donner::svg::compositor {

namespace {

struct Candidate {
  Entity entity;
  uint32_t totalWeight;
  bool mandatory;
};

bool IsProperDescendant(Registry& registry, Entity entity, Entity ancestor) {
  if (entity == ancestor || ancestor == entt::null) {
    return false;
  }
  const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
  while (tree != nullptr) {
    const Entity parent = tree->parent();
    if (parent == ancestor) {
      return true;
    }
    if (parent == entt::null || !registry.valid(parent)) {
      break;
    }
    tree = registry.try_get<donner::components::TreeComponent>(parent);
  }
  return false;
}

void RemoveAssignmentsWithoutHints(Registry& registry) {
  // Collect before removing: changing the component storage invalidates an active view.
  std::vector<Entity> stale;
  auto assignmentView = registry.view<ComputedLayerAssignmentComponent>();
  for (Entity entity : assignmentView) {
    const auto* hints = registry.try_get<CompositorHintComponent>(entity);
    if (hints == nullptr || hints->empty()) {
      stale.push_back(entity);
    }
  }
  for (Entity entity : stale) {
    registry.remove<ComputedLayerAssignmentComponent>(entity);
  }
}

}  // namespace

void LayerResolver::resolve(Registry& registry, uint32_t maxLayers, const ResolveOptions& options) {
  stats_ = {};

  RemoveAssignmentsWithoutHints(registry);

  // Collect candidates. An entity qualifies when it has at least one hint entry.
  std::vector<Candidate> mandatoryCandidates;
  std::vector<Candidate> contestedCandidates;

  auto view = registry.view<CompositorHintComponent>();
  for (auto entity : view) {
    const auto& hint = view.get<CompositorHintComponent>(entity);
    if (hint.empty()) {
      continue;
    }
    ++stats_.candidatesEvaluated;

    if (IsProperDescendant(registry, entity, options.exclusiveInteractionRoot)) {
      // The exclusive parent's range draws this subtree with its original mask, clip and opacity
      // context. A second layer assignment here would paint the descendant twice. Keep its hint
      // untouched so ending the interaction restores mandatory/bucket promotion on the next pass.
      registry.remove<ComputedLayerAssignmentComponent>(entity);
      continue;
    }
    if (IsProperDescendant(registry, options.selectedInteractionDescendant, entity) &&
        std::ranges::all_of(hint.entries, [](const HintEntry& entry) {
          return entry.source == HintSource::ComplexityBucket;
        })) {
      // A complexity bucket is a performance hint, not an SVG compositing context. Temporarily
      // dissolve it around a selected child so that child can own a complete interaction tile.
      // Keep the hint itself so the bucket returns as soon as selection changes.
      registry.remove<ComputedLayerAssignmentComponent>(entity);
      continue;
    }

    // Compute the effective total weight, honoring per-source gates. A hint
    // from a disabled source contributes 0; an entity whose only hints are
    // from disabled sources thus totals 0 and never gets a layer. Mandatory
    // and Explicit are always honored - SVG semantics and the escape hatch.
    uint32_t effectiveWeight = 0;
    bool hasMandatory = false;
    for (const HintEntry& entry : hint.entries) {
      if (entry.source == HintSource::Mandatory) {
        hasMandatory = true;
        continue;  // Mandatory short-circuits below.
      }
      const bool enabled =
          (entry.source == HintSource::Explicit) ||
          (entry.source == HintSource::Interaction && options.enableInteractionHints) ||
          (entry.source == HintSource::Animation && options.enableAnimationHints) ||
          (entry.source == HintSource::ComplexityBucket && options.enableComplexityBucketHints);
      if (!enabled) {
        continue;
      }
      const uint32_t next = effectiveWeight + static_cast<uint32_t>(entry.weight);
      effectiveWeight = (next < effectiveWeight) ? std::numeric_limits<uint32_t>::max() - 1 : next;
    }

    if (hasMandatory) {
      effectiveWeight = std::numeric_limits<uint32_t>::max();
    } else if (effectiveWeight == 0) {
      // All hints on this entity are from disabled sources; skip. Ensure no
      // stale assignment lingers.
      registry.remove<ComputedLayerAssignmentComponent>(entity);
      continue;
    }

    Candidate candidate;
    candidate.entity = entity;
    candidate.totalWeight = effectiveWeight;
    candidate.mandatory = (candidate.totalWeight == std::numeric_limits<uint32_t>::max());
    if (candidate.mandatory) {
      mandatoryCandidates.push_back(candidate);
    } else {
      contestedCandidates.push_back(candidate);
    }
  }

  // Sort mandatory candidates deterministically by entity id ascending. All of
  // them take layers as long as budget holds; over-budget mandatory sets both
  // log and count toward `budgetExhaustions` so tests can detect the condition.
  donner::CompactSort(mandatoryCandidates.begin(), mandatoryCandidates.end(),
                      [](const Candidate& a, const Candidate& b) {
                        return static_cast<std::uint32_t>(a.entity) <
                               static_cast<std::uint32_t>(b.entity);
                      });

  // Sort contested candidates by weight descending, ties broken by entity id ascending.
  // TODO: break ties by draw order once RenderingInstanceComponent participates.
  donner::CompactSort(contestedCandidates.begin(), contestedCandidates.end(),
                      [](const Candidate& a, const Candidate& b) {
                        if (a.totalWeight != b.totalWeight) {
                          return a.totalWeight > b.totalWeight;
                        }
                        return static_cast<std::uint32_t>(a.entity) <
                               static_cast<std::uint32_t>(b.entity);
                      });

  // Assignment pass.
  uint32_t nextLayerId = 1;
  uint32_t budgetRemaining = maxLayers;

  auto assignOrSkip = [&](Entity entity) {
    if (budgetRemaining == 0) {
      // Lost to the budget cap. Ensure no stale assignment lingers.
      registry.remove<ComputedLayerAssignmentComponent>(entity);
      return false;
    }
    const uint32_t layerId = nextLayerId++;
    --budgetRemaining;

    auto* existing = registry.try_get<ComputedLayerAssignmentComponent>(entity);
    if (existing == nullptr) {
      registry.emplace<ComputedLayerAssignmentComponent>(entity,
                                                         ComputedLayerAssignmentComponent{layerId});
    } else if (existing->layerId != layerId) {
      existing->layerId = layerId;
    }
    ++stats_.layersAssigned;
    return true;
  };

  for (const Candidate& candidate : mandatoryCandidates) {
    if (budgetRemaining == 0) {
      // Over-budget mandatory candidate: log it, there is no slot left to honour it.
      std::fprintf(stderr,
                   "LayerResolver: mandatory candidate %u exceeds maxLayers=%u; "
                   "evicting from layer assignment.\n",
                   static_cast<uint32_t>(candidate.entity), maxLayers);
      ++stats_.budgetExhaustions;
      registry.remove<ComputedLayerAssignmentComponent>(candidate.entity);
      continue;
    }
    assignOrSkip(candidate.entity);
  }

  for (const Candidate& candidate : contestedCandidates) {
    if (budgetRemaining == 0) {
      ++stats_.budgetExhaustions;
      registry.remove<ComputedLayerAssignmentComponent>(candidate.entity);
      continue;
    }
    assignOrSkip(candidate.entity);
  }
}

}  // namespace donner::svg::compositor
