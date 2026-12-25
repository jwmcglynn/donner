#pragma once
/// @file
/// gmock matchers and fixtures for \c donner::gpu model tests.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <utility>

#include "donner/gpu/GpuResult.h"

namespace donner::gpu {

/**
 * Matches a \ref Result that contains a value (no error). On mismatch prints the contained
 * error.
 */
MATCHER(HasResult, "has a result") {
  if (arg.hasError()) {
    *result_listener << "which has error: " << arg.error();
    return false;
  }
  return arg.hasResult();
}

/**
 * Matches a successful \ref Status. On mismatch prints the contained error.
 */
MATCHER(IsOk, "is ok") {
  if (arg.hasError()) {
    *result_listener << "which has error: " << arg.error();
    return false;
  }
  return arg.hasResult();
}

/**
 * Matches a \ref Result or \ref GpuError whose error type equals \p expectedType. On mismatch
 * prints the full error (type and message) or the absence of one.
 *
 * @param expectedType Expected \ref GpuErrorType.
 */
MATCHER_P(IsGpuError, expectedType,
          std::string("is a GpuError of type ") + testing::PrintToString(expectedType)) {
  using ArgType = std::remove_cvref_t<decltype(arg)>;

  if constexpr (std::is_same_v<ArgType, GpuError>) {
    *result_listener << "which is: " << arg;
    return arg.type == expectedType;
  } else {
    if (!arg.hasError()) {
      *result_listener << "which has no error";
      return false;
    }
    *result_listener << "which has error: " << arg.error();
    return arg.error().type == expectedType;
  }
}

/**
 * Matches a \ref Result or \ref GpuError whose error type equals \p expectedType and whose
 * message matches \p messageMatcher (string or gmock matcher).
 *
 * @param expectedType Expected \ref GpuErrorType.
 * @param messageMatcher Matcher for the error message.
 */
MATCHER_P2(IsGpuErrorWithMessage, expectedType, messageMatcher,
           std::string("is a GpuError of type ") + testing::PrintToString(expectedType) +
               " with message " + testing::PrintToString(messageMatcher)) {
  using ArgType = std::remove_cvref_t<decltype(arg)>;

  const GpuError* error = nullptr;
  if constexpr (std::is_same_v<ArgType, GpuError>) {
    error = &arg;
  } else {
    if (!arg.hasError()) {
      *result_listener << "which has no error";
      return false;
    }
    error = &arg.error();
  }

  *result_listener << "which is: " << *error;
  return error->type == expectedType &&
         testing::ExplainMatchResult(messageMatcher, error->message, result_listener);
}

/**
 * Unwraps a \ref Result, adding a test failure and returning a default-constructed value if it
 * holds an error.
 *
 * @param result Result to unwrap.
 */
template <typename T>
T GetResultOrFail(Result<T>&& result) {
  if (result.hasError()) {
    ADD_FAILURE() << "Expected a result, got error: " << result.error();
    return T{};
  }
  return std::move(result).result();
}

/**
 * Whole milliseconds from \p from to \p to, as an integer a failure message prints.
 *
 * @param from Start of the span.
 * @param to End of the span.
 */
inline int64_t MillisecondsBetween(std::chrono::steady_clock::time_point from,
                                   std::chrono::steady_clock::time_point to) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

/// A steady clock moved by a test, used to order progress without depending on host scheduling.
class FakeProgressClock {
public:
  FakeProgressClock() : ticks_(std::chrono::steady_clock::now().time_since_epoch().count()) {}

  std::chrono::steady_clock::time_point now() const {
    return std::chrono::steady_clock::time_point(
        std::chrono::steady_clock::duration(ticks_.load()));
  }
  void advance(std::chrono::steady_clock::duration by) { ticks_.fetch_add(by.count()); }

private:
  std::atomic<std::chrono::steady_clock::rep> ticks_;
};

/**
 * Held GPU work that finishes one command buffer at a time on a clock the test moves, while a wait
 * for it is in progress. The time between command buffers passes on that clock only, so how long
 * the host takes for a step does not matter.
 *
 * Whoever runs the wait calls \ref next each time the wait has looked at the current time and is
 * still waiting.
 */
class SteppedBacklog {
public:
  /// What the backlog does.
  struct Script {
    int releases = 0;                  //!< Command buffers that finish.
    std::chrono::milliseconds gap{0};  //!< Time on the clock before each of them finishes.
    /// When set, the work then stops, and this much time passes: all but the last millisecond
    /// first, and the wait looks at that time twice, so one that gives up early ends there.
    std::optional<std::chrono::milliseconds> stopsFor;
  };

  /**
   * @param script What the backlog does.
   * @param advance Moves the clock.
   * @param finishThrough Lets command buffers up to a number, counted from 1, finish, and returns
   *   once the device has recorded their progress.
   */
  SteppedBacklog(const Script& script, std::function<void(std::chrono::milliseconds)> advance,
                 std::function<void(int)> finishThrough)
      : script_(script), advance_(std::move(advance)), finishThrough_(std::move(finishThrough)) {}

  /// Takes the next step. @return False once no step is left.
  bool next() {
    constexpr std::chrono::milliseconds kLast{1};
    const int step = step_++;
    if (step < 2 * script_.releases) {
      if (step % 2 == 0) {
        advance_(script_.gap);
      } else {
        finishThrough_(step / 2 + 1);
      }
      return true;
    }
    if (script_.stopsFor.has_value() && step == 2 * script_.releases) {
      advance_(*script_.stopsFor - kLast);
      return true;
    }
    if (script_.stopsFor.has_value() && step == 2 * script_.releases + 1) {
      return true;
    }
    if (script_.stopsFor.has_value() && step == 2 * script_.releases + 2) {
      advance_(kLast);
      return true;
    }
    step_ = step;
    return false;
  }

  /// Time on the clock that all steps take together.
  std::chrono::milliseconds duration() const {
    return script_.releases * script_.gap +
           script_.stopsFor.value_or(std::chrono::milliseconds::zero());
  }

private:
  Script script_;                                           //!< What the backlog does.
  std::function<void(std::chrono::milliseconds)> advance_;  //!< Moves the clock.
  std::function<void(int)> finishThrough_;                  //!< Lets command buffers finish.
  int step_ = 0;                                            //!< Steps taken.
};

}  // namespace donner::gpu
