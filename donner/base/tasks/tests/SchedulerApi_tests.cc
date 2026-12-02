/// @file
/// The public scheduler API at zero, one and four workers and in seeded mode. The same cases run
/// with threading compiled out, where every configuration runs inline on the caller and the
/// results are the same.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/ThreadingConfig.h"
#include "donner/base/tasks/AsyncTaskScope.h"
#include "donner/base/tasks/ParallelFor.h"
#include "donner/base/tasks/Task.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tasks/TaskScope.h"
#include "donner/base/tests/StallGuard.h"

namespace donner::tasks {
namespace {

/// One scheduler configuration under test.
struct Mode {
  const char* name;
  std::size_t workers;
  std::optional<std::uint64_t> seed;

  TaskSchedulerOptions options() const { return {.workerCount = workers, .seed = seed}; }

  /// Workers that start: none when seeded or with threading compiled out.
  std::size_t expectedWorkers() const { return kThreadingEnabled && !seed ? workers : 0; }

  /// Scheduling width: four when seeded, and zero with threading compiled out.
  std::size_t expectedWidth() const {
    if (!kThreadingEnabled) {
      return 0;
    }
    return seed ? 4 : workers;
  }
};

std::ostream& operator<<(std::ostream& os, const Mode& mode) {
  return os << mode.name;
}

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

/// A root coroutine started at once. It signals once it is suspended at its end, so the test may
/// then destroy its frame from the test thread.
class Root {
public:
  struct promise_type {
    Signal* done = nullptr;

    promise_type(TaskScheduler&, Signal& signal, auto&&...) : done(&signal) {}

    Root get_return_object() {
      return Root(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    auto final_suspend() noexcept {
      struct Final {
        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<promise_type> handle) const noexcept {
          handle.promise().done->set();
        }
        void await_resume() const noexcept {}
      };
      return Final{};
    }
    void return_void() noexcept {}
    [[noreturn]] void unhandled_exception() noexcept { std::abort(); }
  };

