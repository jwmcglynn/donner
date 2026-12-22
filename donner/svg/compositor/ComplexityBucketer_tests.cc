#include "donner/svg/compositor/ComplexityBucketer.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/compositor/CompositorHintComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererUtils.h"

namespace donner::svg::compositor {

namespace {

using components::RenderingInstanceComponent;
using components::SubtreeInfo;

class ComplexityBucketerTest : public ::testing::Test {
protected:
  /// Create an entity and attach a `RenderingInstanceComponent` with the next
  /// sequential `drawOrder`. By default the instance has no subtree info
  /// (cost-walk treats it as a leaf).
  Entity makeInstance() {
    const Entity e = registry_.create();
    auto& instance = registry_.emplace<RenderingInstanceComponent>(e);
    instance.drawOrder = nextDrawOrder_++;
    return e;
  }

  /// Sort `RenderingInstanceComponent` storage by ascending `drawOrder`,
  /// matching `RenderingContext::instantiateRenderTreeWithPrecomputedTree`.
  void sortByDrawOrder() {
    registry_.sort<RenderingInstanceComponent>(
        [](const RenderingInstanceComponent& lhs, const RenderingInstanceComponent& rhs) {
          return lhs.drawOrder < rhs.drawOrder;
        });
  }

  /// Sort the registry into real draw order and run `bucketer.reconcile`.
  void reconcileInDrawOrder(ComplexityBucketer& bucketer) {
    sortByDrawOrder();
    bucketer.reconcile(registry_);
  }

  /// Set `subtreeInfo.lastRenderedEntity` on an entity so the cost walker knows
  /// how far to advance the view when treating this entity as a subtree root.
  void setSubtreeEnd(Entity root, Entity end) {
    auto& inst = registry_.get<RenderingInstanceComponent>(root);
    SubtreeInfo info;
    info.lastRenderedEntity = end;
    inst.subtreeInfo = info;
  }

  /// Count how many `CompositorHintComponent` entries of the given source are
  /// attached to @p entity. Used to assert hint lifecycle.
  size_t countHints(Entity entity, HintSource source) const {
    const auto* component = registry_.try_get<CompositorHintComponent>(entity);
    if (component == nullptr) {
      return 0;
    }
    size_t count = 0;
    for (const auto& entry : component->entries) {
      if (entry.source == source) {
        ++count;
      }
    }
    return count;
  }

  Registry registry_;
  int nextDrawOrder_ = 0;
};

}  // namespace

TEST_F(ComplexityBucketerTest, EmptyRegistryProducesNothing) {
  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().entitiesEvaluated, 0u);
  EXPECT_EQ(bucketer.stats().candidatesConsidered, 0u);
  EXPECT_EQ(bucketer.stats().bucketsPublished, 0u);
  EXPECT_EQ(bucketer.stats().bucketsActive, 0u);
}

TEST_F(ComplexityBucketerTest, RootOnlyProducesNoBuckets) {
  // Only the root exists; no children to bucket.
  const Entity root = makeInstance();
  static_cast<void>(root);

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().entitiesEvaluated, 1u) << "root is visited but not a candidate";
  EXPECT_EQ(bucketer.stats().candidatesConsidered, 0u);
  EXPECT_EQ(bucketer.stats().bucketsPublished, 0u);
}

TEST_F(ComplexityBucketerTest, FlatChildrenWithinBudgetAllBucketed) {
  // root with 3 leaf children. Budget = K(4) - reserved(1) = 3.
  const Entity root = makeInstance();
  const Entity c1 = makeInstance();
  const Entity c2 = makeInstance();
  const Entity c3 = makeInstance();
  setSubtreeEnd(root, c3);

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().candidatesConsidered, 3u);
  EXPECT_EQ(bucketer.stats().bucketsPublished, 3u);
  EXPECT_EQ(bucketer.stats().bucketsActive, 3u);
  EXPECT_EQ(countHints(c1, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c2, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c3, HintSource::ComplexityBucket), 1u);
}

