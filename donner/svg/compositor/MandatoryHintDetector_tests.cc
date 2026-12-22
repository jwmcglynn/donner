#include "donner/svg/compositor/MandatoryHintDetector.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/compositor/CompositorHintComponent.h"

namespace donner::svg::compositor {

namespace {

using components::RenderingInstanceComponent;

auto HintEntryIs(HintSource source, uint16_t weight) {
  return testing::AllOf(testing::Field("source", &HintEntry::source, source),
                        testing::Field("weight", &HintEntry::weight, weight));
}

}  // namespace

namespace {

/// Create an entity with `TreeComponent` parent @p parent. Uses the public
/// TreeComponent constructor with a dummy tag name - tests don't care about
/// names, just the tree structure.
Entity makeTreeEntity(Registry& registry, Entity parent) {
  const Entity e = registry.create();
  registry.emplace<donner::components::TreeComponent>(e, xml::XMLQualifiedNameRef("test"));
  if (parent != entt::null) {
    registry.get<donner::components::TreeComponent>(parent).appendChild(registry, e);
  }
  return e;
}

}  // namespace

TEST(MandatoryHintDetectorTest, EmptyRegistryProducesNoHints) {
  Registry registry;
  MandatoryHintDetector detector;

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 0u);
  EXPECT_EQ(detector.stats().hintsPublished, 0u);
  EXPECT_EQ(detector.stats().hintsDropped, 0u);
  EXPECT_EQ(detector.stats().hintsActive, 0u);
}

TEST(MandatoryHintDetectorTest, EntityWithClipPathAncestorSkippedForSafety) {
  // `<g clip-path="..."> <rect opacity="0.5"/> </g>`
  // The rect qualifies (opacity < 1 → isolatedLayer) but extracting it into
  // its own cached layer would lose the ancestor clip context. Skip
  // auto-promotion; the inline `pushClip` path renders correctly.
  Registry registry;
  MandatoryHintDetector detector;

  const Entity parent = makeTreeEntity(registry, entt::null);
  auto& parentInstance = registry.emplace<RenderingInstanceComponent>(parent);
  parentInstance.clipPath = components::ResolvedClipPath{};

  const Entity child = makeTreeEntity(registry, parent);
  auto& childInstance = registry.emplace<RenderingInstanceComponent>(child);
  childInstance.isolatedLayer = true;  // opacity < 1 signal

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 2u);
  EXPECT_EQ(detector.stats().hintsPublished, 0u)
      << "child with qualifying signal must NOT be auto-promoted because its ancestor clip-path "
         "would be lost";
  EXPECT_EQ(detector.stats().hintsActive, 0u);
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(child));
}

TEST(MandatoryHintDetectorTest, QualifyingEntityWithoutAncestorCompositingStillPromotes) {
  // Same shape as above but the parent has no clip-path - the child should
  // still auto-promote. Verifies the ancestor check doesn't over-suppress.
  Registry registry;
  MandatoryHintDetector detector;

  const Entity parent = makeTreeEntity(registry, entt::null);
  registry.emplace<RenderingInstanceComponent>(parent);  // plain parent

  const Entity child = makeTreeEntity(registry, parent);
  auto& childInstance = registry.emplace<RenderingInstanceComponent>(child);
  childInstance.isolatedLayer = true;

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().hintsPublished, 1u) << "child should promote when ancestor is clean";
  EXPECT_TRUE(registry.all_of<CompositorHintComponent>(child));
}

TEST(MandatoryHintDetectorTest, NonQualifyingEntityGetsNoHint) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  registry.emplace<RenderingInstanceComponent>(entity);  // all defaults - nothing qualifies.

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 1u);
  EXPECT_EQ(detector.stats().hintsPublished, 0u) << "no qualifying signal, no hint";
  EXPECT_EQ(detector.stats().hintsDropped, 0u);
  EXPECT_EQ(detector.stats().hintsActive, 0u);
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(entity))
      << "non-qualifying entity must not receive a CompositorHintComponent";
}

