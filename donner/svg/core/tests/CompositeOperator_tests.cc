/**
 * Tests for \ref donner::svg::CompositeOperator enum and its ostream output operator.
 */

#include "donner/svg/core/CompositeOperator.h"

#include <gtest/gtest.h>

#include "donner/base/tests/BaseTestUtils.h"

namespace donner::svg {

/// @test Ostream output \c operator<< for all \ref CompositeOperator values.
TEST(CompositeOperatorTest, OstreamOutput) {
  EXPECT_THAT(CompositeOperator::Over, ToStringIs("over"));
  EXPECT_THAT(CompositeOperator::In, ToStringIs("in"));
  EXPECT_THAT(CompositeOperator::Out, ToStringIs("out"));
  EXPECT_THAT(CompositeOperator::Atop, ToStringIs("atop"));
  EXPECT_THAT(CompositeOperator::Xor, ToStringIs("xor"));
  EXPECT_THAT(CompositeOperator::Lighter, ToStringIs("lighter"));
  EXPECT_THAT(CompositeOperator::Arithmetic, ToStringIs("arithmetic"));
}

}  // namespace donner::svg