TEST_F(ComplexityBucketerTest, BudgetCapClipsLowerRanked) {
  // 5 equal-cost children, but budget is only 3. The 3 earliest (by entity id
  // - ties broken ascending) win.
  const Entity root = makeInstance();
  const Entity c1 = makeInstance();
  const Entity c2 = makeInstance();
  const Entity c3 = makeInstance();
  const Entity c4 = makeInstance();
  const Entity c5 = makeInstance();
  setSubtreeEnd(root, c5);
  static_cast<void>(c4);

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().candidatesConsidered, 5u);
  EXPECT_EQ(bucketer.stats().bucketsPublished, 3u);

  EXPECT_EQ(countHints(c1, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c2, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c3, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c4, HintSource::ComplexityBucket), 0u) << "lower-ranked entity is evicted";
  EXPECT_EQ(countHints(c5, HintSource::ComplexityBucket), 0u);
}

TEST_F(ComplexityBucketerTest, FilterCostDominatesPlainChild) {
  // Two children: one with a filter, one plain. The filter child wins.
  // Budget = 1 (K=2, reserved=1).
  const Entity root = makeInstance();
  const Entity plain = makeInstance();
  const Entity filtered = makeInstance();
  setSubtreeEnd(root, filtered);

  // Attach a filter to the second child.
  auto& filteredInstance = registry_.get<RenderingInstanceComponent>(filtered);
  filteredInstance.resolvedFilter = components::ResolvedFilterEffect{std::vector<FilterEffect>{}};

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 2});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsPublished, 1u);
  EXPECT_EQ(countHints(filtered, HintSource::ComplexityBucket), 1u)
      << "filter penalty makes filtered subtree win";
  EXPECT_EQ(countHints(plain, HintSource::ComplexityBucket), 0u);
}

TEST_F(ComplexityBucketerTest, MaskAddsCostBelowFilter) {
  // Three children: plain, masked, filtered. Budget = 2 (K=3, reserved=1).
  // Expected: filtered > masked > plain (filterPenalty=16 > maskPenalty=8).
  const Entity root = makeInstance();
  const Entity plain = makeInstance();
  const Entity masked = makeInstance();
  const Entity filtered = makeInstance();
  setSubtreeEnd(root, filtered);

  auto& maskedInstance = registry_.get<RenderingInstanceComponent>(masked);
  maskedInstance.mask = components::ResolvedMask{ResolvedReference{EntityHandle()}, std::nullopt,
                                                 MaskContentUnits::Default};

  auto& filteredInstance = registry_.get<RenderingInstanceComponent>(filtered);
  filteredInstance.resolvedFilter = components::ResolvedFilterEffect{std::vector<FilterEffect>{}};

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 3});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsPublished, 2u);
  EXPECT_EQ(countHints(filtered, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(masked, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(plain, HintSource::ComplexityBucket), 0u)
      << "plain subtree loses to both filtered and masked";
}

TEST_F(ComplexityBucketerTest, ReconcileIsIdempotent) {
  // 3 children; first reconcile publishes 3. Second reconcile on unchanged
  // registry should publish 0 and drop 0.
  const Entity root = makeInstance();
  const Entity c1 = makeInstance();
  const Entity c2 = makeInstance();
  const Entity c3 = makeInstance();
  setSubtreeEnd(root, c3);

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);
  ASSERT_EQ(bucketer.stats().bucketsPublished, 3u);

  reconcileInDrawOrder(bucketer);
  EXPECT_EQ(bucketer.stats().bucketsPublished, 0u) << "steady state publishes nothing";
  EXPECT_EQ(bucketer.stats().bucketsDropped, 0u);
  EXPECT_EQ(bucketer.stats().bucketsActive, 3u);
  EXPECT_EQ(countHints(c1, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c2, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c3, HintSource::ComplexityBucket), 1u);
}

TEST_F(ComplexityBucketerTest, StaleHintDroppedWhenEntityDestroyed) {
  const Entity root = makeInstance();
  const Entity c1 = makeInstance();
  const Entity c2 = makeInstance();
  setSubtreeEnd(root, c2);

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);
  ASSERT_EQ(bucketer.stats().bucketsPublished, 2u);

  registry_.destroy(c1);
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsDropped, 1u)
      << "destroyed entity's hint is removed on reconcile";
  EXPECT_EQ(bucketer.stats().bucketsActive, 1u);
}