TEST(MandatoryHintDetectorTest, IsolatedLayerQualifies) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.isolatedLayer = true;

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 1u);
  EXPECT_EQ(detector.stats().hintsPublished, 1u);
  EXPECT_EQ(detector.stats().hintsDropped, 0u);
  EXPECT_EQ(detector.stats().hintsActive, 1u);

  ASSERT_TRUE(registry.all_of<CompositorHintComponent>(entity));
  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)))
      << "Mandatory hints use the infinite-weight sentinel";
}

TEST(MandatoryHintDetectorTest, ResolvedFilterQualifies) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  // A default-constructed empty vector still makes the optional engaged,
  // which is what the detector checks.
  instance.resolvedFilter.emplace(std::vector<FilterEffect>{});

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 1u);
  EXPECT_EQ(detector.stats().hintsPublished, 1u);
  EXPECT_EQ(detector.stats().hintsActive, 1u);

  ASSERT_TRUE(registry.all_of<CompositorHintComponent>(entity));
  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)));
}

TEST(MandatoryHintDetectorTest, MaskQualifies) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.mask = components::ResolvedMask{ResolvedReference{EntityHandle()}, std::nullopt,
                                           MaskContentUnits::Default};

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 1u);
  EXPECT_EQ(detector.stats().hintsPublished, 1u);
  EXPECT_EQ(detector.stats().hintsActive, 1u);

  ASSERT_TRUE(registry.all_of<CompositorHintComponent>(entity));
  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)));
}

TEST(MandatoryHintDetectorTest, FilterOnlyScopePublishesForFilterSignal) {
  Registry registry;
  MandatoryHintDetector detector(MandatoryHintScope::FilterOnly);

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.resolvedFilter.emplace(std::vector<FilterEffect>{});

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().hintsPublished, 1u);
  EXPECT_EQ(detector.stats().hintsActive, 1u);
  ASSERT_TRUE(registry.all_of<CompositorHintComponent>(entity));
  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)));
}

TEST(MandatoryHintDetectorTest, FilterOnlyScopeIgnoresIsolationAndMaskSignals) {
  Registry registry;
  MandatoryHintDetector detector(MandatoryHintScope::FilterOnly);

  const Entity isolated = registry.create();
  registry.emplace<RenderingInstanceComponent>(isolated).isolatedLayer = true;

  const Entity masked = registry.create();
  registry.emplace<RenderingInstanceComponent>(masked).mask = components::ResolvedMask{
      ResolvedReference{EntityHandle()}, std::nullopt, MaskContentUnits::Default};

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 2u);
  EXPECT_EQ(detector.stats().hintsPublished, 0u)
      << "FilterOnly scope must leave opacity/blend isolation and masks to the driver's inline "
         "isolation path";
  EXPECT_EQ(detector.stats().hintsActive, 0u);
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(isolated));
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(masked));
}

TEST(MandatoryHintDetectorTest, FilterOnlyScopeSkipsFilterUnderInlineIsolationAncestor) {
  // `<g opacity="0.5"> <rect filter="..."/> </g>` under FilterOnly: the group
  // stays inline (isolation is out of scope), so promoting the child filter
  // would split the group's isolation - trailing in-group content re-enters
  // at full alpha and the tile blit resets paint. The child must render
  // inline instead.
  Registry registry;
  MandatoryHintDetector detector(MandatoryHintScope::FilterOnly);

  const Entity group = makeTreeEntity(registry, entt::null);
  registry.emplace<RenderingInstanceComponent>(group).isolatedLayer = true;

  const Entity filtered = makeTreeEntity(registry, group);
  registry.emplace<RenderingInstanceComponent>(filtered).resolvedFilter.emplace(
      std::vector<FilterEffect>{});

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().hintsPublished, 0u)
      << "A filter under an inline isolation ancestor must not be extracted in FilterOnly scope";
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(filtered));

  // Under the default All scope, only the isolation ancestor promotes; promoting
  // the child too would composite the filtered subtree a second time outside the
  // ancestor group.
  MandatoryHintDetector allScopeDetector;
  allScopeDetector.reconcile(registry);
  EXPECT_TRUE(registry.all_of<CompositorHintComponent>(group));
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(filtered));
  EXPECT_EQ(allScopeDetector.stats().hintsPublished, 1u);
}

