/// @file
/// The renderer's choice of scheduler for the style cascade: scheduled passes run only when the
/// caller passes a scheduler it can use, and only logical work is invariant across worker
/// schedules. These cases run real workers, so they also run under ThreadSanitizer.

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <future>
#include <optional>
#include <string>
#include <thread>

#include "donner/base/ThreadingConfig.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tasks/TaskScope.h"
#include "donner/base/tests/StallGuard.h"
#include "donner/benchmarks/CssCascadeScenes.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::benchmarks {
namespace {

std::string WideRenderFixture() {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'>";
  for (int i = 0; i < 1050; ++i) {
    source += "<rect width='1' height='1'/>";
  }
  return source + "</svg>";
}

/// These cases assert that the pass scheduled work, which needs threading compiled in.
class CascadeRendererOptions : public testing::Test {
protected:
  void SetUp() override {
    if (!kThreadingEnabled) {
      GTEST_SKIP() << "Threading is compiled out, so no work is scheduled";
    }
  }
};

TEST_F(CascadeRendererOptions, SchedulingIsSelectedByTheCaller) {
  const auto source = WideRenderFixture();
  auto serial = ParseCascadeDocument(source);
  auto scheduled = ParseCascadeDocument(source);
  ASSERT_TRUE(serial && scheduled);
  svg::Renderer serialRenderer(svg::RendererOptions{.threading = svg::RendererThreading::Serial});
  serialRenderer.draw(*serial);
  tasks::TaskScheduler scheduler({.workerCount = 2});
  svg::Renderer parallelRenderer(svg::RendererOptions{.scheduler = &scheduler});
  parallelRenderer.draw(*scheduled);
  const auto& reference = serial->registry().ctx().get<svg::components::StyleCascadeMetrics>();
  const auto& actual = scheduled->registry().ctx().get<svg::components::StyleCascadeMetrics>();
  EXPECT_EQ(reference.scheduledPasses, 0u);
  EXPECT_GT(actual.scheduledPasses, 0u);
  EXPECT_GT(actual.replayedSelectorTraces, 1000u);
  // Stealing may change physical hits, misses, skipped parses and registry copies.
  EXPECT_TRUE(actual.counters.sameLogicalWork(reference.counters));
}

TEST_F(CascadeRendererOptions, WorkerDrawFallsBackOnlyForItsOwnScheduler) {
  tasks::TaskScheduler caller({.workerCount = 2});
  tasks::TaskScheduler other({.workerCount = 2});
  tasks::TaskScope scope(caller);
  const auto submitter = std::this_thread::get_id();
  for (auto* borrowed : {&caller, &other}) {
    std::optional<std::uint64_t> scheduledPasses;
    ASSERT_TRUE(scope.trySpawn([&] {
      EXPECT_NE(std::this_thread::get_id(), submitter);
      auto document = ParseCascadeDocument(WideRenderFixture());
      ASSERT_TRUE(document);
      svg::Renderer renderer(svg::RendererOptions{.scheduler = borrowed});
      renderer.draw(*document);
      const auto access = document->readAccess();
      const auto& metrics = access.registry().ctx().get<svg::components::StyleCascadeMetrics>();
      scheduledPasses = metrics.scheduledPasses;
    }));
    scope.wait();
    ASSERT_TRUE(scheduledPasses);
    EXPECT_EQ(*scheduledPasses, borrowed == &caller ? 0u : 1u);
  }
}

TEST_F(CascadeRendererOptions, SeededDrawLeavesOtherScopeQueued) {
  tasks::TaskScheduler scheduler({.workerCount = 0, .seed = 7123});
  auto document = ParseCascadeDocument(WideRenderFixture());
  ASSERT_TRUE(document);
  bool earlierRan = false;
  tasks::TaskScope earlier(scheduler);
  ASSERT_TRUE(earlier.trySpawn([&] { earlierRan = true; }));
  svg::Renderer renderer(svg::RendererOptions{.scheduler = &scheduler});
  renderer.draw(*document);
  EXPECT_FALSE(earlierRan);
  const auto& metrics = document->registry().ctx().get<svg::components::StyleCascadeMetrics>();
  EXPECT_EQ(metrics.scheduledPasses, 1u);
  earlier.wait();
  EXPECT_TRUE(earlierRan);
}

TEST_F(CascadeRendererOptions, AdoptedDrawLeavesOlderDequeWorkQueued) {
  tasks::TaskScheduler scheduler({.workerCount = 1});
  auto document = ParseCascadeDocument(WideRenderFixture());
  ASSERT_TRUE(document);
  std::promise<void> occupied;
  std::promise<void> release;
  auto entered = occupied.get_future();
  auto done = release.get_future();
  std::thread blocker([&] {
    tasks::TaskScope scope(scheduler);
    scope.spawn([&] {
      occupied.set_value();
      EXPECT_EQ(done.wait_for(tests::kHangGuard), std::future_status::ready);
    });
  });
  if (entered.wait_for(tests::kHangGuard) == std::future_status::ready) {
    auto adopted = scheduler.adopt();
    EXPECT_TRUE(adopted);
    if (adopted) {
      std::atomic<bool> earlierRan = false;
      tasks::TaskScope earlier(scheduler);
      EXPECT_TRUE(earlier.trySpawn([&] { earlierRan = true; }));
      svg::Renderer renderer(svg::RendererOptions{.scheduler = &scheduler});
      renderer.draw(*document);
      EXPECT_FALSE(earlierRan.load());
      const auto& metrics = document->registry().ctx().get<svg::components::StyleCascadeMetrics>();
      EXPECT_EQ(metrics.scheduledPasses, 1u);
      earlier.wait();
      EXPECT_TRUE(earlierRan.load());
    }
  } else {
    ADD_FAILURE() << "The scheduler worker did not enter the blocking fixture";
  }
  release.set_value();
  blocker.join();
}

}  // namespace
}  // namespace donner::benchmarks