TEST_F(ComplexityBucketerTest, Deterministic) {
  // Three children with equal cost. Ties break by entity id ascending.
  // Running reconcile 10 times on an unchanged registry produces the same
  // winning set each run (no churn beyond the first pass).
  const Entity root = makeInstance();
  const Entity c1 = makeInstance();
  const Entity c2 = makeInstance();
  const Entity c3 = makeInstance();
  setSubtreeEnd(root, c3);

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);
  const auto after1 = std::vector<bool>{
      countHints(c1, HintSource::ComplexityBucket) == 1u,
      countHints(c2, HintSource::ComplexityBucket) == 1u,
      countHints(c3, HintSource::ComplexityBucket) == 1u,
  };

  for (int i = 0; i < 9; ++i) {
    reconcileInDrawOrder(bucketer);
  }

  EXPECT_EQ(countHints(c1, HintSource::ComplexityBucket) == 1u, after1[0]);
  EXPECT_EQ(countHints(c2, HintSource::ComplexityBucket) == 1u, after1[1]);
  EXPECT_EQ(countHints(c3, HintSource::ComplexityBucket) == 1u, after1[2]);
}

TEST_F(ComplexityBucketerTest, ReservedSlotsReduceBudget) {
  // 5 children; K=5, reserved=3 → budget=2. Top 2 by entity id win.
  const Entity root = makeInstance();
  const Entity c1 = makeInstance();
  const Entity c2 = makeInstance();
  const Entity c3 = makeInstance();
  const Entity c4 = makeInstance();
  const Entity c5 = makeInstance();
  setSubtreeEnd(root, c5);
  static_cast<void>(c1);
  static_cast<void>(c4);

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 5, .reservedSlots = 3});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsPublished, 2u);
  EXPECT_EQ(countHints(c1, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c2, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(c3, HintSource::ComplexityBucket), 0u);
}

// === Bucket boundary respect ================================================
// These tests document the v1 invariant: the bucketer never splits a
// clip-path / mask / filter / isolation group across buckets. v1 sidesteps
// the problem by limiting candidates to top-level root children (whose
// subtrees are atomic by construction). The tests below verify this holds
// even when the subtree *internally* contains compositing features - the
// whole subtree still goes in one bucket.
// ============================================================================

TEST_F(ComplexityBucketerTest, SubtreeWithInternalFilterStaysIntactInOneBucket) {
  // root with a child that has an internal filter. Since v1 only considers
  // top-level root children as candidates, the child with a filter is the
  // subtree root - it becomes one bucket, filter and all. The filter
  // doesn't split the subtree.
  const Entity root = makeInstance();
  const Entity child = makeInstance();
  setSubtreeEnd(root, child);

  // Attach a filter to the child (which IS the subtree root in this case).
  auto& childInstance = registry_.get<RenderingInstanceComponent>(child);
  childInstance.resolvedFilter = components::ResolvedFilterEffect{std::vector<FilterEffect>{}};

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 2});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsPublished, 1u);
  EXPECT_EQ(countHints(child, HintSource::ComplexityBucket), 1u)
      << "subtree with internal filter is bucketed atomically - filter stays with its subtree";
}

TEST_F(ComplexityBucketerTest, SubtreeWithInternalMaskStaysIntactInOneBucket) {
  const Entity root = makeInstance();
  const Entity child = makeInstance();
  setSubtreeEnd(root, child);

  auto& childInstance = registry_.get<RenderingInstanceComponent>(child);
  childInstance.mask = components::ResolvedMask{ResolvedReference{EntityHandle()}, std::nullopt,
                                                MaskContentUnits::Default};

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 2});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsPublished, 1u);
  EXPECT_EQ(countHints(child, HintSource::ComplexityBucket), 1u)
      << "subtree with internal mask is bucketed atomically";
}

TEST_F(ComplexityBucketerTest, SubtreeWithInternalIsolatedLayerStaysIntactInOneBucket) {
  // A child with `isolatedLayer = true` (opacity<1 / blend-mode / isolation)
  // is still a valid bucket candidate. The isolation boundary is the subtree
  // root, so the whole subtree ends up in one bucket. No splitting.
  const Entity root = makeInstance();
  const Entity child = makeInstance();
  setSubtreeEnd(root, child);

  auto& childInstance = registry_.get<RenderingInstanceComponent>(child);
  childInstance.isolatedLayer = true;

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 2});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsPublished, 1u);
  EXPECT_EQ(countHints(child, HintSource::ComplexityBucket), 1u);
}

