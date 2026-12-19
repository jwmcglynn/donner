#include "donner/gpu/browser/BrowserGpuOwnerInlineBudget.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <numeric>
#include <vector>

namespace donner::gpu::browser {
namespace {

using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::IsFalse;
using ::testing::IsTrue;

TEST(BrowserGpuCompletionRequestTest, CannotReplaceAnOutstandingLogicalDevice) {
  BrowserGpuCompletionRequest request;
  int posts = 0;
  const auto notify = [&] {
    ++posts;
    return true;
  };
  EXPECT_THAT(request.request(0, notify), IsFalse());
  EXPECT_THAT(request.request(8, notify), IsTrue());
  EXPECT_THAT(request.request(8, notify), IsTrue());
  EXPECT_THAT(request.request(9, notify), IsFalse());
  EXPECT_THAT(posts, Eq(1));
  EXPECT_THAT(request.pending(), IsTrue());
  EXPECT_THAT(request.take(), Eq(8u));
  EXPECT_THAT(request.pending(), IsFalse());
  EXPECT_THAT(request.request(9, notify), IsTrue());
  EXPECT_THAT(posts, Eq(2));
  EXPECT_THAT(request.take(), Eq(9u));
}

TEST(BrowserGpuCompletionRequestTest, FailedPostAllowsImmediateRetryAndEarlyDelivery) {
  BrowserGpuCompletionRequest request;
  EXPECT_THAT(request.request(7, [] { return false; }), IsFalse());
  EXPECT_THAT(request.pending(), IsFalse());
  EXPECT_THAT(request.take(), Eq(0u));
  const auto deliver = [&] {
    EXPECT_THAT(request.take(), Eq(7u));
    return true;
  };
  EXPECT_THAT(request.request(7, deliver), IsTrue());
  EXPECT_THAT(request.pending(), IsFalse());
}

struct RecordedTask {
  std::size_t id = 0;
  double durationMs = 0.0;
  double* clockMs = nullptr;
  std::vector<std::size_t>* order = nullptr;
  BrowserGpuTask task{};
};

void RunRecordedTask(void* context) {
  auto& entry = *static_cast<RecordedTask*>(context);
  if (entry.clockMs != nullptr) {
    *entry.clockMs += entry.durationMs;
  }
  entry.order->push_back(entry.id);
}

TEST(BrowserGpuOwnerInlineBudgetTests, CountLimitRefusesAfter32AndPulseRunsRefusedInOrder) {
  BrowserGpuOwnerInlineBudget budget;
  double clockMs = 10.0;
  const auto nowMs = [&] { return clockMs; };
  std::size_t pulsesScheduled = 0;
  const auto schedulePulse = [&] { ++pulsesScheduled; };

  constexpr std::size_t kTotalRequests = 40;
  std::vector<std::size_t> order;
  std::vector<RecordedTask> tasks(kTotalRequests);
  for (std::size_t i = 0; i < kTotalRequests; ++i) {
    tasks[i].id = i + 1;
    tasks[i].order = &order;
    tasks[i].task.callback = &RunRecordedTask;
    tasks[i].task.context = &tasks[i];
  }

  // Deliver 40 requests within one owner task without an intervening pulse.
  for (std::size_t i = 0; i < kTotalRequests; ++i) {
    const BrowserGpuOwnerInlineBudget::EnqueueResult result =
        budget.enqueue(tasks[i].task, nowMs, schedulePulse);
    if (i < BrowserGpuOwnerInlineBudget::kMaximumInlineCalls) {
      EXPECT_THAT(result.ranInline, IsTrue());
      EXPECT_THAT(result.count, Eq(1u));
      EXPECT_THAT(result.epochCalls, Eq(i + 1));
    } else {
      EXPECT_THAT(result.ranInline, IsFalse());
      EXPECT_THAT(result.count, Eq(0u));
    }
  }

  EXPECT_THAT(pulsesScheduled, Eq(1u));
  EXPECT_THAT(budget.pulseScheduled(), IsTrue());
  EXPECT_THAT(budget.empty(), IsFalse());
  EXPECT_THAT(budget.inlineCalls(), Eq(BrowserGpuOwnerInlineBudget::kMaximumInlineCalls));
  ASSERT_THAT(order.size(), Eq(32u));

  // The next owner pulse renews the budget and executes the 8 refused requests in FIFO order.
  const BrowserGpuOwnerInlineBudget::PulseResult pulseResult = budget.pulse(nowMs, schedulePulse);
  EXPECT_THAT(pulseResult.executed, IsTrue());
  EXPECT_THAT(pulseResult.count, Eq(8u));
  EXPECT_THAT(budget.empty(), IsTrue());
  EXPECT_THAT(budget.inlineCalls(), Eq(0u));

  std::vector<std::size_t> expectedOrder(kTotalRequests);
  std::iota(expectedOrder.begin(), expectedOrder.end(), 1u);
  EXPECT_THAT(order, Eq(expectedOrder));

  // After pulse renewal, a new request runs inline again.
  RecordedTask afterPulse{
      .id = 41, .order = &order, .task = BrowserGpuTask{&RunRecordedTask, nullptr, nullptr}};
  afterPulse.task.context = &afterPulse;
  const BrowserGpuOwnerInlineBudget::EnqueueResult renewed =
      budget.enqueue(afterPulse.task, nowMs, schedulePulse);
  EXPECT_THAT(renewed.ranInline, IsTrue());
  EXPECT_THAT(renewed.count, Eq(1u));
  EXPECT_THAT(renewed.epochCalls, Eq(1u));
  EXPECT_THAT(order.back(), Eq(41u));
}

TEST(BrowserGpuOwnerInlineBudgetTests, TimeLimitRefusesAfter2MsAndPulseRunsRefusedInOrder) {
  BrowserGpuOwnerInlineBudget budget;
  double clockMs = 100.0;
  const auto nowMs = [&] { return clockMs; };
  std::size_t pulsesScheduled = 0;
  const auto schedulePulse = [&] { ++pulsesScheduled; };

  std::vector<std::size_t> order;
  std::vector<RecordedTask> tasks(4);
  for (std::size_t i = 0; i < tasks.size(); ++i) {
    tasks[i].id = i + 1;
    tasks[i].clockMs = &clockMs;
    tasks[i].order = &order;
    tasks[i].task.callback = &RunRecordedTask;
    tasks[i].task.context = &tasks[i];
  }
  // First callback exceeds the 2 ms inline epoch budget on its own.
  tasks[0].durationMs = 2.5;

  const BrowserGpuOwnerInlineBudget::EnqueueResult first =
      budget.enqueue(tasks[0].task, nowMs, schedulePulse);
  EXPECT_THAT(first.ranInline, IsTrue());
  EXPECT_THAT(first.count, Eq(1u));
  EXPECT_THAT(first.elapsedMs, Eq(2.5));
  EXPECT_THAT(order, ElementsAre(1u));

  // Subsequent requests arriving before the pulse are refused inline and queued in order.
  for (std::size_t i = 1; i < tasks.size(); ++i) {
    const BrowserGpuOwnerInlineBudget::EnqueueResult refused =
        budget.enqueue(tasks[i].task, nowMs, schedulePulse);
    EXPECT_THAT(refused.ranInline, IsFalse());
    EXPECT_THAT(refused.count, Eq(0u));
  }
  EXPECT_THAT(order, ElementsAre(1u));
  EXPECT_THAT(pulsesScheduled, Eq(1u));
  EXPECT_THAT(budget.empty(), IsFalse());

  // The pulse renews the time budget and runs the refused requests in exact FIFO order.
  const BrowserGpuOwnerInlineBudget::PulseResult pulseResult = budget.pulse(nowMs, schedulePulse);
  EXPECT_THAT(pulseResult.executed, IsTrue());
  EXPECT_THAT(pulseResult.count, Eq(3u));
  EXPECT_THAT(budget.empty(), IsTrue());
  EXPECT_THAT(budget.inlineMs(), Eq(0.0));
  EXPECT_THAT(order, ElementsAre(1u, 2u, 3u, 4u));

  // A request arriving after the pulse runs inline again.
  RecordedTask afterPulse{
      .id = 5, .order = &order, .task = BrowserGpuTask{&RunRecordedTask, nullptr, nullptr}};
  afterPulse.task.context = &afterPulse;
  const BrowserGpuOwnerInlineBudget::EnqueueResult renewed =
      budget.enqueue(afterPulse.task, nowMs, schedulePulse);
  EXPECT_THAT(renewed.ranInline, IsTrue());
  EXPECT_THAT(renewed.count, Eq(1u));
  EXPECT_THAT(order, ElementsAre(1u, 2u, 3u, 4u, 5u));
}

TEST(BrowserGpuOwnerInlineBudgetTests, CumulativeAndExact2MsBoundaryRefuseInlineDispatch) {
  BrowserGpuOwnerInlineBudget budget;
  double clockMs = 0.0;
  const auto nowMs = [&] { return clockMs; };
  std::size_t pulsesScheduled = 0;
  const auto schedulePulse = [&] { ++pulsesScheduled; };

  std::vector<std::size_t> order;
  std::vector<RecordedTask> tasks(4);
  for (std::size_t i = 0; i < tasks.size(); ++i) {
    tasks[i].id = i + 1;
    tasks[i].clockMs = &clockMs;
    tasks[i].order = &order;
    tasks[i].task.callback = &RunRecordedTask;
    tasks[i].task.context = &tasks[i];
  }
  // Two callbacks accumulate to 2.1 ms (> 2.0 ms), so the third is refused inline.
  tasks[0].durationMs = 1.1;
  tasks[1].durationMs = 1.0;

  EXPECT_THAT(budget.enqueue(tasks[0].task, nowMs, schedulePulse).ranInline, IsTrue());
  EXPECT_THAT(budget.enqueue(tasks[1].task, nowMs, schedulePulse).ranInline, IsTrue());
  EXPECT_THAT(budget.enqueue(tasks[2].task, nowMs, schedulePulse).ranInline, IsFalse());
  EXPECT_THAT(order, ElementsAre(1u, 2u));

  const BrowserGpuOwnerInlineBudget::PulseResult firstPulse = budget.pulse(nowMs, schedulePulse);
  EXPECT_THAT(firstPulse.executed, IsTrue());
  EXPECT_THAT(firstPulse.count, Eq(1u));
  EXPECT_THAT(order, ElementsAre(1u, 2u, 3u));

  // Exact 2.0 ms boundary: a 2.0 ms callback exhausts the `< 2.0` budget so the next is refused.
  order.clear();
  clockMs = 10.0;
  tasks[0].durationMs = 2.0;
  tasks[1].durationMs = 0.0;
  EXPECT_THAT(budget.enqueue(tasks[0].task, nowMs, schedulePulse).ranInline, IsTrue());
  EXPECT_THAT(budget.enqueue(tasks[1].task, nowMs, schedulePulse).ranInline, IsFalse());
  EXPECT_THAT(order, ElementsAre(1u));

  const BrowserGpuOwnerInlineBudget::PulseResult secondPulse = budget.pulse(nowMs, schedulePulse);
  EXPECT_THAT(secondPulse.executed, IsTrue());
  EXPECT_THAT(secondPulse.count, Eq(1u));
  EXPECT_THAT(order, ElementsAre(1u, 2u));
}

TEST(BrowserGpuOwnerInlineBudgetTests, BeforeFrameStopsAtBudgetAndLeavesInlineEpochUntouched) {
  BrowserGpuOwnerInlineBudget budget;
  double clockMs = 50.0;
  const auto nowMs = [&] { return clockMs; };
  std::size_t pulsesScheduled = 0;
  const auto schedulePulse = [&] { ++pulsesScheduled; };

  std::vector<std::size_t> order;
  constexpr std::size_t kQueued = 35;
  std::vector<RecordedTask> tasks(kQueued);
  for (std::size_t i = 0; i < kQueued; ++i) {
    tasks[i].id = i + 1;
    tasks[i].clockMs = &clockMs;
    tasks[i].order = &order;
    tasks[i].task.callback = &RunRecordedTask;
    tasks[i].task.context = &tasks[i];
  }

  // Enqueue while a canvas frame is active so all 35 tasks stay queued.
  budget.setCanvasFrameActive(true, schedulePulse);
  for (RecordedTask& entry : tasks) {
    EXPECT_THAT(budget.enqueue(entry.task, nowMs, schedulePulse).ranInline, IsFalse());
  }
  EXPECT_THAT(pulsesScheduled, Eq(0u));
  budget.setCanvasFrameActive(false, schedulePulse);
  EXPECT_THAT(pulsesScheduled, Eq(1u));

  // Before-frame slice executes at most 32 callbacks and leaves inline epoch counters at 0.
  const BrowserGpuOwnerInlineBudget::BatchResult firstSlice =
      budget.executeReadyBatch(/*beforeFrame=*/true, nowMs, schedulePulse);
  EXPECT_THAT(firstSlice.count, Eq(32u));
  EXPECT_THAT(budget.inlineCalls(), Eq(0u));
  EXPECT_THAT(budget.inlineMs(), Eq(0.0));
  EXPECT_THAT(budget.empty(), IsFalse());
  EXPECT_THAT(order.size(), Eq(32u));

  // Next before-frame slice with a 2.5 ms task stops after that task and leaves the remaining 2.
  tasks[32].durationMs = 2.5;
  const BrowserGpuOwnerInlineBudget::BatchResult secondSlice =
      budget.executeReadyBatch(/*beforeFrame=*/true, nowMs, schedulePulse);
  EXPECT_THAT(secondSlice.count, Eq(1u));
  EXPECT_THAT(budget.empty(), IsFalse());
  EXPECT_THAT(order.size(), Eq(33u));

  const BrowserGpuOwnerInlineBudget::PulseResult drain = budget.pulse(nowMs, schedulePulse);
  EXPECT_THAT(drain.executed, IsTrue());
  EXPECT_THAT(drain.count, Eq(2u));
  EXPECT_THAT(budget.empty(), IsTrue());
  std::vector<std::size_t> expected(kQueued);
  std::iota(expected.begin(), expected.end(), 1u);
  EXPECT_THAT(order, Eq(expected));
}

TEST(BrowserGpuOwnerInlineBudgetTests, ReentrantEnqueueAndCanvasFrameDeferPulses) {
  BrowserGpuOwnerInlineBudget budget;
  double clockMs = 0.0;
  const auto nowMs = [&] { return clockMs; };
  std::size_t pulsesScheduled = 0;
  const auto schedulePulse = [&] { ++pulsesScheduled; };

  std::vector<std::size_t> order;
  RecordedTask nested{
      .id = 2, .order = &order, .task = BrowserGpuTask{&RunRecordedTask, nullptr, nullptr}};
  nested.task.context = &nested;

  struct ReentrantContext {
    BrowserGpuOwnerInlineBudget* budget;
    RecordedTask* nested;
    std::vector<std::size_t>* order;
    double* clockMs;
    std::size_t* pulsesScheduled;
    bool nestedRanInline = true;
    bool pulseRanDuringBatch = true;
  } ctx{&budget, &nested, &order, &clockMs, &pulsesScheduled};

  BrowserGpuTask outerTask{
      .callback =
          [](void* raw) {
            auto& c = *static_cast<ReentrantContext*>(raw);
            c.order->push_back(1u);
            const auto now = [&] { return *c.clockMs; };
            const auto pulse = [&] { ++(*c.pulsesScheduled); };
            c.nestedRanInline = c.budget->enqueue(c.nested->task, now, pulse).ranInline;
            c.pulseRanDuringBatch = c.budget->pulse(now, pulse).executed;
          },
      .context = &ctx,
  };

  const BrowserGpuOwnerInlineBudget::EnqueueResult outerResult =
      budget.enqueue(outerTask, nowMs, schedulePulse);
  EXPECT_THAT(outerResult.ranInline, IsTrue());
  EXPECT_THAT(ctx.nestedRanInline, IsFalse());
  EXPECT_THAT(ctx.pulseRanDuringBatch, IsFalse());
  EXPECT_THAT(order, ElementsAre(1u));
  EXPECT_THAT(budget.pulseScheduled(), IsTrue());
  EXPECT_THAT(budget.empty(), IsFalse());

  // A pulse arriving during an active canvas frame is deferred and re-scheduled on frame exit.
  budget.setCanvasFrameActive(true, schedulePulse);
  EXPECT_THAT(budget.pulse(nowMs, schedulePulse).executed, IsFalse());
  const std::size_t pulsesBeforeExit = pulsesScheduled;
  budget.setCanvasFrameActive(false, schedulePulse);
  EXPECT_THAT(pulsesScheduled, Eq(pulsesBeforeExit + 1));

  // Draining executes the reentrantly enqueued task in FIFO order.
  const BrowserGpuOwnerInlineBudget::PulseResult drained = budget.pulse(nowMs, schedulePulse);
  EXPECT_THAT(drained.executed, IsTrue());
  EXPECT_THAT(drained.count, Eq(1u));
  EXPECT_THAT(order, ElementsAre(1u, 2u));

  // A pulse deferred by a canvas frame with an empty queue still schedules on frame exit.
  budget.setCanvasFrameActive(true, schedulePulse);
  EXPECT_THAT(budget.pulse(nowMs, schedulePulse).executed, IsFalse());
  const std::size_t pulsesBeforeEmptyExit = pulsesScheduled;
  budget.setCanvasFrameActive(false, schedulePulse);
  EXPECT_THAT(pulsesScheduled, Eq(pulsesBeforeEmptyExit + 1));
  EXPECT_THAT(budget.pulseScheduled(), IsTrue());

  budget.resetPulseState();
  EXPECT_THAT(budget.pulseScheduled(), IsFalse());
}

}  // namespace
}  // namespace donner::gpu::browser