  Root(Root&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;
  Root& operator=(Root&&) = delete;
  ~Root() {
    if (handle_) {
      handle_.destroy();
    }
  }

private:
  explicit Root(std::coroutine_handle<promise_type> handle) : handle_(handle) {}
  std::coroutine_handle<promise_type> handle_;
};

Task<int> Fibonacci(TaskScheduler& scheduler, int n) {
  if (n < 2) {
    co_return n;
  }
  const int a = co_await Fibonacci(scheduler, n - 1);
  const int b = co_await Fibonacci(scheduler, n - 2);
  co_return a + b;
}

Root ComputeAsync(TaskScheduler& scheduler, Signal& /*done*/, int& fibonacci,
                  std::vector<int>& slots) {
  co_await scheduler.schedule();
  fibonacci = co_await Fibonacci(scheduler, 12);
  AsyncTaskScope scope(scheduler);
  for (std::size_t i = 0; i < slots.size(); ++i) {
    scope.spawn([&slots, i] { slots[i] += static_cast<int>(i); });
  }
  co_await scope.join();
}

Root StopAsyncScope(TaskScheduler& scheduler, Signal& /*done*/, bool& before, bool& after,
                    std::atomic<int>& ran) {
  AsyncTaskScope scope(scheduler);
  before = scope.stopRequested();
  scope.requestStop();
  after = scope.stopRequested();
  for (int i = 0; i < 8; ++i) {
    scope.spawn([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
  }
  co_await scope.join();
}

int SerialFibonacci(int n) {
  return n < 2 ? n : SerialFibonacci(n - 1) + SerialFibonacci(n - 2);
}

int JoinFibonacci(TaskScheduler& scheduler, int n) {
  if (n < 2) {
    return n;
  }
  int a = 0;
  int b = 0;
  Join(
      scheduler, [&] { a = JoinFibonacci(scheduler, n - 1); },
      [&] { b = JoinFibonacci(scheduler, n - 2); });
  return a + b;
}

class SchedulerApiTest : public ::testing::TestWithParam<Mode> {};

TEST_P(SchedulerApiTest, ReportsWorkersWidthAndAdoption) {
  TaskScheduler scheduler(GetParam().options());
  EXPECT_EQ(scheduler.workerCount(), GetParam().expectedWorkers());
  EXPECT_EQ(scheduler.schedulingWidth(), GetParam().expectedWidth());
  EXPECT_EQ(scheduler.threadingDisabledByConfiguration(),
            !kThreadingEnabled || GetParam().workers == 0);
  const AdoptedThread adopted = scheduler.adopt();
  EXPECT_EQ(static_cast<bool>(adopted), GetParam().expectedWorkers() != 0);
}

TEST_P(SchedulerApiTest, ScopeRunsEverySpawnOnce) {
  TaskScheduler scheduler(GetParam().options());
  std::vector<int> slots(1000, 0);
  {
    TaskScope scope(scheduler);
    for (std::size_t i = 0; i < slots.size(); ++i) {
      scope.spawn([&slots, i] { ++slots[i]; });
    }
    scope.wait();
  }
  EXPECT_EQ(slots, std::vector<int>(1000, 1));
}

TEST_P(SchedulerApiTest, TasksSpawnIntoTheirScope) {
  TaskScheduler scheduler(GetParam().options());
  std::vector<int> leaves(64, 0);
  {
    TaskScope scope(scheduler);
    for (std::size_t i = 0; i < 8; ++i) {
      scope.spawn([&scope, &leaves, i] {
        for (std::size_t j = 0; j < 8; ++j) {
          scope.spawn([&leaves, index = i * 8 + j] { ++leaves[index]; });
        }
      });
    }
  }
  EXPECT_EQ(leaves, std::vector<int>(64, 1));
}

TEST_P(SchedulerApiTest, TrySpawnQueuesOnlyWithSchedulingWidth) {
  TaskScheduler scheduler(GetParam().options());
  int ran = 0;
  bool queued = false;
  {
    TaskScope scope(scheduler);
    queued = scope.trySpawn([&ran] { ++ran; });
  }
  EXPECT_EQ(queued, GetParam().expectedWidth() != 0);
  EXPECT_EQ(ran, queued ? 1 : 0);
}

TEST_P(SchedulerApiTest, JoinComputesTheSerialResult) {
  TaskScheduler scheduler(GetParam().options());
  EXPECT_EQ(JoinFibonacci(scheduler, 16), SerialFibonacci(16));
}

TEST_P(SchedulerApiTest, ParallelForCoversEachIndexOnce) {
  TaskScheduler scheduler(GetParam().options());
  constexpr std::size_t kCount = 100000;
  std::vector<std::atomic<int>> visits(kCount);
  ParallelFor(scheduler, 0, kCount, 7, [&visits](std::size_t first, std::size_t last) {
    for (std::size_t i = first; i < last; ++i) {
      visits[i].fetch_add(1, std::memory_order_relaxed);
    }
  });
  for (std::size_t i = 0; i < kCount; ++i) {
    ASSERT_EQ(visits[i].load(), 1) << "index " << i;
  }

  int calls = 0;
  ParallelFor(scheduler, 5, 5, 1, [&calls](std::size_t, std::size_t) { ++calls; });
  EXPECT_EQ(calls, 0) << "an empty range calls nothing";
}

TEST_P(SchedulerApiTest, StopRequestEndsTheWait) {
  TaskScheduler scheduler(GetParam().options());
  std::atomic<int> ran{0};
  TaskScope scope(scheduler);
  scope.requestStop();
  for (int i = 0; i < 16; ++i) {
    scope.spawn([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
  }
  scope.wait();
  EXPECT_TRUE(scope.stopRequested());
  EXPECT_LE(ran.load(), 16);
  if (GetParam().expectedWidth() == 0) {
    EXPECT_EQ(ran.load(), 16) << "inline spawns are never skipped";
  }
}

TEST_P(SchedulerApiTest, CoroutinesComputeTheSerialResult) {
  TaskScheduler scheduler(GetParam().options());
  Signal done;
  int fibonacci = 0;
  std::vector<int> slots(32, 0);
  {
    const Root root = ComputeAsync(scheduler, done, fibonacci, slots);
    ASSERT_TRUE(done.wait()) << "the coroutine did not finish within the hang guard";
  }
  EXPECT_EQ(fibonacci, SerialFibonacci(12));
  for (std::size_t i = 0; i < slots.size(); ++i) {
    EXPECT_EQ(slots[i], static_cast<int>(i)) << "slot " << i;
  }
}

TEST_P(SchedulerApiTest, AsyncStopRequestIsRecordedAndInlineSpawnsRun) {
  TaskScheduler scheduler(GetParam().options());
  Signal done;
  bool before = true;
  bool after = false;
  std::atomic<int> ran{0};
  {
    const Root root = StopAsyncScope(scheduler, done, before, after, ran);
    ASSERT_TRUE(done.wait()) << "the coroutine did not finish within the hang guard";
  }
  EXPECT_FALSE(before);
  EXPECT_TRUE(after) << "stopRequested() reflects requestStop()";
  EXPECT_LE(ran.load(), 8);
  if (GetParam().expectedWidth() == 0) {
    EXPECT_EQ(ran.load(), 8) << "inline spawns are never skipped";
  }
}

TEST_P(SchedulerApiTest, IsCurrentThreadWorkerReflectsWorkerThreadsOnly) {
  TaskScheduler scheduler(GetParam().options());
  EXPECT_THAT(TaskScheduler::IsCurrentThreadWorker(), ::testing::IsFalse());
  {
    const AdoptedThread adopted = scheduler.adopt();
    (void)adopted;
    EXPECT_THAT(TaskScheduler::IsCurrentThreadWorker(), ::testing::IsFalse());
  }
  std::atomic<int> sawWorker{0};
  std::atomic<int> sawNonWorker{0};
  {
    TaskScope scope(scheduler);
    for (int i = 0; i < 16; ++i) {
      scope.spawn([&] {
        if (TaskScheduler::IsCurrentThreadWorker()) {
          sawWorker.fetch_add(1, std::memory_order_relaxed);
        } else {
          sawNonWorker.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
  }
  EXPECT_THAT(sawWorker.load() + sawNonWorker.load(), ::testing::Eq(16));
  if (scheduler.workerCount() > 0) {
    EXPECT_THAT(sawWorker.load(), ::testing::Eq(16))
        << "external creator spawns must execute on worker threads";
    EXPECT_THAT(sawNonWorker.load(), ::testing::Eq(0));
  } else {
    EXPECT_THAT(sawWorker.load(), ::testing::Eq(0));
    EXPECT_THAT(sawNonWorker.load(), ::testing::Eq(16));
  }
}

TEST(SchedulerApiDefaultsTest, DefaultWorkerCountIsZeroOnlyWhenCompiledOut) {
  if (kThreadingEnabled) {
    EXPECT_GE(DefaultWorkerCount(), 1u);
    EXPECT_LE(DefaultWorkerCount(), 32u);
  } else {
    EXPECT_EQ(DefaultWorkerCount(), 0u);
  }
}

TEST(SchedulerApiDefaultsTest, BuildMatchesTheTestVariant) {
  // The test target and its compiled-out variant state the build they expect, so a header that
  // disagrees with the setting, or a transition that left threading on, fails here. A wrapper
  // that does not forward the variable skips the check.
  const char* expected = std::getenv("DONNER_EXPECT_THREADING_ENABLED");
  if (expected == nullptr) {
    GTEST_SKIP() << "This run does not state the expected build";
  }
  EXPECT_EQ(kThreadingEnabled, std::string(expected) == "1");
}

INSTANTIATE_TEST_SUITE_P(Modes, SchedulerApiTest,
                         ::testing::Values(Mode{"ZeroWorkers", 0, std::nullopt},
                                           Mode{"OneWorker", 1, std::nullopt},
                                           Mode{"FourWorkers", 4, std::nullopt},
                                           Mode{"Seeded", 0, std::uint64_t{11}}),
                         [](const auto& info) { return std::string(info.param.name); });

}  // namespace
}  // namespace donner::tasks
