/// @file
/// Builds each benchmark-only peer scheduler with the repository's flags (exceptions and RTTI off)
/// and checks that it computes a small parallel sum or a recursive fork-join correctly (Taskflow
/// both), before the peer benchmark relies on it.

#include <TaskScheduler.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <utils/JobSystem.h>

#include <atomic>
#include <cstdint>
#include <libfork/core.hpp>
#include <libfork/schedule.hpp>
#include <numeric>
#include <taskflow/algorithm/for_each.hpp>
#include <taskflow/taskflow.hpp>
#include <vector>

namespace donner::benchmarks {
namespace {

using ::testing::Eq;

constexpr int kThreads = 4;
constexpr std::uint32_t kItems = 10000;

/// The sum each peer computes: `i + 1` over every index `i` below \ref kItems.
std::uint64_t ExpectedSum() {
  std::vector<std::uint64_t> values(kItems);
  std::iota(values.begin(), values.end(), std::uint64_t{1});
  return std::accumulate(values.begin(), values.end(), std::uint64_t{0});
}

/// Serial Fibonacci, the reference for the fork-join cases.
int SerialFib(int n) {
  return n < 2 ? n : SerialFib(n - 1) + SerialFib(n - 2);
}

constexpr int kFib = 18;

TEST(PeerSmokeTest, TaskflowForEachIndexAndSubflow) {
  tf::Executor executor(kThreads);
  tf::Taskflow flow;
  std::atomic<std::uint64_t> sum{0};
  int fib = 0;
  flow.for_each_index(std::uint32_t{0}, kItems, std::uint32_t{1},
                      [&](std::uint32_t i) { sum.fetch_add(i + 1); });
  flow.emplace([&](tf::Subflow& subflow) {
    int left = 0;
    subflow.emplace([&] { left = SerialFib(kFib - 1); });
    const int right = SerialFib(kFib - 2);
    subflow.join();
    fib = left + right;
  });
  executor.run(flow).wait();
  EXPECT_THAT(sum.load(), Eq(ExpectedSum()));
  EXPECT_THAT(fib, Eq(SerialFib(kFib)));
}

TEST(PeerSmokeTest, EnkiTsTaskSet) {
  enki::TaskScheduler scheduler;
  scheduler.Initialize(kThreads);
  std::atomic<std::uint64_t> sum{0};
  enki::TaskSet task(kItems, [&](enki::TaskSetPartition range, std::uint32_t /*thread*/) {
    for (std::uint32_t i = range.start; i < range.end; ++i) {
      sum.fetch_add(i + 1);
    }
  });
  scheduler.AddTaskSetToPipe(&task);
  scheduler.WaitforTask(&task);
  EXPECT_THAT(sum.load(), Eq(ExpectedSum()));
}

TEST(PeerSmokeTest, FilamentJobSystemParallelForAndChildren) {
  utils::JobSystem js(kThreads - 1);
  js.adopt();
  std::atomic<std::uint64_t> sum{0};
  auto* root = utils::jobs::parallel_for(
      js, nullptr, 0, kItems,
      [&](std::uint32_t start, std::uint32_t count) {
        for (std::uint32_t i = start; i < start + count; ++i) {
          sum.fetch_add(i + 1);
        }
      },
      utils::jobs::CountSplitter<64>());
  js.runAndWait(root);
  js.emancipate();
  EXPECT_THAT(sum.load(), Eq(ExpectedSum()));
}

inline constexpr auto kLibforkFib = [](auto fib, int n) -> lf::task<int> {
  if (n < 2) {
    co_return n;
  }
  int a = 0;
  int b = 0;
  co_await lf::fork(&a, fib)(n - 1);
  co_await lf::call(&b, fib)(n - 2);
  co_await lf::join;
  co_return a + b;
};

TEST(PeerSmokeTest, LibforkCoroutineForkJoin) {
  lf::lazy_pool pool(kThreads);
  EXPECT_THAT(lf::sync_wait(pool, kLibforkFib, kFib), Eq(SerialFib(kFib)));
}

}  // namespace
}  // namespace donner::benchmarks
