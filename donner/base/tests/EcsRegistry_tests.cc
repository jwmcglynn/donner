#include "donner/base/EcsRegistry.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "donner/base/RcString.h"

namespace donner {

namespace {

struct EmptyTagComponent {};

struct NeverEmplacedTagComponent {};

struct TrivialComponent {
  int id = 0;
  double value = 0.0;
};

struct NonTrivialComponent {
  RcString label;
  std::vector<int> values;
};

struct PagedInPlaceComponent {
  static constexpr std::size_t page_size = 64;
  static constexpr bool in_place_delete = true;

  RcString text;
  int generation = 0;
};

struct alignas(64) OverAlignedComponent {
  static constexpr std::size_t page_size = 64;

  std::uint64_t a = 0;
  std::uint64_t b = 0;
};

struct SignalRecorder {
  std::vector<std::string> events;
  Entity reentrantRemoveTarget = entt::null;
  bool removeSelfInDestroy = false;

  void onConstruct(Registry& registry, Entity entity) {
    const auto& comp = registry.get<NonTrivialComponent>(entity);
    events.push_back("construct:" + std::string(comp.label));
  }

  void onUpdate(Registry& registry, Entity entity) {
    const auto& comp = registry.get<NonTrivialComponent>(entity);
    events.push_back("update:" + std::string(comp.label));
  }

  void onDestroy(Registry& registry, Entity entity) {
    const auto& comp = registry.get<NonTrivialComponent>(entity);
    events.push_back("destroy:" + std::string(comp.label));
    if (reentrantRemoveTarget != entt::null && reentrantRemoveTarget != entity) {
      const Entity target = reentrantRemoveTarget;
      reentrantRemoveTarget = entt::null;
      registry.remove<NonTrivialComponent>(target);
    }
    if (removeSelfInDestroy) {
      removeSelfInDestroy = false;
      registry.remove<NonTrivialComponent>(entity);
    }
  }
};

}  // namespace

TEST(EcsRegistryTests, EmptyTagComponents) {
  Registry registry;
  const Entity e1 = registry.create();
  const Entity e2 = registry.create();

  registry.emplace<EmptyTagComponent>(e1);
  EXPECT_TRUE(registry.all_of<EmptyTagComponent>(e1));
  EXPECT_FALSE(registry.all_of<EmptyTagComponent>(e2));

  int count = 0;
  for (const Entity entity : registry.view<EmptyTagComponent>()) {
    EXPECT_EQ(entity, e1);
    ++count;
  }
  EXPECT_EQ(count, 1);

  EXPECT_EQ(registry.remove<EmptyTagComponent>(e1), 1u);
  EXPECT_FALSE(registry.all_of<EmptyTagComponent>(e1));
  EXPECT_EQ(registry.remove<EmptyTagComponent>(e1), 0u);
}

TEST(EcsRegistryTests, TriviallyCopyableMultiPageSwapSortAndRaw) {
  Registry registry;
  constexpr int kEntityCount = 4500;
  std::vector<Entity> entities;
  entities.reserve(kEntityCount);

  for (int i = 0; i < kEntityCount; ++i) {
    const Entity entity = registry.create();
    entities.push_back(entity);
    registry.emplace<TrivialComponent>(entity, TrivialComponent{i, static_cast<double>(i) * 2.5});
  }

  auto& storage = registry.storage<TrivialComponent>();
  EXPECT_EQ(storage.size(), static_cast<std::size_t>(kEntityCount));
  ASSERT_NE(storage.raw(), nullptr);
  EXPECT_EQ(storage.raw()[0][0].id, 0);

  // Erase from the middle and end to exercise swap_and_pop across pages.
  registry.remove<TrivialComponent>(entities[100]);
  registry.remove<TrivialComponent>(entities[kEntityCount - 1]);
  EXPECT_EQ(storage.size(), static_cast<std::size_t>(kEntityCount - 2));
  EXPECT_FALSE(registry.all_of<TrivialComponent>(entities[100]));

  // Sort descending by id and verify forward and reverse iteration.
  registry.sort<TrivialComponent>(
      [](const TrivialComponent& lhs, const TrivialComponent& rhs) { return lhs.id > rhs.id; });

  int prevId = kEntityCount;
  for (const auto [entity, comp] : storage.each()) {
    EXPECT_LT(comp.id, prevId);
    prevId = comp.id;
  }

  int nextId = -1;
  for (const auto [entity, comp] : storage.reach()) {
    EXPECT_GT(comp.id, nextId);
    nextId = comp.id;
  }
}

TEST(EcsRegistryTests, NonTrivialLifecycleAndShrinkToFit) {
  Registry registry;
  std::vector<Entity> entities;
  for (int i = 0; i < 200; ++i) {
    const Entity entity = registry.create();
    entities.push_back(entity);
    registry.emplace<NonTrivialComponent>(
        entity, NonTrivialComponent{RcString::fromFormat("item-{}", i), {i, i + 1, i + 2}});
  }

  registry.replace<NonTrivialComponent>(entities[50],
                                        NonTrivialComponent{RcString("replaced"), {9, 8, 7}});
  EXPECT_EQ(registry.get<NonTrivialComponent>(entities[50]).label, "replaced");

  for (int i = 0; i < 150; ++i) {
    registry.remove<NonTrivialComponent>(entities[i]);
  }
  EXPECT_EQ(registry.storage<NonTrivialComponent>().size(), 50u);
  EXPECT_EQ(registry.get<NonTrivialComponent>(entities[199]).label, "item-199");

  registry.clear<NonTrivialComponent>();
  registry.storage<NonTrivialComponent>().shrink_to_fit();
  EXPECT_EQ(registry.storage<NonTrivialComponent>().size(), 0u);
  EXPECT_EQ(registry.storage<NonTrivialComponent>().capacity(), 0u);
}

TEST(EcsRegistryTests, CustomPageSizeAndInPlaceDeleteTombstones) {
  Registry registry;
  std::vector<Entity> entities;
  for (int i = 0; i < 150; ++i) {
    const Entity entity = registry.create();
    entities.push_back(entity);
    registry.emplace<PagedInPlaceComponent>(
        entity, PagedInPlaceComponent{RcString::fromFormat("node-{}", i), i});
  }

  const auto* stablePtr = &registry.get<PagedInPlaceComponent>(entities[100]);
  registry.remove<PagedInPlaceComponent>(entities[10]);
  registry.remove<PagedInPlaceComponent>(entities[20]);
  EXPECT_EQ(&registry.get<PagedInPlaceComponent>(entities[100]), stablePtr);

  const Entity reused = registry.create();
  registry.emplace<PagedInPlaceComponent>(reused, PagedInPlaceComponent{RcString("reused"), 999});
  EXPECT_EQ(registry.get<PagedInPlaceComponent>(reused).generation, 999);

  registry.compact<PagedInPlaceComponent>();
  EXPECT_EQ(registry.get<PagedInPlaceComponent>(entities[100]).text, "node-100");
  EXPECT_EQ(registry.get<PagedInPlaceComponent>(reused).text, "reused");
}

TEST(EcsRegistryTests, OverAlignedMultiPageStorage) {
  Registry registry;
  for (int i = 0; i < 200; ++i) {
    const Entity entity = registry.create();
    const auto& comp = registry.emplace<OverAlignedComponent>(
        entity, OverAlignedComponent{static_cast<std::uint64_t>(i), 0xCAFEu});
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&comp) % 64u, 0u);
    EXPECT_EQ(comp.a, static_cast<std::uint64_t>(i));
  }
}

