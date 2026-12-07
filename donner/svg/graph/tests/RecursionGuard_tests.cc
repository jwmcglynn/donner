#include "donner/svg/graph/RecursionGuard.h"

#include <gtest/gtest.h>

#include <type_traits>
#include <utility>

namespace donner::svg {

namespace {

TEST(RecursionGuardTest, DuplicateScopedEntryPreservesOuterEntry) {
  Registry registry;
  const Entity entity = registry.create();

  RecursionGuard::ScopedStatsForTesting stats;
  RecursionGuard guard;
  {
    const auto outer = guard.scoped(entity);
    EXPECT_TRUE(guard.hasRecursion(entity));
    EXPECT_EQ(stats.stats().addCount, 1u);
    EXPECT_EQ(stats.stats().removeCount, 0u);

    {
      const auto duplicate = guard.scoped(entity);
      EXPECT_TRUE(guard.hasRecursion(entity));
      EXPECT_EQ(stats.stats().addCount, 1u);
      EXPECT_EQ(stats.stats().removeCount, 0u);
    }

    // Inner duplicate ScopedEntry destruction must not remove the outer ancestor's entry.
    EXPECT_TRUE(guard.hasRecursion(entity));
    EXPECT_EQ(stats.stats().addCount, 1u);
    EXPECT_EQ(stats.stats().removeCount, 0u);
  }

  EXPECT_FALSE(guard.hasRecursion(entity));
  EXPECT_EQ(stats.stats().copiedEntries, 0u);
  EXPECT_EQ(stats.stats().addCount, 1u);
  EXPECT_EQ(stats.stats().removeCount, 1u);
}

TEST(RecursionGuardTest, ScopedEntryMoveSemantics) {
  static_assert(!std::is_copy_constructible_v<RecursionGuard::ScopedEntry>);
  static_assert(!std::is_copy_assignable_v<RecursionGuard::ScopedEntry>);
  static_assert(std::is_move_constructible_v<RecursionGuard::ScopedEntry>);
  static_assert(!std::is_move_assignable_v<RecursionGuard::ScopedEntry>);

  Registry registry;
  const Entity entity = registry.create();

  RecursionGuard::ScopedStatsForTesting stats;
  RecursionGuard guard;
  {
    auto first = guard.scoped(entity);
    EXPECT_TRUE(guard.hasRecursion(entity));

    {
      auto moved = std::move(first);
      EXPECT_TRUE(guard.hasRecursion(entity));
      EXPECT_EQ(stats.stats().addCount, 1u);
      EXPECT_EQ(stats.stats().removeCount, 0u);
    }

    // Ownership transferred to `moved`, so destroying `moved` removes the entry once.
    EXPECT_FALSE(guard.hasRecursion(entity));
    EXPECT_EQ(stats.stats().removeCount, 1u);
  }

  // Destroying the moved-from `first` is a no-op.
  EXPECT_FALSE(guard.hasRecursion(entity));
  EXPECT_EQ(stats.stats().addCount, 1u);
  EXPECT_EQ(stats.stats().removeCount, 1u);
}

TEST(RecursionGuardTest, WithCopyCountingAndNestedScopedStatsSaveRestore) {
  Registry registry;
  const Entity e1 = registry.create();
  const Entity e2 = registry.create();
  const Entity e3 = registry.create();

  RecursionGuard::ScopedStatsForTesting outerStats;
  RecursionGuard base;
  base.add(e1);
  base.add(e2);
  EXPECT_EQ(outerStats.stats().copiedEntries, 0u);
  EXPECT_EQ(outerStats.stats().addCount, 2u);

  {
    RecursionGuard::ScopedStatsForTesting innerStats;
    const RecursionGuard derived = base.with(e3);
    EXPECT_TRUE(derived.hasRecursion(e1));
    EXPECT_TRUE(derived.hasRecursion(e2));
    EXPECT_TRUE(derived.hasRecursion(e3));
    EXPECT_FALSE(base.hasRecursion(e3));

    EXPECT_EQ(innerStats.stats().copiedEntries, 2u);
    EXPECT_EQ(innerStats.stats().addCount, 1u);
    EXPECT_EQ(innerStats.stats().removeCount, 0u);

    // Outer stats must remain untouched while inner stats are active.
    EXPECT_EQ(outerStats.stats().copiedEntries, 0u);
    EXPECT_EQ(outerStats.stats().addCount, 2u);
  }

  // After innerStats exits, outerStats is restored and captures subsequent operations.
  RecursionGuard copy;
  copy = base;
  EXPECT_EQ(outerStats.stats().copiedEntries, 2u);
  EXPECT_EQ(outerStats.stats().addCount, 2u);
  EXPECT_EQ(outerStats.stats().removeCount, 0u);
}

}  // namespace

}  // namespace donner::svg