TEST_F(ComplexityBucketerTest, MultipleTopLevelChildrenEachBucketedAtomically) {
  // Three top-level children, each with different compositing features.
  // They all become separate buckets; none is split.
  const Entity root = makeInstance();
  const Entity filtered = makeInstance();
  const Entity masked = makeInstance();
  const Entity isolated = makeInstance();
  setSubtreeEnd(root, isolated);

  auto& filteredInstance = registry_.get<RenderingInstanceComponent>(filtered);
  filteredInstance.resolvedFilter = components::ResolvedFilterEffect{std::vector<FilterEffect>{}};

  auto& maskedInstance = registry_.get<RenderingInstanceComponent>(masked);
  maskedInstance.mask = components::ResolvedMask{ResolvedReference{EntityHandle()}, std::nullopt,
                                                 MaskContentUnits::Default};

  auto& isolatedInstance = registry_.get<RenderingInstanceComponent>(isolated);
  isolatedInstance.isolatedLayer = true;

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 4});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().bucketsPublished, 3u);
  EXPECT_EQ(countHints(filtered, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(masked, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(isolated, HintSource::ComplexityBucket), 1u);
}

TEST_F(ComplexityBucketerTest, BudgetZeroProducesNothing) {
  // K=1, reserved=1 → budget=0. No buckets published even with candidates.
  const Entity root = makeInstance();
  const Entity c1 = makeInstance();
  const Entity c2 = makeInstance();
  setSubtreeEnd(root, c2);
  static_cast<void>(c1);

  ComplexityBucketer bucketer(ComplexityBucketerConfig{.targetBucketCount = 1, .reservedSlots = 1});
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(bucketer.stats().candidatesConsidered, 2u) << "candidates still evaluated";
  EXPECT_EQ(bucketer.stats().bucketsPublished, 0u) << "but zero published under zero budget";
}

TEST_F(ComplexityBucketerTest, ContentDrawnForAnElementIsNotBucketed) {
  // A masked leaf followed by its mask content, which is itself masked. The mask content is
  // instantiated after the leaf and reaches the frame only through it.
  const Entity root = makeInstance();
  const Entity host = makeInstance();
  const Entity maskContentFirst = makeInstance();
  const Entity maskContentLast = makeInstance();
  static_cast<void>(root);
  components::ResolvedMask mask;
  mask.subtreeInfo = SubtreeInfo{maskContentFirst, maskContentLast};
  registry_.get<RenderingInstanceComponent>(host).mask = mask;
  registry_.get<RenderingInstanceComponent>(maskContentLast).mask = components::ResolvedMask{};

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);

  EXPECT_EQ(countHints(host, HintSource::ComplexityBucket), 1u);
  EXPECT_EQ(countHints(maskContentFirst, HintSource::ComplexityBucket), 0u);
  EXPECT_EQ(countHints(maskContentLast, HintSource::ComplexityBucket), 0u);
}

TEST_F(ComplexityBucketerTest, SortedRegistrySubtreesWalkedInDrawOrder) {
  // Hand-built registry sorted by ascending `drawOrder`, matching a parsed document:
  //   root -> groupA (3 nodes: groupA, a1, a2) -> leafB (1 node) -> groupC (2 nodes: groupC, c1)
  const Entity root = makeInstance();
  const Entity groupA = makeInstance();
  const Entity a1 = makeInstance();
  const Entity a2 = makeInstance();
  const Entity leafB = makeInstance();
  const Entity groupC = makeInstance();
  const Entity c1 = makeInstance();
  setSubtreeEnd(root, c1);
  setSubtreeEnd(groupA, a2);
  setSubtreeEnd(groupC, c1);

  {
    ComplexityBucketer bucketer(
        ComplexityBucketerConfig{.targetBucketCount = 2, .reservedSlots = 1, .minCostToBucket = 1});
    reconcileInDrawOrder(bucketer);

    EXPECT_EQ(bucketer.stats().entitiesEvaluated, 7u);
    EXPECT_EQ(bucketer.stats().candidatesConsidered, 3u);
    EXPECT_EQ(bucketer.stats().bucketsPublished, 1u);
    EXPECT_EQ(countHints(groupA, HintSource::ComplexityBucket), 1u)
        << "groupA has the highest subtree cost (3) and must win over groupC (2) and leafB (1)";
    EXPECT_EQ(countHints(leafB, HintSource::ComplexityBucket), 0u);
    EXPECT_EQ(countHints(groupC, HintSource::ComplexityBucket), 0u);
    EXPECT_EQ(countHints(root, HintSource::ComplexityBucket), 0u);
    EXPECT_EQ(countHints(a1, HintSource::ComplexityBucket), 0u);
    EXPECT_EQ(countHints(a2, HintSource::ComplexityBucket), 0u);
    EXPECT_EQ(countHints(c1, HintSource::ComplexityBucket), 0u);
  }

  {
    ComplexityBucketer bucketer(
        ComplexityBucketerConfig{.targetBucketCount = 4, .reservedSlots = 1, .minCostToBucket = 2});
    reconcileInDrawOrder(bucketer);

    EXPECT_EQ(bucketer.stats().entitiesEvaluated, 7u);
    EXPECT_EQ(bucketer.stats().candidatesConsidered, 2u);
    EXPECT_EQ(bucketer.stats().bucketsPublished, 2u);
    EXPECT_EQ(countHints(groupA, HintSource::ComplexityBucket), 1u);
    EXPECT_EQ(countHints(groupC, HintSource::ComplexityBucket), 1u);
    EXPECT_EQ(countHints(leafB, HintSource::ComplexityBucket), 0u)
        << "cheap leaf below minCostToBucket stays unbucketed";
  }
}

