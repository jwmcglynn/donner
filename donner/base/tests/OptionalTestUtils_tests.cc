#include "donner/base/tests/OptionalTestUtils.h"

#include <gmock/gmock.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <optional>

using testing::Eq;

namespace donner {

TEST(OptionalTestUtils, ReturnsTheHeldValue) {
  EXPECT_THAT(ValueOrTestFailure(std::optional<int>(7)), Eq(7));
}

TEST(OptionalTestUtils, EmptyOptionalRecordsANonfatalFailureAtTheCallingLine) {
  testing::TestPartResultArray failures;
  int result = 1;
  int callLine = 0;
  {
    testing::ScopedFakeTestPartResultReporter reporter(&failures);
    callLine = __LINE__ + 1;
    result = ValueOrTestFailure(std::optional<int>());
  }

  EXPECT_THAT(result, Eq(0));
  ASSERT_THAT(failures.size(), Eq(1));
  const testing::TestPartResult& failure = failures.GetTestPartResult(0);
  EXPECT_THAT(failure.type(), Eq(testing::TestPartResult::kNonFatalFailure));
  EXPECT_THAT(failure.file_name(), testing::EndsWith("OptionalTestUtils_tests.cc"));
  EXPECT_THAT(failure.line_number(), Eq(callLine));
  EXPECT_THAT(failure.message(), testing::HasSubstr("Expected a value, but the optional is empty"));
}

TEST(OptionalTestUtils, ExpectedRecordsItsErrorAtTheCallingLine) {
  EXPECT_THAT(ValueOrTestFailure(Expected<int, int>(7)), Eq(7));

  testing::TestPartResultArray failures;
  int result = 1;
  int callLine = 0;
  {
    testing::ScopedFakeTestPartResultReporter reporter(&failures);
    callLine = __LINE__ + 1;
    result = ValueOrTestFailure(Expected<int, int>(Unexpected(42)));
  }

  EXPECT_THAT(result, Eq(0));
  ASSERT_THAT(failures.size(), Eq(1));
  const testing::TestPartResult& failure = failures.GetTestPartResult(0);
  EXPECT_THAT(failure.type(), Eq(testing::TestPartResult::kNonFatalFailure));
  EXPECT_THAT(failure.line_number(), Eq(callLine));
  EXPECT_THAT(failure.message(), testing::HasSubstr("got the error 42"));
}

}  // namespace donner
