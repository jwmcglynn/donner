#pragma once
/// @file

#include <gtest/gtest.h>

#include <optional>
#include <source_location>

namespace donner {

/**
 * Returns the value of \p optional for use in a calculation. If it is empty, records a test failure
 * at the calling line and returns a value-initialized `T`, so a missing result fails that one test
 * instead of aborting the whole test binary, as `optional.value()` does without exceptions.
 *
 * To check a result directly, prefer `EXPECT_THAT(optional, testing::Optional(...))`.
 *
 * Example:
 * ```
 * const double width = ValueOrTestFailure(text.getExtentOfChar(0)).width();
 * ```
 *
 * @param optional Result that the test expects to hold a value.
 * @param location Line to report; leave as the default.
 */
template <typename T>
T ValueOrTestFailure(const std::optional<T>& optional,
                     std::source_location location = std::source_location::current()) {
  if (!optional) {
    ADD_FAILURE_AT(location.file_name(), static_cast<int>(location.line()))
        << "Expected a value, but the optional is empty";
    return T{};
  }
  return *optional;
}

}  // namespace donner
