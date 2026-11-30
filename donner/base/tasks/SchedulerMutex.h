#pragma once
/// @file
/// The mutex of the scheduler's own process-wide and per-scheduler state.

#include "donner/base/ThreadingConfig.h"

#if DONNER_THREADING_ENABLED
#include <mutex>
#endif

namespace donner::tasks {

#if DONNER_THREADING_ENABLED
/// A standard mutex.
using SchedulerMutex = std::mutex;
#else
/// With threading compiled out, a lock that does nothing: callers do not overlap.
class SchedulerMutex {
public:
  constexpr SchedulerMutex() = default;
  SchedulerMutex(const SchedulerMutex&) = delete;
  SchedulerMutex& operator=(const SchedulerMutex&) = delete;

  void lock() {}
  [[nodiscard]] bool try_lock() { return true; }
  void unlock() {}
};
#endif

}  // namespace donner::tasks
