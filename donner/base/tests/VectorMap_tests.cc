#include "donner/base/VectorMap.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "donner/base/RcString.h"

namespace donner {
namespace {

struct alignas(64) OverAlignedValue {
  std::uint64_t a = 0;
  std::uint64_t b = 0;
};

TEST(VectorMapTest, EmptyAndBasicOperations) {
  VectorMap<int, int> map;
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.size(), 0u);
  EXPECT_EQ(map.find(1), map.end());
  EXPECT_EQ(map.findValue(1), nullptr);
  EXPECT_FALSE(map.contains(1));
  EXPECT_EQ(map.valueOr(1, 42), 42);

  auto [it1, inserted1] = map.tryEmplace(10, 100);
  EXPECT_TRUE(inserted1);
  EXPECT_EQ(it1->first, 10);
  EXPECT_EQ(it1->second, 100);
  EXPECT_FALSE(map.empty());
  EXPECT_EQ(map.size(), 1u);
  EXPECT_TRUE(map.contains(10));
  EXPECT_EQ(map.valueOr(10), 100);

  auto [itDup, insertedDup] = map.tryEmplace(10, 999);
  EXPECT_FALSE(insertedDup);
  EXPECT_EQ(itDup->second, 100);

  auto [itAssign, insertedAssign] = map.insertOrAssign(10, 200);
  EXPECT_FALSE(insertedAssign);
  EXPECT_EQ(itAssign->second, 200);

  map[20] = 300;
  EXPECT_EQ(map.size(), 2u);
  EXPECT_EQ(map[20], 300);
  EXPECT_EQ(map.back().first, 20);
  EXPECT_EQ(map.back().second, 300);

  map.popBack();
  EXPECT_EQ(map.size(), 1u);
  EXPECT_FALSE(map.contains(20));

  map.clear();
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(map.size(), 0u);
}

TEST(VectorMapTest, HeterogeneousLookupWithStringsAndRcString) {
  VectorMap<std::string, int> stringMap;
  stringMap.insertOrAssign("alpha", 1);
  stringMap.insertOrAssign("beta", 2);

  const std::string_view alphaView = "alpha";
  ASSERT_NE(stringMap.findValue(alphaView), nullptr);
  EXPECT_EQ(*stringMap.findValue(alphaView), 1);
  EXPECT_TRUE(stringMap.contains(std::string_view("beta")));
  EXPECT_FALSE(stringMap.contains(std::string_view("gamma")));
  EXPECT_TRUE(stringMap.erase(std::string_view("alpha")));
  EXPECT_FALSE(stringMap.contains(alphaView));

  VectorMap<RcString, int> rcMap;
  rcMap.tryEmplace(RcString("one"), 11);
  rcMap.tryEmplace(RcString("two"), 22);
  EXPECT_EQ(rcMap.valueOr(std::string_view("one"), -1), 11);
  EXPECT_EQ(rcMap.valueOr(std::string_view("missing"), -1), -1);
  EXPECT_TRUE(rcMap.eraseOrdered(std::string_view("one")));
  EXPECT_EQ(rcMap.size(), 1u);
  EXPECT_EQ(rcMap.valueOr(std::string_view("two"), -1), 22);
}

TEST(VectorMapTest, MoveOnlyValuesAndCopyabilityTrait) {
  static_assert(!std::is_copy_constructible_v<VectorMap<int, std::unique_ptr<int>>>);
  static_assert(!std::is_copy_assignable_v<VectorMap<int, std::unique_ptr<int>>>);
  static_assert(std::is_nothrow_move_constructible_v<VectorMap<int, std::unique_ptr<int>>>);
  static_assert(std::is_nothrow_move_assignable_v<VectorMap<int, std::unique_ptr<int>>>);

  VectorMap<int, std::unique_ptr<int>> map;
  for (int i = 0; i < 16; ++i) {
    auto [it, inserted] = map.tryEmplace(i, std::make_unique<int>(i * 10));
    ASSERT_TRUE(inserted);
    EXPECT_EQ(*it->second, i * 10);
  }
  EXPECT_EQ(map.size(), 16u);

  VectorMap<int, std::unique_ptr<int>> moved(std::move(map));
  EXPECT_TRUE(map.empty());
  EXPECT_EQ(moved.size(), 16u);
  for (int i = 0; i < 16; ++i) {
    auto* ptr = moved.findValue(i);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(**ptr, i * 10);
  }
}

TEST(VectorMapTest, EraseSwapEraseOrderedAndEraseIf) {
  VectorMap<int, std::string> map;
  for (int i = 1; i <= 5; ++i) {
    map.insertOrAssign(i, "v" + std::to_string(i));
  }

  // Unsorted erase swaps back element into erased slot.
  EXPECT_TRUE(map.erase(2));
  EXPECT_FALSE(map.erase(2));
  EXPECT_EQ(map.size(), 4u);
  EXPECT_FALSE(map.contains(2));
  EXPECT_EQ(map.valueOr(5), "v5");

  // Erase last element.
  EXPECT_TRUE(map.erase(4));
  EXPECT_EQ(map.size(), 3u);

  // Ordered erase preserves relative order.
  VectorMap<int, int> ordered;
  for (int i = 0; i < 5; ++i) {
    ordered.insertOrAssign(i, i * 2);
  }
  EXPECT_TRUE(ordered.eraseOrdered(1));
  EXPECT_TRUE(ordered.eraseOrdered(3));
  std::vector<int> remainingKeys;
  for (const auto& [k, v] : ordered) {
    (void)v;
    remainingKeys.push_back(k);
  }
  EXPECT_EQ(remainingKeys, (std::vector<int>{0, 2, 4}));

  // eraseIf compacts in place preserving order.
  const std::size_t removed = ordered.eraseIf([](const auto& entry) { return entry.first != 2; });
  EXPECT_EQ(removed, 2u);
  EXPECT_EQ(ordered.size(), 1u);
  EXPECT_EQ(ordered.valueOr(2, -1), 4);
}

TEST(VectorMapTest, CopyMoveAndOverAlignedStorage) {
  VectorMap<int, std::string> original;
  original.reserve(8);
  EXPECT_GE(original.capacity(), 8u);
  original.insertOrAssign(1, "hello");
  original.insertOrAssign(2, "world");

  VectorMap<int, std::string> copy(original);
  EXPECT_EQ(copy.size(), 2u);
  EXPECT_EQ(copy.valueOr(1), "hello");
  EXPECT_EQ(copy.valueOr(2), "world");

  VectorMap<int, std::string> assigned;
  assigned.insertOrAssign(99, "stale");
  assigned = copy;
  EXPECT_EQ(assigned.size(), 2u);
  EXPECT_FALSE(assigned.contains(99));
  EXPECT_EQ(assigned.valueOr(1), "hello");

  VectorMap<int, OverAlignedValue> aligned;
  for (int i = 0; i < 10; ++i) {
    aligned.insertOrAssign(i, OverAlignedValue{static_cast<std::uint64_t>(i), 7u});
  }
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(aligned.begin()) % 64u, 0u);
  EXPECT_EQ(aligned.valueOr(9).a, 9u);
}

}  // namespace
}  // namespace donner