TEST(ComplexityBucketerDocumentTest, ParsedDocumentBucketsTopLevelSubtreesInDrawOrder) {
  // Includes a plain (non-isolated) `<g id="wrapper">` containing an isolated subtree `#groupA`
  // (4 rendered instances) alongside top-level isolated `#groupB` (2 rendered instances). The
  // plain wrapper must never be emitted as a candidate alongside its descendants, while `#groupA`
  // and `#groupB` are discovered and costed strictly over their own subtrees in draw order.
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="bg" width="100" height="100" fill="#eee"/>
      <g id="wrapper">
        <g id="groupA" style="isolation: isolate">
          <rect id="a1" x="0" y="0" width="10" height="10" fill="red"/>
          <rect id="a2" x="10" y="0" width="10" height="10" fill="green"/>
          <rect id="a3" x="20" y="0" width="10" height="10" fill="blue"/>
        </g>
      </g>
      <g id="groupB" style="isolation: isolate">
        <rect id="b1" x="0" y="20" width="10" height="10" fill="orange"/>
      </g>
      <rect id="tail" x="0" y="40" width="10" height="10" fill="black"/>
    </svg>)svg";

  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(kSvg, warnings);
  ASSERT_FALSE(parsed.hasError()) << parsed.error();
  SVGDocument document = std::move(parsed.result());
  RendererUtils::prepareDocumentForRendering(document, /*verbose=*/false, warnings);

  Registry& registry = document.registry();
  const auto entityOf = [&](const char* selector) {
    auto element = document.querySelector(selector);
    EXPECT_TRUE(element.has_value()) << selector;
    return element ? element->entityHandle().entity() : Entity(entt::null);
  };
  const auto countBucketHints = [&](Entity entity) {
    const auto* hints = registry.try_get<CompositorHintComponent>(entity);
    if (hints == nullptr) {
      return size_t{0};
    }
    size_t count = 0;
    for (const auto& entry : hints->entries) {
      if (entry.source == HintSource::ComplexityBucket) {
        ++count;
      }
    }
    return count;
  };

  const Entity svgRoot = document.svgElement().entityHandle().entity();
  const Entity bg = entityOf("#bg");
  const Entity wrapper = entityOf("#wrapper");
  const Entity groupA = entityOf("#groupA");
  const Entity a1 = entityOf("#a1");
  const Entity groupB = entityOf("#groupB");
  const Entity b1 = entityOf("#b1");
  const Entity tail = entityOf("#tail");

  // Candidates in draw order: #bg (cost 1), #groupA (cost 4), #groupB (cost 2), #tail (cost 1).
  // Plain #wrapper is skipped so it cannot overlap #groupA even at minCostToBucket = 1.
  {
    ComplexityBucketer bucketer(
        ComplexityBucketerConfig{.targetBucketCount = 5, .reservedSlots = 1, .minCostToBucket = 1});
    bucketer.reconcile(registry);

    EXPECT_EQ(bucketer.stats().candidatesConsidered, 4u);
    EXPECT_EQ(bucketer.stats().bucketsPublished, 4u);
    EXPECT_EQ(countBucketHints(wrapper), 0u)
        << "non-isolated container must not be emitted alongside its descendants";
    EXPECT_EQ(countBucketHints(groupA), 1u);
    EXPECT_EQ(countBucketHints(groupB), 1u);
    EXPECT_EQ(countBucketHints(bg), 1u);
    EXPECT_EQ(countBucketHints(tail), 1u);
    EXPECT_EQ(countBucketHints(svgRoot), 0u);
    EXPECT_EQ(countBucketHints(a1), 0u);
    EXPECT_EQ(countBucketHints(b1), 0u);
  }

  // With minCostToBucket = 2 and budget = 2, only #groupA (cost 4) and #groupB (cost 2) qualify.
  {
    ComplexityBucketer bucketer(
        ComplexityBucketerConfig{.targetBucketCount = 3, .reservedSlots = 1, .minCostToBucket = 2});
    bucketer.reconcile(registry);

    EXPECT_EQ(bucketer.stats().candidatesConsidered, 2u);
    EXPECT_EQ(bucketer.stats().bucketsPublished, 2u);
    EXPECT_EQ(countBucketHints(groupA), 1u);
    EXPECT_EQ(countBucketHints(groupB), 1u);
    EXPECT_EQ(countBucketHints(wrapper), 0u);
    EXPECT_EQ(countBucketHints(svgRoot), 0u);
    EXPECT_EQ(countBucketHints(bg), 0u);
    EXPECT_EQ(countBucketHints(a1), 0u);
    EXPECT_EQ(countBucketHints(b1), 0u);
    EXPECT_EQ(countBucketHints(tail), 0u);
  }

  // With budget = 1, #groupA (cost 4) must strictly beat #groupB (cost 2).
  {
    ComplexityBucketer bucketer(
        ComplexityBucketerConfig{.targetBucketCount = 2, .reservedSlots = 1, .minCostToBucket = 2});
    bucketer.reconcile(registry);

    EXPECT_EQ(bucketer.stats().candidatesConsidered, 2u);
    EXPECT_EQ(bucketer.stats().bucketsPublished, 1u);
    EXPECT_EQ(countBucketHints(groupA), 1u);
    EXPECT_EQ(countBucketHints(groupB), 0u);
    EXPECT_EQ(countBucketHints(wrapper), 0u);
    EXPECT_EQ(countBucketHints(svgRoot), 0u);
    EXPECT_EQ(countBucketHints(bg), 0u);
    EXPECT_EQ(countBucketHints(tail), 0u);
  }
}

