/// @file
/// Creates the editor's task scheduler in a threaded module built like the editor's, with `main()`
/// on an application pthread that is the browser GPU owner and the editor's futex wait adapter
/// linked in. Prints the worker count it obtained and the heap the scheduler holds, checks that
/// every worker's sleep goes through the adapter's pass-through branch, runs work on the workers
/// and destroys the scheduler. Exits nonzero on any failure.
///
/// The adapter takes its pass-through branch for a thread that is not the GPU owner. The probe
/// wraps the owner query at link time to record, per thread, that the adapter asked it and was
/// told the caller is not the owner, and wraps the GPU-servicing call of the other branch to fail
/// if any thread but the owner reaches it.
///
/// Built with `DONNER_PROBE_STARTS_ALLOWED` defined, the probe also wraps `pthread_create` and
/// refuses every thread start after that many from the scheduler, as an exhausted pool or a lost
/// isolation would, so the scheduler must start with the workers it got.

#include <emscripten/emscripten.h>
#include <malloc.h>
#include <pthread.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <optional>
#include <thread>

#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tasks/TaskScope.h"
#include "donner/base/tests/StallGuard.h"
#include "donner/editor/wasm/EditorTaskScheduler.h"
#include "donner/gpu/browser/BrowserGpuOwner.h"

// The editor's adapter calls the owner query from another object, so the link-time wrap reaches
// it. The mangled name is `donner::gpu::browser::IsBrowserGpuOwnerThread()`.
extern "C" bool __real__ZN6donner3gpu7browser23IsBrowserGpuOwnerThreadEv();
// `donner::gpu::browser::ProcessBrowserGpuOwnerWait()`, which only the owner's branch calls.
extern "C" void __real__ZN6donner3gpu7browser26ProcessBrowserGpuOwnerWaitEv();

#if defined(DONNER_PROBE_STARTS_ALLOWED)
extern "C" int __real_pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);

namespace {
/// Set while the scheduler starts its workers; other thread starts are the runtime's.
std::atomic<bool> gCountStarts{false};
std::atomic<int> gStarts{0};
}  // namespace

extern "C" int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attributes,
                                     void* (*entry)(void*), void* argument) {
  if (gCountStarts.load(std::memory_order_relaxed) &&
      gStarts.fetch_add(1, std::memory_order_relaxed) >= DONNER_PROBE_STARTS_ALLOWED) {
    return EAGAIN;
  }
  return __real_pthread_create(thread, attributes, entry, argument);
}
#endif

namespace {

constexpr std::size_t kMaxThreads = 8;

pthread_t gOwner{};
std::atomic<bool> gOwnerSet{false};
/// Threads, other than the owner, that the adapter asked and that were told they are not it.
std::array<std::atomic<pthread_t>, kMaxThreads> gPassThroughThreads{};
std::atomic<std::size_t> gPassThroughCount{0};
std::atomic<bool> gOwnerBranch{false};

void RecordPassThrough(pthread_t self) {
  const std::size_t known = gPassThroughCount.load(std::memory_order_acquire);
  for (std::size_t i = 0; i < known && i < kMaxThreads; ++i) {
    if (pthread_equal(gPassThroughThreads[i].load(std::memory_order_relaxed), self)) {
      return;
    }
  }
  // Each thread records itself once; a thread races only with other threads' first records.
  const std::size_t slot = gPassThroughCount.fetch_add(1, std::memory_order_acq_rel);
  if (slot < kMaxThreads) {
    gPassThroughThreads[slot].store(self, std::memory_order_relaxed);
  }
}

int Fail(const char* what) {
  std::fprintf(stderr, "editor scheduler probe failed: %s\n", what);
  return 1;
}

/// Bytes the allocator has handed out.
std::size_t HeapInUse() {
  return static_cast<std::size_t>(mallinfo().uordblks);
}

template <typename Condition>
bool PollUntil(Condition condition) {
  const donner::tests::HangGuard guard;
  while (guard.active()) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(donner::tests::kPollInterval);
  }
  return condition();
}

}  // namespace

extern "C" bool __wrap__ZN6donner3gpu7browser23IsBrowserGpuOwnerThreadEv() {
  const bool owner = __real__ZN6donner3gpu7browser23IsBrowserGpuOwnerThreadEv();
  if (gOwnerSet.load(std::memory_order_acquire)) {
    const pthread_t self = pthread_self();
    if (pthread_equal(self, gOwner)) {
      if (!owner) {
        gOwnerBranch.store(true, std::memory_order_relaxed);  // The owner lost its role.
      }
    } else if (owner) {
      gOwnerBranch.store(true, std::memory_order_relaxed);  // A worker took the owner's branch.
    } else {
      RecordPassThrough(self);
    }
  }
  return owner;
}

extern "C" void __wrap__ZN6donner3gpu7browser26ProcessBrowserGpuOwnerWaitEv() {
  if (gOwnerSet.load(std::memory_order_acquire) && !pthread_equal(pthread_self(), gOwner)) {
    gOwnerBranch.store(true, std::memory_order_relaxed);  // A worker took the owner's branch.
  }
  __real__ZN6donner3gpu7browser26ProcessBrowserGpuOwnerWaitEv();
}

int main() {
  donner::gpu::browser::RegisterBrowserGpuOwner();
  gOwner = pthread_self();
  gOwnerSet.store(true, std::memory_order_release);

  const donner::tasks::TaskSchedulerOptions options =
      donner::editor::wasm::EditorWasmTaskSchedulerOptions();
  std::printf("OPTIONS workers=%zu stack=%zu deque=%zu external=%zu\n", options.workerCount,
              options.workerStackBytes, options.dequeCapacity, options.maxExternalTasks);

  const std::size_t before = HeapInUse();
  std::optional<donner::tasks::TaskScheduler> scheduler;
#if defined(DONNER_PROBE_STARTS_ALLOWED)
  gCountStarts.store(true, std::memory_order_relaxed);
#endif
  scheduler.emplace(options);
#if defined(DONNER_PROBE_STARTS_ALLOWED)
  gCountStarts.store(false, std::memory_order_relaxed);
#endif
  const std::size_t workers = scheduler->workerCount();
  const std::size_t held = HeapInUse() - before;
  std::printf("SCHEDULER requested=%zu workers=%zu heap=%zu\n",
              donner::editor::wasm::kEditorWasmSchedulerWorkers, workers, held);

  // Idle workers sleep on their parkers, whose futex wait goes through the adapter.
  if (!PollUntil([&] { return gPassThroughCount.load(std::memory_order_acquire) >= workers; })) {
    return Fail("not every worker's sleep went through the adapter's pass-through branch");
  }
  if (gOwnerBranch.load(std::memory_order_relaxed)) {
    return Fail("a worker took the GPU owner's branch, or the owner lost its role");
  }

  std::atomic<int> ran{0};
  {
    donner::tasks::TaskScope scope(*scheduler);
    for (int i = 0; i < 64; ++i) {
      scope.spawn([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
    }
  }
  if (ran.load() != 64) {
    return Fail("not every task ran");
  }
  scheduler.reset();
  // Every worker is joined, so each store it made to the flag is visible now.
  if (gOwnerBranch.load(std::memory_order_relaxed)) {
    return Fail("a worker took the GPU owner's branch, or the owner lost its role");
  }
  std::printf("PASSTHROUGH threads=%zu\n", gPassThroughCount.load());
  return 0;
}
