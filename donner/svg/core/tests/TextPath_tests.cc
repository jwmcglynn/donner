/**
 * Tests for the \ref donner::svg::TextPathMethod, \ref donner::svg::TextPathSide and
 * \ref donner::svg::TextPathSpacing enums and their ostream output operators.
 */

#include "donner/svg/core/TextPath.h"

#include <gtest/gtest.h>

#include "donner/base/tests/BaseTestUtils.h"

namespace donner::svg {

/// @test Ostream output \c operator<< for all \ref TextPathMethod values.
TEST(TextPathMethodTest, OstreamOutput) {
  EXPECT_THAT(TextPathMethod::Align, ToStringIs("TextPathMethod::Align"));
  EXPECT_THAT(TextPathMethod::Stretch, ToStringIs("TextPathMethod::Stretch"));
}

/// @test Ostream output \c operator<< for all \ref TextPathSide values.
TEST(TextPathSideTest, OstreamOutput) {
  EXPECT_THAT(TextPathSide::Left, ToStringIs("TextPathSide::Left"));
  EXPECT_THAT(TextPathSide::Right, ToStringIs("TextPathSide::Right"));
}

/// @test Ostream output \c operator<< for all \ref TextPathSpacing values.
TEST(TextPathSpacingTest, OstreamOutput) {
  EXPECT_THAT(TextPathSpacing::Auto, ToStringIs("TextPathSpacing::Auto"));
  EXPECT_THAT(TextPathSpacing::Exact, ToStringIs("TextPathSpacing::Exact"));
}

}  // namespace donner::svg