TEST_F(ComplexityBucketerTest, RootWithCompositingContextProducesNoChildBuckets) {
  // When the document root itself establishes an isolated/clipped/masked/filtered compositing
  // group (e.g. `<svg style="opacity: 0.5">`), bucketing top-level children would either double-
  // paint them over the promoted root layer or split the root's inline compositing group.
  const Entity root = makeInstance();
  const Entity filteredChild = makeInstance();
  const Entity maskedChild = makeInstance();
  setSubtreeEnd(root, maskedChild);

  registry_.get<RenderingInstanceComponent>(filteredChild).resolvedFilter =
      components::ResolvedFilterEffect{std::vector<FilterEffect>{}};
  registry_.get<RenderingInstanceComponent>(maskedChild).mask = components::ResolvedMask{
      ResolvedReference{EntityHandle()}, std::nullopt, MaskContentUnits::Default};

  ComplexityBucketer bucketer;
  reconcileInDrawOrder(bucketer);
  ASSERT_EQ(bucketer.stats().bucketsActive, 2u);

  // Turning the root into an isolated layer (e.g. root opacity < 1) must drop all child buckets.
  registry_.get<RenderingInstanceComponent>(root).isolatedLayer = true;
  reconcileInDrawOrder(bucketer);

  EXPECT_THAT(
      bucketer.stats(),
      testing::AllOf(
          testing::Field("candidatesConsidered", &ComplexityBucketerStats::candidatesConsidered,
                         0u),
          testing::Field("bucketsPublished", &ComplexityBucketerStats::bucketsPublished, 0u),
          testing::Field("bucketsDropped", &ComplexityBucketerStats::bucketsDropped, 2u),
          testing::Field("bucketsActive", &ComplexityBucketerStats::bucketsActive, 0u)));
  EXPECT_EQ(countHints(filteredChild, HintSource::ComplexityBucket), 0u);
  EXPECT_EQ(countHints(maskedChild, HintSource::ComplexityBucket), 0u);
}

}  // namespace donner::svg::compositor
