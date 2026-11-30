#include "donner/base/tasks/DefaultTaskScheduler.h"

#include <atomic>
#include <mutex>  // std::lock_guard
#include <optional>

#include "donner/base/Utils.h"
#include "donner/base/tasks/SchedulerMutex.h"

namespace donner::tasks {

namespace {

/// Creation state, guarded by its mutex. Allocated once and never destroyed, so no static
/// destructor runs at exit while the default scheduler's workers are parked.
struct DefaultState {
  SchedulerMutex mutex;
  std::optional<TaskSchedulerOptions> options;
  bool shutDown = false;
  void (*creationHook)() = nullptr;
};

DefaultState& State() {
  static DefaultState* const state = new DefaultState();
  return *state;
}

/// The default scheduler once created. Acquire and release: a caller that reads it on the fast
/// path sees the fully constructed scheduler.
std::atomic<TaskScheduler*> gDefault{nullptr};

}  // namespace

TaskScheduler& DefaultTaskScheduler() {
  if (TaskScheduler* scheduler = gDefault.load(std::memory_order_acquire)) {
    return *scheduler;
  }
  DefaultState& state = State();
  std::lock_guard lock(state.mutex);
  UTILS_RELEASE_ASSERT_MSG(
      !state.shutDown, "DefaultTaskScheduler() was called after ShutdownDefaultTaskScheduler()");
  // Re-check under the lock: another caller may have created it after the fast-path load.
  if (TaskScheduler* scheduler = gDefault.load(std::memory_order_relaxed)) {
    return *scheduler;
  }
  if (state.creationHook != nullptr) {
    state.creationHook();
  }
  auto* scheduler = new TaskScheduler(state.options.value_or(TaskSchedulerOptions{}));
  gDefault.store(scheduler, std::memory_order_release);
  return *scheduler;
}

bool ConfigureDefaultTaskScheduler(TaskSchedulerOptions options) {
  DefaultState& state = State();
  std::lock_guard lock(state.mutex);
  if (state.shutDown || gDefault.load(std::memory_order_relaxed) != nullptr) {
    return false;
  }
  state.options = options;
  return true;
}

void ShutdownDefaultTaskScheduler() {
  TaskScheduler* scheduler = nullptr;
  {
    DefaultState& state = State();
    std::lock_guard lock(state.mutex);
    state.shutDown = true;
    // Relaxed: every store to the pointer happens under this mutex.
    scheduler = gDefault.exchange(nullptr, std::memory_order_relaxed);
  }
  // The destructor joins the workers and asserts that no scope is live; neither needs the lock.
  delete scheduler;
}

namespace detail {

void SetDefaultTaskSchedulerCreationHook(void (*hook)()) {
  DefaultState& state = State();
  std::lock_guard lock(state.mutex);
  state.creationHook = hook;
}

}  // namespace detail
}  // namespace donner::tasks