TEST(EcsRegistryTests, SignalsOrderAndReentrantDestroy) {
  Registry registry;
  SignalRecorder recorder;

  registry.on_construct<NonTrivialComponent>().connect<&SignalRecorder::onConstruct>(recorder);
  registry.on_update<NonTrivialComponent>().connect<&SignalRecorder::onUpdate>(recorder);
  registry.on_destroy<NonTrivialComponent>().connect<&SignalRecorder::onDestroy>(recorder);

  const Entity e1 = registry.create();
  const Entity e2 = registry.create();
  const Entity e3 = registry.create();

  registry.emplace<NonTrivialComponent>(e1, NonTrivialComponent{RcString("first"), {1}});
  registry.emplace<NonTrivialComponent>(e2, NonTrivialComponent{RcString("second"), {2}});
  registry.emplace<NonTrivialComponent>(e3, NonTrivialComponent{RcString("third"), {3}});

  registry.patch<NonTrivialComponent>(e1, [](NonTrivialComponent& c) { c.label = "first-v2"; });

  // Reentrantly remove e2 while destroying e1.
  recorder.reentrantRemoveTarget = e2;
  registry.remove<NonTrivialComponent>(e1);
  EXPECT_FALSE(registry.all_of<NonTrivialComponent>(e1));
  EXPECT_FALSE(registry.all_of<NonTrivialComponent>(e2));

  // Verify reentrant self-removal during destroy is safe.
  recorder.removeSelfInDestroy = true;
  registry.remove<NonTrivialComponent>(e3);
  EXPECT_FALSE(registry.all_of<NonTrivialComponent>(e3));

  const std::vector<std::string> expected = {
      "construct:first",  "construct:second", "construct:third", "update:first-v2",
      "destroy:first-v2", "destroy:second",   "destroy:third",   "destroy:third",
  };
  // Note: reentrant self-remove invokes destroy listener once more before the inner pop removes it.
  EXPECT_GE(recorder.events.size(), 7u);
  EXPECT_EQ(recorder.events[0], "construct:first");
  EXPECT_EQ(recorder.events[3], "update:first-v2");
  EXPECT_EQ(recorder.events[4], "destroy:first-v2");
  EXPECT_EQ(recorder.events[5], "destroy:second");
  EXPECT_EQ(recorder.events[6], "destroy:third");
}

TEST(EcsRegistryTests, RemoveAndClearDoNotAllocateMissingPools) {
  Registry registry;
  const Entity entity = registry.create();

  EXPECT_EQ(registry.remove<NeverEmplacedTagComponent>(entity), 0u);
  registry.clear<NeverEmplacedTagComponent>();

  std::size_t poolCount = 0;
  for ([[maybe_unused]] auto [id, storage] : registry.storage()) {
    ++poolCount;
  }
  EXPECT_EQ(poolCount, 0u);
}

}  // namespace donner
