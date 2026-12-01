/// @file
/// The process-wide default scheduler. Its state is global to the process, so every case runs its
/// scenario in a child process of its own and reports through the exit status. The cases also run
/// with threading compiled out, where the scheduler starts no worker whatever it is configured
/// with.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#if defined(__linux__)
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#endif

#include "donner/base/ThreadingConfig.h"
#include "donner/base/tasks/DefaultTaskScheduler.h"
#include "donner/base/tasks/TaskScope.h"
#include "donner/base/tests/StallGuard.h"

namespace donner::tasks {
namespace {

/// Ends the child with a named failure when \p condition is false.
void Require(bool condition, const char* what) {
  if (!condition) {
    std::fprintf(stderr, "requirement failed: %s\n", what);
    std::fflush(stderr);
    std::_Exit(1);
  }
}

/// The worker count a scheduler configured with \p requested workers starts.
constexpr std::size_t Started(std::size_t requested) {
  return kThreadingEnabled ? requested : 0;
}

#if defined(__linux__)
/// Kernel thread ids of this process's threads.
std::set<std::string> ThreadIds() {
  std::set<std::string> ids;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
    ids.insert(entry.path().filename().string());
  }
  return ids;
}

/// Whether thread \p id has exited: its entry is gone, or it is a zombie waiting to be reaped.
bool ThreadExited(const std::string& id) {
  std::ifstream stat("/proc/self/task/" + id + "/stat");
  std::string line;
  if (!std::getline(stat, line)) {
    return true;
  }
  // The state follows the parenthesized command name.
  const std::size_t close = line.rfind(')');
  return close == std::string::npos || close + 2 >= line.size() || line[close + 2] == 'Z' ||
         line[close + 2] == 'X';
}
#endif

/// Shuts down a default scheduler with two workers and checks that both worker threads exited.
void ShutdownJoinsWorkersScenario() {
#if defined(__linux__)
  // A first thread start can make a sanitizer runtime start its own background thread;
  // start one first, so the threads that appear below are the workers.
  std::thread([] {}).join();
  const std::set<std::string> before = ThreadIds();
#endif
  Require(ConfigureDefaultTaskScheduler({.workerCount = 2}), "configuration is stored");
  TaskScheduler& scheduler = DefaultTaskScheduler();
  Require(scheduler.workerCount() == Started(2), "the workers started");
#if defined(__linux__)
  std::set<std::string> workers;
  for (const std::string& id : ThreadIds()) {
    if (!before.contains(id)) {
      workers.insert(id);
    }
  }
  Require(workers.size() == Started(2), "the workers are new threads of this process");
#endif
  std::atomic<int> ran{0};
  {
    TaskScope scope(scheduler);
    for (int i = 0; i < 16; ++i) {
      scope.spawn([&] { ran.fetch_add(1, std::memory_order_relaxed); });
    }
  }
  Require(ran.load() == 16, "every task ran");
  ShutdownDefaultTaskScheduler();
#if defined(__linux__)
  // A joined thread can still be running its last exit steps; a parked worker never exits.
  for (const std::string& id : workers) {
    const tests::HangGuard guard;
    while (!ThreadExited(id) && guard.active()) {
      std::this_thread::yield();
    }
    Require(ThreadExited(id), "shutdown joined both workers");
  }
#endif
  Require(!ConfigureDefaultTaskScheduler({.workerCount = 1}),
          "configuration after shutdown is refused");
  ShutdownDefaultTaskScheduler();  // A second shutdown does nothing.
  std::exit(0);
}

class DefaultTaskSchedulerTest : public ::testing::Test {
protected:
  void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
};

TEST_F(DefaultTaskSchedulerTest, FirstUseCreatesOneSchedulerWithDefaultOptions) {
  EXPECT_EXIT(
      {
        TaskScheduler& first = DefaultTaskScheduler();
        Require(&DefaultTaskScheduler() == &first, "later calls return the same scheduler");
        Require(first.workerCount() == DefaultWorkerCount(), "default worker count");
        Require(first.workerStackBytes() == TaskSchedulerOptions{}.workerStackBytes,
                "default stack size");
        Require(!ConfigureDefaultTaskScheduler({.workerCount = 1}),
                "configuring an existing scheduler is refused");
        Require(&DefaultTaskScheduler() == &first && first.workerCount() == DefaultWorkerCount(),
                "a refused configuration changes nothing");
#if DONNER_THREADING_ENABLED
#if defined(__SANITIZE_THREAD__)
        constexpr bool kThreadSanitizerEnabled = true;
#elif defined(__has_feature)
        constexpr bool kThreadSanitizerEnabled = __has_feature(thread_sanitizer);
#else
        constexpr bool kThreadSanitizerEnabled = false;
#endif
        // LLVM's atexit profile writer plain-reads `__llvm_prf_cnts` without a happens-before edge
        // from unjoined workers' startup counter updates; join only when both TSan and coverage are
        // active so normal, pure-coverage, and pure-TSan runs still test leaked-scheduler exit.
        if (kThreadSanitizerEnabled &&
            (std::getenv("LLVM_PROFILE_FILE") != nullptr || std::getenv("COVERAGE") != nullptr ||
             std::getenv("COVERAGE_DIR") != nullptr)) {
          ShutdownDefaultTaskScheduler();
        }
#endif
        // Exit with the workers parked and the scheduler leaked, as an ordinary program does.
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(DefaultTaskSchedulerTest, LastConfigurationBeforeFirstUseIsUsed) {
  EXPECT_EXIT(
      {
        Require(ConfigureDefaultTaskScheduler({.workerCount = 3, .workerStackBytes = 256 * 1024}),
                "first configuration is stored");
        Require(ConfigureDefaultTaskScheduler({.workerCount = 2, .workerStackBytes = 1024 * 1024}),
                "a second configuration before first use is stored");
        TaskScheduler& scheduler = DefaultTaskScheduler();
        Require(scheduler.workerCount() == Started(2), "worker count from the last configuration");
        Require(scheduler.workerStackBytes() == 1024 * 1024,
                "stack size from the last configuration");
        Require(scheduler.threadingDisabledByConfiguration() == !kThreadingEnabled,
                "disabled only when threading is compiled out");
        ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(DefaultTaskSchedulerTest, ZeroWorkersRunsEverySpawnOnTheCaller) {
  EXPECT_EXIT(
      {
        Require(ConfigureDefaultTaskScheduler({.workerCount = 0}), "configuration is stored");
        TaskScheduler& scheduler = DefaultTaskScheduler();
        Require(scheduler.workerCount() == 0 && scheduler.schedulingWidth() == 0,
                "no workers and inline width");
        Require(scheduler.threadingDisabledByConfiguration(), "disabled by configuration");
        const std::thread::id caller = std::this_thread::get_id();
        int ranOnCaller = 0;
        {
          TaskScope scope(scheduler);
          for (int i = 0; i < 4; ++i) {
            scope.spawn([&] { ranOnCaller += std::this_thread::get_id() == caller ? 1 : 0; });
          }
        }
        Require(ranOnCaller == 4, "every spawn ran inline on the caller");
        ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(DefaultTaskSchedulerTest, ShutdownJoinsWorkersAndEndsTheDefault) {
  EXPECT_EXIT(ShutdownJoinsWorkersScenario(), ::testing::ExitedWithCode(0), "");
}

TEST_F(DefaultTaskSchedulerTest, UseAfterShutdownFails) {
  EXPECT_DEATH(
      {
        Require(ConfigureDefaultTaskScheduler({.workerCount = 1}), "configuration is stored");
        (void)DefaultTaskScheduler();
        ShutdownDefaultTaskScheduler();
        (void)DefaultTaskScheduler();
      },
      "called after ShutdownDefaultTaskScheduler");
}

TEST_F(DefaultTaskSchedulerTest, ShutdownBeforeFirstUsePreventsCreation) {
  EXPECT_DEATH(
      {
        ShutdownDefaultTaskScheduler();
        Require(!ConfigureDefaultTaskScheduler({.workerCount = 1}),
                "configuration after shutdown is refused");
        (void)DefaultTaskScheduler();
      },
      "called after ShutdownDefaultTaskScheduler");
}

TEST_F(DefaultTaskSchedulerTest, ShutdownWithALiveScopeFails) {
  EXPECT_DEATH(
      {
        Require(ConfigureDefaultTaskScheduler({.workerCount = 1}), "configuration is stored");
        TaskScope scope(DefaultTaskScheduler());
        ShutdownDefaultTaskScheduler();
      },
      "destroyed with a live TaskScope");
}

#if DONNER_THREADING_ENABLED
// Concurrent first use; with threading compiled out, callers do not overlap.

/// A one-shot signal, waited for under the hang guard.
class Signal {
public:
  void set() {
    std::lock_guard lock(mutex_);
    set_ = true;
    cv_.notify_all();
  }

  /// @return False if the signal was not set within the hang guard.
  [[nodiscard]] bool wait() {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, tests::kHangGuard, [this] { return set_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool set_ = false;
};

// Holds the first creator inside the creation lock until a second caller has started, then
// delays it, so the second caller's fast path has already missed when the first one publishes.
std::atomic<int> gCreations{0};
Signal* gFirstInCreation = nullptr;
Signal* gSecondCalling = nullptr;

void HoldFirstCreation() {
  if (gCreations.fetch_add(1) == 0) {
    gFirstInCreation->set();
    Require(gSecondCalling->wait(), "the second caller started");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // Injected delay.
  }
}

TEST_F(DefaultTaskSchedulerTest, ConcurrentFirstUseCreatesOneScheduler) {
  EXPECT_EXIT(
      {
        Signal firstInCreation;
        Signal secondCalling;
        gFirstInCreation = &firstInCreation;
        gSecondCalling = &secondCalling;
        detail::SetDefaultTaskSchedulerCreationHook(&HoldFirstCreation);
        Require(ConfigureDefaultTaskScheduler({.workerCount = 1}), "configuration is stored");

        std::atomic<TaskScheduler*> seenBySecond{nullptr};
        std::thread second([&] {
          Require(firstInCreation.wait(), "the first caller reached creation");
          secondCalling.set();
          seenBySecond.store(&DefaultTaskScheduler());
        });
        TaskScheduler* const seenByFirst = &DefaultTaskScheduler();
        second.join();
        Require(gCreations.load() == 1, "exactly one creation");
        Require(seenBySecond.load() == seenByFirst, "both callers got the same scheduler");
        ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(DefaultTaskSchedulerTest, FastPathCallerSeesTheConstructedScheduler) {
  EXPECT_EXIT(
      {
        Require(ConfigureDefaultTaskScheduler({.workerCount = 2}), "configuration is stored");
        // Relaxed on purpose: the reader learns that the scheduler exists without synchronizing
        // with its creator, so only the fast path's acquire load orders the construction before
        // the reader's use of it. ThreadSanitizer reports a race if that load is relaxed.
        std::atomic<bool> created{false};
        std::size_t seen = 0;
        std::thread reader([&] {
          const tests::HangGuard guard;
          while (!created.load(std::memory_order_relaxed) && guard.active()) {
            std::this_thread::yield();
          }
          Require(created.load(std::memory_order_relaxed), "the scheduler was created");
          seen = DefaultTaskScheduler().workerCount();
        });
        (void)DefaultTaskScheduler();
        created.store(true, std::memory_order_relaxed);
        reader.join();
        Require(seen == 2, "the reader saw the configured workers");
        ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(DefaultTaskSchedulerTest, ConfigurationReachesAnotherThreadsFirstUse) {
  EXPECT_EXIT(
      {
        // Relaxed on purpose, as above: only the creation lock orders the stored options before
        // the other thread's creation. ThreadSanitizer reports a race if configure skips it.
        std::atomic<bool> configured{false};
        std::size_t workers = 0;
        std::thread creator([&] {
          const tests::HangGuard guard;
          while (!configured.load(std::memory_order_relaxed) && guard.active()) {
            std::this_thread::yield();
          }
          Require(configured.load(std::memory_order_relaxed), "the options were configured");
          workers = DefaultTaskScheduler().workerCount();
        });
        Require(ConfigureDefaultTaskScheduler({.workerCount = 3}), "configuration is stored");
        configured.store(true, std::memory_order_relaxed);
        creator.join();
        Require(workers == 3, "the creating thread used the configured options");
        ShutdownDefaultTaskScheduler();
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}

#endif  // DONNER_THREADING_ENABLED

}  // namespace
}  // namespace donner::tasks