TEST(MandatoryHintDetectorTest, ReconcileIsIdempotent) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.isolatedLayer = true;

  detector.reconcile(registry);
  ASSERT_EQ(detector.stats().hintsPublished, 1u);
  ASSERT_EQ(detector.stats().hintsActive, 1u);
  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)));

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 1u);
  EXPECT_EQ(detector.stats().hintsPublished, 0u) << "no churn on unchanged registry";
  EXPECT_EQ(detector.stats().hintsDropped, 0u);
  EXPECT_EQ(detector.stats().hintsActive, 1u);

  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)))
      << "idempotent reconcile must not duplicate hint entries";
}

TEST(MandatoryHintDetectorTest, DemoteWhenSignalClears) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.isolatedLayer = true;

  detector.reconcile(registry);
  ASSERT_TRUE(registry.all_of<CompositorHintComponent>(entity));
  ASSERT_EQ(detector.stats().hintsActive, 1u);

  // Clear the signal and reconcile again.
  registry.get<RenderingInstanceComponent>(entity).isolatedLayer = false;
  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 1u);
  EXPECT_EQ(detector.stats().hintsPublished, 0u);
  EXPECT_EQ(detector.stats().hintsDropped, 1u);
  EXPECT_EQ(detector.stats().hintsActive, 0u);
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(entity))
      << "demoted entity should have its CompositorHintComponent removed entirely";
}

TEST(MandatoryHintDetectorTest, MoveConstructPreservesHint) {
  Registry registry;
  MandatoryHintDetector source;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.isolatedLayer = true;

  source.reconcile(registry);
  ASSERT_TRUE(registry.all_of<CompositorHintComponent>(entity));
  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)));

  MandatoryHintDetector moved(std::move(source));

  EXPECT_EQ(moved.stats().hintsActive, 1u)
      << "stats should be carried across the move (same snapshot)";

  // The hint entry must remain attached to the entity.
  EXPECT_TRUE(registry.all_of<CompositorHintComponent>(entity))
      << "the hint should survive the move";
  EXPECT_THAT(registry.get<CompositorHintComponent>(entity).entries,
              testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)))
      << "exactly one hint entry still present after move";

  // A reconcile on the moved-from detector should see an empty internal map,
  // re-publish the hint from scratch - but because the moved-to detector still
  // holds the active ScopedCompositorHint, publishing from the moved-from
  // detector would add a second entry. The real invariant we care about is
  // that the moved-from detector has an empty hints_ map. We can verify that
  // by running reconcile against a registry with no qualifying entities: no
  // drops should occur.
  Registry emptyRegistry;
  source.reconcile(emptyRegistry);            // NOLINT(bugprone-use-after-move)
  EXPECT_EQ(source.stats().hintsDropped, 0u)  // NOLINT(bugprone-use-after-move)
      << "moved-from detector's hints_ map must be empty - no hints to drop";
  EXPECT_EQ(source.stats().hintsActive, 0u);  // NOLINT(bugprone-use-after-move)
}

TEST(MandatoryHintDetectorTest, EntityDestroyedBetweenReconciles) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.isolatedLayer = true;

  detector.reconcile(registry);
  ASSERT_EQ(detector.stats().hintsActive, 1u);

  registry.destroy(entity);

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 0u)
      << "destroyed entity is no longer in the RenderingInstanceComponent view";
  EXPECT_EQ(detector.stats().hintsPublished, 0u);
  EXPECT_EQ(detector.stats().hintsDropped, 1u);
  EXPECT_EQ(detector.stats().hintsActive, 0u);
}

TEST(MandatoryHintDetectorTest, MultipleSignalsOnSameEntityProduceOneHint) {
  Registry registry;
  MandatoryHintDetector detector;

  const Entity entity = registry.create();
  auto& instance = registry.emplace<RenderingInstanceComponent>(entity);
  instance.isolatedLayer = true;
  instance.resolvedFilter.emplace(std::vector<FilterEffect>{});

  detector.reconcile(registry);

  EXPECT_EQ(detector.stats().candidatesEvaluated, 1u);
  EXPECT_EQ(detector.stats().hintsPublished, 1u)
      << "one entity, one hint regardless of signal count";
  EXPECT_EQ(detector.stats().hintsActive, 1u);

  const auto& component = registry.get<CompositorHintComponent>(entity);
  EXPECT_THAT(component.entries, testing::ElementsAre(HintEntryIs(HintSource::Mandatory, 0xFFFF)))
      << "multiple qualifying signals must still produce only a single Mandatory entry";
}

