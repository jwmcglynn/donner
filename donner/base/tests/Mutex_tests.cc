#include "donner/base/Mutex.h"

#include <gtest/gtest.h>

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

TEST(MutexTest, IsTheStandardMutexOnlyWhenThreaded) {
  EXPECT_EQ((std::is_same_v<Mutex, std::mutex>), kThreadingEnabled);
  EXPECT_EQ((std::is_same_v<OnceFlag, std::once_flag>), kThreadingEnabled);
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
  ASSERT_TRUE(mutex.try_lock());
  mutex.unlock();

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
TEST(MutexTest, CompiledOutLockHoldsNothing) {
  Mutex mutex;
  mutex.lock();
  EXPECT_TRUE(mutex.try_lock());
  mutex.unlock();
  mutex.unlock();
}
#endif

#if DONNER_THREADING_ENABLED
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
