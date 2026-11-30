#include "donner/base/VectorSet.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "donner/base/RcString.h"

namespace donner {
namespace {

TEST(VectorSetTest, InsertContainsAndErase) {
  VectorSet<int> set;
  EXPECT_TRUE(set.empty());
  EXPECT_EQ(set.size(), 0u);
  EXPECT_FALSE(set.contains(1));

  EXPECT_TRUE(set.insert(1));
  EXPECT_FALSE(set.insert(1));
  EXPECT_TRUE(set.insert(2));
  EXPECT_TRUE(set.insert(3));
  EXPECT_EQ(set.size(), 3u);
  EXPECT_TRUE(set.contains(2));

  EXPECT_TRUE(set.erase(2));
  EXPECT_FALSE(set.erase(2));
  EXPECT_EQ(set.size(), 2u);
  EXPECT_FALSE(set.contains(2));
  EXPECT_TRUE(set.contains(1));
  EXPECT_TRUE(set.contains(3));

  set.clear();
  EXPECT_TRUE(set.empty());
}

TEST(VectorSetTest, HeterogeneousLookupAndOrderedRemoval) {
  VectorSet<RcString> urls;
  EXPECT_TRUE(urls.insert(RcString("https://a.example")));
  EXPECT_TRUE(urls.insert(RcString("https://b.example")));
  EXPECT_TRUE(urls.insert(RcString("https://c.example")));
  EXPECT_FALSE(urls.insert(RcString("https://b.example")));

  EXPECT_TRUE(urls.contains(std::string_view("https://b.example")));
  EXPECT_FALSE(urls.contains(std::string_view("https://d.example")));

  EXPECT_TRUE(urls.eraseOrdered(std::string_view("https://b.example")));
  std::vector<std::string_view> remaining;
  for (const RcString& item : urls) {
    remaining.push_back(item);
  }
  EXPECT_EQ(remaining, (std::vector<std::string_view>{"https://a.example", "https://c.example"}));

  const std::size_t removed =
      urls.eraseIf([](const RcString& s) { return std::string_view(s).ends_with("a.example"); });
  EXPECT_EQ(removed, 1u);
  EXPECT_EQ(urls.size(), 1u);
  EXPECT_TRUE(urls.contains(std::string_view("https://c.example")));
}

}  // namespace
}  // namespace donner