TEST(MandatoryHintDetectorTest, ContentDrawnForAnElementIsNotPromoted) {
  // A masked element whose mask content is itself masked. The mask content is a rendering
  // instance of its own, but it reaches the frame only through the element it masks: a layer of
  // its own would be composed onto the frame as document content.
  Registry registry;
  MandatoryHintDetector detector;

  const Entity host = makeTreeEntity(registry, entt::null);
  const Entity maskContentFirst = makeTreeEntity(registry, entt::null);
  const Entity maskContentLast = makeTreeEntity(registry, entt::null);
  int drawOrder = 0;
  for (const Entity entity : {host, maskContentFirst, maskContentLast}) {
    registry.emplace<RenderingInstanceComponent>(entity).drawOrder = drawOrder++;
  }
  components::ResolvedMask mask;
  mask.subtreeInfo = components::SubtreeInfo{maskContentFirst, maskContentLast};
  registry.get<RenderingInstanceComponent>(host).mask = mask;
  registry.get<RenderingInstanceComponent>(maskContentLast).mask = components::ResolvedMask{};
  registry.get<RenderingInstanceComponent>(maskContentFirst).isolatedLayer = true;

  detector.reconcile(registry);

  EXPECT_TRUE(registry.all_of<CompositorHintComponent>(host));
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(maskContentFirst));
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(maskContentLast));
  EXPECT_EQ(detector.stats().hintsPublished, 1u);
}

TEST(MandatoryHintDetectorTest, AllScopeSkipsQualifyingDescendantsUnderIsolatedAncestor) {
  // An ancestor with `isolatedLayer` (e.g. `<svg style="opacity: 0.5">` or `<g opacity="0.5">`)
  // rasterizes its entire subtree in one `drawEntityRange` pass. Promoting qualifying descendants
  // (`clip-path` -> `isolatedLayer`, `mask`, or `filter`) into their own layers would composite
  // them a second time on top of the ancestor layer without the ancestor's opacity or blend mode.
  Registry registry;
  MandatoryHintDetector detector(MandatoryHintScope::All);

  const Entity isolatedRoot = makeTreeEntity(registry, entt::null);
  registry.emplace<RenderingInstanceComponent>(isolatedRoot).isolatedLayer = true;

  const Entity clippedChild = makeTreeEntity(registry, isolatedRoot);
  auto& clippedInstance = registry.emplace<RenderingInstanceComponent>(clippedChild);
  clippedInstance.isolatedLayer = true;
  clippedInstance.clipPath = components::ResolvedClipPath{};

  const Entity maskedChild = makeTreeEntity(registry, isolatedRoot);
  auto& maskedInstance = registry.emplace<RenderingInstanceComponent>(maskedChild);
  maskedInstance.isolatedLayer = true;
  maskedInstance.mask = components::ResolvedMask{ResolvedReference{EntityHandle()}, std::nullopt,
                                                 MaskContentUnits::Default};

  const Entity filteredChild = makeTreeEntity(registry, isolatedRoot);
  auto& filteredInstance = registry.emplace<RenderingInstanceComponent>(filteredChild);
  filteredInstance.isolatedLayer = true;
  filteredInstance.resolvedFilter.emplace(std::vector<FilterEffect>{});

  detector.reconcile(registry);

  EXPECT_TRUE(registry.all_of<CompositorHintComponent>(isolatedRoot));
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(clippedChild));
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(maskedChild));
  EXPECT_FALSE(registry.all_of<CompositorHintComponent>(filteredChild));
  EXPECT_THAT(detector.stats(),
              testing::AllOf(
                  testing::Field("hintsPublished", &MandatoryHintDetectorStats::hintsPublished, 1u),
                  testing::Field("hintsActive", &MandatoryHintDetectorStats::hintsActive, 1u)));
}

}  // namespace donner::svg::compositor
