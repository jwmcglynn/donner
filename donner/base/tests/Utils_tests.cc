#include "donner/base/Utils.h"

#include <gtest/gtest.h>

namespace donner {
namespace {

UTILS_NOINLINE int NoInlineAdd(int a, int b) {
  return a + b;
}

[[nodiscard]] UTILS_NOINLINE int NoInlineMultiply(int a, int b) {
  return a * b;
}

template <typename T>
UTILS_NOINLINE T NoInlineDouble(T value) {
  return value + value;
}

}  // namespace

TEST(Utils, NoInline) {
  EXPECT_EQ(NoInlineAdd(2, 3), 5);
  EXPECT_EQ(NoInlineMultiply(4, 5), 20);
  EXPECT_EQ(NoInlineDouble(7), 14);
  EXPECT_EQ(NoInlineDouble(2.5), 5.0);
}

TEST(Utils, ReleaseAssert) {
  UTILS_RELEASE_ASSERT(true);

#ifdef NDEBUG
  EXPECT_EXIT(UTILS_RELEASE_ASSERT(false), testing::KilledBySignal(SIGABRT), "");
#endif

  EXPECT_DEATH({ UTILS_RELEASE_ASSERT(false); }, "");
}

TEST(Utils, ReleaseAssertMsg) {
  UTILS_RELEASE_ASSERT_MSG(true, "test");

#ifdef NDEBUG
  EXPECT_EXIT(UTILS_RELEASE_ASSERT_MSG(false, "test"), testing::KilledBySignal(SIGABRT), "test");
#endif

  EXPECT_DEATH({ UTILS_RELEASE_ASSERT_MSG(false, "test"); }, "test");
}

}  // namespace donner
