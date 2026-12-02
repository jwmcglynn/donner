#include "donner/base/Mutex.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "donner/base/ThreadingConfig.h"

namespace donner {
namespace {

// A function-local static lock, as process-wide state uses it.
Mutex& StaticMutex() {
  static Mutex mutex;
  return mutex;
}

TEST(MutexTest, BuildMatchesTheTestVariant) {
  const char* expected = std::getenv("DONNER_EXPECT_THREADING_ENABLED");
  ASSERT_NE(expected, nullptr);
  EXPECT_EQ(std::string_view(expected), kThreadingEnabled ? "1" : "0");
}

TEST(MutexTest, OnceFlagMatchesStandardOnlyWhenThreaded) {
  EXPECT_EQ((std::is_same_v<OnceFlag, std::once_flag>), kThreadingEnabled);
}

class GuardedCounter {
public:
  void increment() DONNER_EXCLUDES(mutex_) {
    const LockGuard lock(mutex_);
    incrementLocked();
  }

  bool tryIncrement() DONNER_EXCLUDES(mutex_) {
    if (!mutex_.try_lock()) {
      return false;
    }
    incrementLocked();
    mutex_.unlock();
    return true;
  }

  [[nodiscard]] int value() const DONNER_EXCLUDES(mutex_) {
    const LockGuard lock(mutex_);
    return value_;
  }

private:
  void incrementLocked() DONNER_REQUIRES(mutex_) { ++value_; }

  mutable Mutex mutex_;
  int value_ DONNER_GUARDED_BY(mutex_) = 0;
};

TEST(MutexTest, ThreadSafetyAnnotatedCounterAndLockGuard) {
  GuardedCounter counter;
  counter.increment();
  EXPECT_TRUE(counter.tryIncrement());
  EXPECT_EQ(counter.value(), 2);
}

#if !DONNER_THREADING_ENABLED
// Compiled out, a static lock needs neither a guard nor a registered destructor.
static_assert(std::is_trivially_destructible_v<Mutex>);
static_assert(std::is_trivially_destructible_v<OnceFlag>);
constinit Mutex kConstantInitializedMutex;
constinit OnceFlag kConstantInitializedFlag;
#endif

TEST(MutexTest, WorksWithTheStandardGuards) {
  Mutex mutex;
  { std::lock_guard lock(mutex); }
  {
    std::unique_lock lock(mutex);
    EXPECT_TRUE(lock.owns_lock());
    lock.unlock();
    EXPECT_FALSE(lock.owns_lock());
  }
  if (mutex.try_lock()) {
    mutex.unlock();
  } else {
    FAIL() << "Expected uncontended try_lock() to succeed";
  }

  std::lock_guard lock(StaticMutex());
}

TEST(MutexTest, CallOnceRunsTheFirstCallableOnly) {
  OnceFlag flag;
  int first = 0;
  int second = 0;
  CallOnce(flag, [&] { ++first; });
  CallOnce(flag, [&] { ++second; });
  CallOnce(flag, [&] { ++first; });
  EXPECT_EQ(first, 1);
  EXPECT_EQ(second, 0);
}

TEST(MutexTest, CallOnceFlagsAreIndependent) {
  OnceFlag a;
  OnceFlag b;
  int runs = 0;
  CallOnce(a, [&] { ++runs; });
  CallOnce(b, [&] { ++runs; });
  EXPECT_EQ(runs, 2);
}

#if !DONNER_THREADING_ENABLED
// Compiled out, the lock holds nothing: locking it again while held still succeeds.
void ExerciseCompiledOutReentrantLock(Mutex& mutex) DONNER_NO_THREAD_SAFETY_ANALYSIS {
  mutex.lock();
  EXPECT_TRUE(mutex.try_lock());
  mutex.unlock();
  mutex.unlock();
}

TEST(MutexTest, CompiledOutLockHoldsNothing) {
  Mutex mutex;
  ExerciseCompiledOutReentrantLock(mutex);
}
#endif

#if DONNER_THREADING_ENABLED
TEST(MutexTest, ConditionVariableWakesWaiters) {
  Mutex mutex;
  ConditionVariable cv;
  bool ready = false;
  int woken = 0;

  {
    std::unique_lock<Mutex> lock(mutex);
    EXPECT_FALSE(cv.wait_for(lock, std::chrono::milliseconds(1), [&] { return ready; }));
  }

  std::thread worker([&] {
    std::unique_lock<Mutex> lock(mutex);
    cv.wait(lock, [&] { return ready; });
    ++woken;
  });

  {
    const LockGuard lock(mutex);
    ready = true;
  }
  cv.notify_one();
  worker.join();

  const LockGuard lock(mutex);
  EXPECT_EQ(woken, 1);
}

TEST(MutexTest, ConditionVariableWaitUntilAndNotifyAll) {
  Mutex mutex;
  ConditionVariable cv;
  bool release = false;
  int woken = 0;

  {
    std::unique_lock<Mutex> lock(mutex);
    const auto pastDeadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    EXPECT_FALSE(cv.wait_until(lock, pastDeadline, [&] { return release; }));
    EXPECT_EQ(cv.wait_until(lock, pastDeadline), std::cv_status::timeout);
  }

  std::vector<std::thread> waiters;
  waiters.reserve(2);
  for (int i = 0; i < 2; ++i) {
    waiters.emplace_back([&] {
      std::unique_lock<Mutex> lock(mutex);
      while (!release) {
        cv.wait(lock);
      }
      ++woken;
    });
  }

  {
    const LockGuard lock(mutex);
    release = true;
  }
  cv.notify_all();
  for (std::thread& waiter : waiters) {
    waiter.join();
  }

  const LockGuard lock(mutex);
  EXPECT_EQ(woken, 2);
}

// Threaded, the lock excludes and the flag runs its callable once across threads. Run under
// ThreadSanitizer, an unprotected counter here is reported as a race.
TEST(MutexTest, ExcludesAcrossThreads) {
  constexpr int kThreads = 8;
  constexpr int kIncrements = 2000;
  Mutex mutex;
  OnceFlag flag;
  int counter = 0;
  int onceRuns = 0;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      CallOnce(flag, [&] { ++onceRuns; });
      for (int j = 0; j < kIncrements; ++j) {
        std::lock_guard lock(mutex);
        ++counter;
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(counter, kThreads * kIncrements);
  EXPECT_EQ(onceRuns, 1);
}
#endif

}  // namespace
}  // namespace donner
