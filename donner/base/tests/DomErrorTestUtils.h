#pragma once
/// @file

#include <gmock/gmock.h>

#include <string>
#include <type_traits>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"

namespace donner {

/**
 * Matches an \ref Expected that holds a \ref DomError of the given type.
 *
 * ```
 * EXPECT_THAT(text.getExtentOfChar(99), IsDomError(DomErrorType::IndexSizeError));
 * ```
 *
 * @param type Expected \ref DomErrorType.
 */
MATCHER_P(IsDomError, type,
          std::string(negation ? "does not hold " : "holds ") + testing::PrintToString(type)) {
  if (arg.has_value()) {
    *result_listener << "which holds no error";
    return false;
  }
  *result_listener << "which holds " << arg.error();
  return arg.error().type == type;
}

/**
 * Matches an \ref Expected that holds a value matching \p matcher. Unlike `testing::Optional`, it
 * also works when the value is a `bool` or a `std::optional`, and it prints the error.
 *
 * @param matcher Matcher or value for the held value.
 */
MATCHER_P(
    HoldsValue, matcher,
    std::string(negation ? "does not hold a value that " : "holds a value that ") +
        testing::DescribeMatcher<typename std::remove_cvref_t<arg_type>::value_type>(matcher)) {
  if (!arg.has_value()) {
    *result_listener << "which holds " << arg.error();
    return false;
  }
  return testing::ExplainMatchResult(matcher, arg.value(), result_listener);
}

/// Matches an `Expected<void, E>` that is a success.
MATCHER(Succeeds, negation ? "is an error" : "is a success") {
  if (!arg.has_value()) {
    *result_listener << "which holds " << arg.error();
  }
  return arg.has_value();
}

}  // namespace donner
