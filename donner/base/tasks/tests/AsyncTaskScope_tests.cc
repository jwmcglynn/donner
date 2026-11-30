#include "donner/base/tasks/AsyncTaskScope.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>

#include "donner/base/Utils.h"
#include "donner/base/tasks/Task.h"
#include "donner/base/tasks/tests/CoroutineTestUtils.h"
#include "donner/base/tasks/tests/SchedulerTestUtils.h"

namespace donner::tasks {

/// Observes join state at scheduler test seams while the scope is alive.
class AsyncTaskScopeTestPeer {
public:
  static bool JoinStarted(const AsyncTaskScope& scope) {
    return scope.joinStarted_.load(std::memory_order_relaxed);
  }

  static bool JoinCompleted(const AsyncTaskScope& scope) { return scope.joinCompleted_; }

  static void MarkJoinStarted(AsyncTaskScope& scope) {
    scope.joinStarted_.store(true, std::memory_order_relaxed);
  }

  /// Tasks spawned and not yet finished, without the join flag.
  static std::uint64_t Count(const AsyncTaskScope& scope) {
    return scope.count_.load(std::memory_order_acquire) & AsyncTaskScope::kCountMask;
  }
};

namespace {

using Peer = TaskSchedulerTestPeer;
using testing::Each;
using testing::Eq;

CoroutineTestRoot WaitForTask(Task<void> task) {
  co_await task;
}

Task<void> JoinTasks(TaskScheduler& scheduler, std::array<int, 8>& results, int& total) {
  AsyncTaskScope scope(scheduler);
  for (std::size_t i = 0; i < results.size(); ++i) {
    scope.spawn([&, i] { results[i] = 7; });
  }
  co_await scope.join();
  for (int result : results) {
    total += result;
  }
}

TEST(AsyncTaskScopeTest, JoinsAndReadsPlainResultsAtEveryWorkerCount) {
  for (std::size_t workers : {0, 1, 4}) {
    SCOPED_TRACE(workers);
    TaskScheduler scheduler(TaskSchedulerOptions{.workerCount = workers});
    std::array<int, 8> results{};
    int total = 0;
    Event done;
    auto root = WaitForTask(JoinTasks(scheduler, results, total));
    root.start(done);
    ASSERT_THAT(done.wait(), Eq(true));
    EXPECT_THAT(total, Eq(56));
    EXPECT_THAT(results, Each(Eq(7)));
    EXPECT_THAT(Peer::LiveScopes(scheduler), Eq(0u));
  }
}

Task<void> SpawnDescendant(TaskScheduler& scheduler, TaskScheduler& scopeScheduler, Gate& work,
                           int& checked) {
  (void)scheduler;
  AsyncTaskScope scope(scopeScheduler);
  int payload = 0;
  scope.spawn([&] {
    work.arriveAndWait();
    scope.spawn([&] { payload = 17; });
  });
  co_await scope.join();
  checked = payload;
}

TEST(AsyncTaskScopeTest, FlatSpawnFromOutstandingWorkRemainsOpenAfterJoinRegisters) {
  Gate work;
  Gate resume;
  StepHooks hooks;
  hooks.holdAt(SchedulerStep::AsyncJoinBeforeEnqueue, 1, &resume);
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 1}, &hooks);
  int checked = 0;
  Event done;
  auto root = WaitForTask(SpawnDescendant(*scheduler, *scheduler, work, checked));
  root.start(done);
  EXPECT_THAT(hooks.count(SchedulerStep::AsyncJoinRegistered), Eq(1));
  work.release();
  const bool aboutToEnqueue = resume.waitForArrival();
  resume.release();
  EXPECT_THAT(aboutToEnqueue, Eq(true));
  ASSERT_THAT(done.wait(), Eq(true));
  EXPECT_THAT(checked, Eq(17));
  EXPECT_THAT(Peer::LiveScopes(*scheduler), Eq(0u));
  EXPECT_THAT(hooks.count(SchedulerStep::AfterPublishPush), Eq(1));
}

/// Uses relaxed flags deliberately: the only synchronizing read of the worker's payload must
/// be the creator's failed join-registration CAS.
class FinishBeforeRegistration : public SchedulerTestHooks {
public:
  void at(SchedulerStep step, std::size_t /*worker*/) override {
    if (step == SchedulerStep::AsyncJoinBeforeRegister) {
      workerMayFinish.store(true, std::memory_order_relaxed);
      observedFinish = PollUntil([&] { return finished.load(std::memory_order_relaxed); });
    } else if (step == SchedulerStep::AsyncJoinFinisherAfterDecrement) {
      finished.store(true, std::memory_order_relaxed);
    } else if (step == SchedulerStep::AsyncJoinRegistered) {
      registered.store(true, std::memory_order_relaxed);
    }
  }

  std::atomic<bool> workerMayFinish{false};
  std::atomic<bool> finished{false};
  std::atomic<bool> registered{false};
  bool observedFinish = false;
  bool observedRegistrationAttempt = false;
};

Task<void> JoinAfterCompletionWins(TaskScheduler& scheduler, FinishBeforeRegistration& hooks,
                                   int& checked) {
  AsyncTaskScope scope(scheduler);
  int payload = 0;
  scope.spawn([&] {
    hooks.observedRegistrationAttempt =
        PollUntil([&] { return hooks.workerMayFinish.load(std::memory_order_relaxed); });
    payload = 41;
  });
  co_await scope.join();
  checked = payload;
}

TEST(AsyncTaskScopeTest, CompletionWinsRegistrationCASAndPublishesPlainPayload) {
  FinishBeforeRegistration hooks;
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 1}, &hooks);
  int checked = 0;
  Event done;
  auto root = WaitForTask(JoinAfterCompletionWins(*scheduler, hooks, checked));
  root.start(done);
  ASSERT_THAT(done.wait(), Eq(true));
  EXPECT_THAT(hooks.observedFinish, Eq(true));
  EXPECT_THAT(hooks.observedRegistrationAttempt, Eq(true));
  EXPECT_THAT(hooks.registered.load(std::memory_order_relaxed), Eq(false));
  EXPECT_THAT(checked, Eq(41));
}

/// Does not publish the continuation through any synchronization other than the join flag.
class RegisterBeforeCompletion : public SchedulerTestHooks {
public:
  void at(SchedulerStep step, std::size_t /*worker*/) override {
    if (step == SchedulerStep::AsyncJoinRegistered) {
      registered.store(true, std::memory_order_relaxed);
    }
  }

  std::atomic<bool> registered{false};
};

Task<void> JoinBeforeCompletionWins(TaskScheduler& scheduler, RegisterBeforeCompletion& hooks,
                                    int& checked, bool& observedRegistration) {
  AsyncTaskScope scope(scheduler);
  int payload = 0;
  scope.spawn([&] {
    observedRegistration =
        PollUntil([&] { return hooks.registered.load(std::memory_order_relaxed); });
    payload = 53;
  });
  co_await scope.join();
  checked = payload;
}

TEST(AsyncTaskScopeTest, RegistrationWinsCASAndPublishesTheContinuation) {
  RegisterBeforeCompletion hooks;
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 1}, &hooks);
  int checked = 0;
  bool observedRegistration = false;
  Event done;
  auto root =
      WaitForTask(JoinBeforeCompletionWins(*scheduler, hooks, checked, observedRegistration));
  root.start(done);
  ASSERT_THAT(done.wait(), Eq(true));
  EXPECT_THAT(observedRegistration, Eq(true));
  EXPECT_THAT(checked, Eq(53));
}

Task<void> JoinAlreadyComplete(TaskScheduler& scheduler, FinishBeforeRegistration& hooks,
                               int& checked) {
  AsyncTaskScope scope(scheduler);
  int payload = 0;
  scope.spawn([&] { payload = 29; });
  hooks.observedFinish = PollUntil([&] { return hooks.finished.load(std::memory_order_relaxed); });
  co_await scope.join();
  checked = payload;
}

TEST(AsyncTaskScopeTest, InitialZeroLoadPublishesPlainPayloadWithoutRegistering) {
  FinishBeforeRegistration hooks;
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 1}, &hooks);
  int checked = 0;
  Event done;
  auto root = WaitForTask(JoinAlreadyComplete(*scheduler, hooks, checked));
  root.start(done);
  ASSERT_THAT(done.wait(), Eq(true));
  EXPECT_THAT(hooks.observedFinish, Eq(true));
  EXPECT_THAT(hooks.workerMayFinish.load(std::memory_order_relaxed), Eq(false));
  EXPECT_THAT(hooks.registered.load(std::memory_order_relaxed), Eq(false));
  EXPECT_THAT(checked, Eq(29));
}

TEST(AsyncTaskScopeTest, WorkerCanResumeAndDestroyScopeWhileAwaitSuspendIsStillReturning) {
  Gate work;
  Gate registration;
  StepHooks hooks;
  hooks.holdAt(SchedulerStep::AsyncJoinRegistered, 1, &registration);
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 1}, &hooks);
  int checked = 0;
  Event done;
  TaskScheduler frameScheduler(TaskSchedulerOptions{.workerCount = 0});
  auto root = WaitForTask(SpawnDescendant(frameScheduler, *scheduler, work, checked));
  std::thread creator([&] { root.start(done); });
  const bool registered = registration.waitForArrival();
  work.release();
  const bool finished = done.wait();
  const std::size_t scopesWhileHeld = Peer::LiveScopes(*scheduler);
  if (finished) {
    scheduler.reset();
  }
  registration.release();
  creator.join();
  EXPECT_THAT(registered, Eq(true));
  ASSERT_THAT(finished, Eq(true));
  EXPECT_THAT(scopesWhileHeld, Eq(0u));
  EXPECT_THAT(checked, Eq(17));
  EXPECT_THAT(registration.heldPastHangGuard(), Eq(false));
}

struct JoinProgress {
  const AsyncTaskScope* scope = nullptr;
  bool observedEnqueue = false;
  bool startedBeforeResume = false;
  bool completedBeforeResume = false;
  bool completedAfterResume = false;
};

class ObserveJoinHandoff : public SchedulerTestHooks {
public:
  explicit ObserveJoinHandoff(JoinProgress& progress) : progress_(progress) {}

  void at(SchedulerStep step, std::size_t /*worker*/) override {
    if (step == SchedulerStep::AsyncJoinBeforeEnqueue) {
      progress_.observedEnqueue = true;
      progress_.startedBeforeResume = AsyncTaskScopeTestPeer::JoinStarted(*progress_.scope);
      progress_.completedBeforeResume = AsyncTaskScopeTestPeer::JoinCompleted(*progress_.scope);
    }
  }

private:
  JoinProgress& progress_;
};

CoroutineTestRoot JoinFromForeignRoot(TaskScheduler& scheduler, Gate& work,
                                      JoinProgress& progress) {
  AsyncTaskScope scope(scheduler);
  progress.scope = &scope;
  scope.spawn([&] { work.arriveAndWait(); });
  co_await scope.join();
  progress.completedAfterResume = AsyncTaskScopeTestPeer::JoinCompleted(scope);
}

TEST(AsyncTaskScopeTest, MarksJoinCompleteOnlyWhenAForeignCoroutineResumes) {
  JoinProgress progress;
  ObserveJoinHandoff hooks(progress);
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 1}, &hooks);
  Gate work;
  Event done;
  auto root = JoinFromForeignRoot(*scheduler, work, progress);
  root.start(done);
  work.release();
  ASSERT_THAT(done.wait(), Eq(true));
  EXPECT_THAT(progress.observedEnqueue, Eq(true));
  EXPECT_THAT(progress.startedBeforeResume, Eq(true));
  EXPECT_THAT(progress.completedBeforeResume, Eq(false));
  EXPECT_THAT(progress.completedAfterResume, Eq(true));
  EXPECT_THAT(work.heldPastHangGuard(), Eq(false));
}

Task<void> EmptyAndInline(TaskScheduler& scheduler, int& called, bool& queued) {
  AsyncTaskScope scope(scheduler);
  queued = scope.trySpawn([&] { ++called; });
  scope.spawn([&] { ++called; });
  co_await scope.join();
}

TEST(AsyncTaskScopeTest, ZeroWorkersDeclineTrySpawnAndCompleteJoinInline) {
  StepHooks hooks;
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 0}, &hooks);
  Event done;
  int called = 0;
  bool queued = true;
  auto root = WaitForTask(EmptyAndInline(*scheduler, called, queued));
  root.start(done);
  ASSERT_THAT(done.wait(), Eq(true));
  EXPECT_THAT(called, Eq(1));
  EXPECT_THAT(queued, Eq(false));
  EXPECT_THAT(hooks.count(SchedulerStep::AsyncJoinRegistered), Eq(0));
  EXPECT_THAT(hooks.count(SchedulerStep::AfterPublishPush), Eq(0));
}

/// Counts destructions, so a closure's lifetime is visible after the task ran or was skipped.
struct Tracker {
  std::atomic<int>* destroyed;
  ~Tracker() { destroyed->fetch_add(1); }
};

/// A closure that owns a \ref Tracker and counts its runs.
struct TrackedClosure {
  std::unique_ptr<Tracker> tracker;
  std::atomic<int>* runs;
  void operator()() const { runs->fetch_add(1); }
};

/**
 * Holds every worker at its first search, before it scans any queue, so a creator's spawns stay
 * queued until \ref release. Idle workers search first when they start, so each one arrives. With
 * \p releaseOnRegistration, the join's registration releases them, which forces the join to
 * suspend. Declare it before the scheduler, which calls it until its workers are joined.
 */
class HoldWorkersAtSearch : public SchedulerTestHooks {
public:
  explicit HoldWorkersAtSearch(bool releaseOnRegistration)
      : releaseOnRegistration_(releaseOnRegistration) {}

  void at(SchedulerStep step, std::size_t worker) override {
    if (step == SchedulerStep::BeforeSearchStart && !released_.load()) {
      UTILS_RELEASE_ASSERT(worker < arrivedWorkers_.size());
      if (!arrivedWorkers_[worker].exchange(true)) {
        arrived_.arrive();
      }
      if (!release_.wait()) {
        heldPastHangGuard_.store(true);
      }
    } else if (step == SchedulerStep::AsyncJoinRegistered) {
      registrations.fetch_add(1);
      if (releaseOnRegistration_) {
        release();
      }
    }
  }

  /// @return False if \p workers workers did not all arrive.
  [[nodiscard]] bool waitForWorkers(int workers) { return arrived_.waitFor(workers); }

  void release() {
    released_.store(true);
    release_.set();
  }

  [[nodiscard]] bool heldPastHangGuard() const { return heldPastHangGuard_.load(); }

  std::atomic<int> registrations{0};

private:
  const bool releaseOnRegistration_;
  std::array<std::atomic<bool>, 8> arrivedWorkers_{};
  Completion arrived_;
  Event release_;
  std::atomic<bool> released_{false};
  std::atomic<bool> heldPastHangGuard_{false};
};

/// What a stop test's coroutine observed before and after its join.
struct StopCounts {
  std::atomic<int> runs{0};
  std::atomic<int> destroyed{0};
  bool stopSeen = false;
  std::uint64_t countBeforeJoin = 0;
  std::size_t liveRecordsBeforeJoin = 0;
  std::size_t liveRecordsAfterJoin = 0;
  int runsAfterJoin = -1;
  int destroyedAfterJoin = -1;
};

constexpr int kStoppedTasks = 6;

/// Spawns tracked tasks while the workers are held, requests a stop, and joins. With
/// \p releaseBeforeJoin, the held workers are released and every task is skipped before the join
/// starts, so the join's first load sees zero; otherwise the hooks release them once the join
/// registers.
Task<void> StopQueuedAndJoin(TaskScheduler& scheduler, HoldWorkersAtSearch& hold,
                             StopCounts& counts, bool releaseBeforeJoin) {
  AsyncTaskScope scope(scheduler);
  for (int i = 0; i < kStoppedTasks; ++i) {
    scope.spawn(
        TrackedClosure{std::unique_ptr<Tracker>(new Tracker{&counts.destroyed}), &counts.runs});
  }
  counts.countBeforeJoin = AsyncTaskScopeTestPeer::Count(scope);
  counts.liveRecordsBeforeJoin = Peer::ExternalLiveRecords(scheduler);
  scope.requestStop();
  counts.stopSeen = scope.stopRequested();
  if (releaseBeforeJoin) {
    hold.release();
    (void)PollUntil([&] { return AsyncTaskScopeTestPeer::Count(scope) == 0; });
  }
  co_await scope.join();
  // The join's acquire makes the skipped tasks' destructions visible here.
  counts.runsAfterJoin = counts.runs.load(std::memory_order_relaxed);
  counts.destroyedAfterJoin = counts.destroyed.load(std::memory_order_relaxed);
  // A skipped task returns its record before it finishes the scope.
  counts.liveRecordsAfterJoin = Peer::ExternalLiveRecords(scheduler);
}

/// Runs \ref StopQueuedAndJoin at \p workers held workers and checks that every queued task was
/// skipped, its closure destroyed and its record returned before the join completed.
void ExpectQueuedTasksSkipped(int workers, bool releaseBeforeJoin) {
  HoldWorkersAtSearch hold(/*releaseOnRegistration=*/!releaseBeforeJoin);
  auto scheduler =
      Peer::Make(TaskSchedulerOptions{.workerCount = static_cast<std::size_t>(workers)}, &hold);
  ASSERT_TRUE(hold.waitForWorkers(workers));
  StopCounts counts;
  Event done;
  auto root = WaitForTask(StopQueuedAndJoin(*scheduler, hold, counts, releaseBeforeJoin));
  root.start(done);
  ASSERT_TRUE(done.wait());
  EXPECT_THAT(hold.registrations.load(), Eq(releaseBeforeJoin ? 0 : 1))
      << "the join suspends only when the tasks are still queued at registration";
  EXPECT_THAT(counts.countBeforeJoin, Eq(std::uint64_t{kStoppedTasks}));
  EXPECT_THAT(counts.liveRecordsBeforeJoin, Eq(std::size_t{kStoppedTasks}));
  EXPECT_TRUE(counts.stopSeen);
  EXPECT_THAT(counts.runsAfterJoin, Eq(0)) << "a stopped scope's queued tasks do not run";
  EXPECT_THAT(counts.destroyedAfterJoin, Eq(kStoppedTasks)) << "their closures are destroyed";
  EXPECT_THAT(counts.liveRecordsAfterJoin, Eq(0u)) << "and their records are returned";
  EXPECT_THAT(Peer::LiveScopes(*scheduler), Eq(0u));
  EXPECT_FALSE(hold.heldPastHangGuard());
}

// Stop before the tasks start, with the join suspending: the queued tasks are skipped by the
// workers that take them, each still counts as finished, and the last one resumes the join.
TEST(AsyncTaskScopeStopTest, AStopBeforeTheTasksStartSkipsEveryOneAndResumesASuspendedJoin) {
  for (int workers : {1, 4}) {
    SCOPED_TRACE(workers);
    ExpectQueuedTasksSkipped(workers, /*releaseBeforeJoin=*/false);
  }
}

// Stop before the tasks start, with every task skipped before the join begins: the join's first
// load sees zero, it does not register, and the skipped tasks' effects are visible after it.
TEST(AsyncTaskScopeStopTest, AStopWhoseSkipsFinishBeforeTheJoinCompletesItWithoutSuspending) {
  for (int workers : {1, 4}) {
    SCOPED_TRACE(workers);
    ExpectQueuedTasksSkipped(workers, /*releaseBeforeJoin=*/true);
  }
}

/// Shared between the poll test's coroutine, its tasks and the thread that requests the stop.
struct PollState {
  std::atomic<AsyncTaskScope*> scope{nullptr};
  std::atomic<bool> pollerStarted{false};
  std::atomic<bool> pollerSawStop{false};
  std::atomic<int> runs{0};
  std::atomic<int> destroyed{0};
};

constexpr int kQueuedBehindPoller = 4;

/// Spawns a task that polls for the stop, then tasks queued behind it, and joins.
Task<void> PollForStopAndJoin(TaskScheduler& scheduler, PollState& state) {
  AsyncTaskScope scope(scheduler);
  scope.spawn([&] {
    state.pollerStarted.store(true);
    state.pollerSawStop.store(PollUntil([&] { return scope.stopRequested(); }));
  });
  for (int i = 0; i < kQueuedBehindPoller; ++i) {
    scope.spawn(
        TrackedClosure{std::unique_ptr<Tracker>(new Tracker{&state.destroyed}), &state.runs});
  }
  state.scope.store(&scope);
  co_await scope.join();
}

// Stop during the join, from another thread: a running task sees the request when it polls and
// returns early, and the tasks queued behind it on the only worker are skipped.
TEST(AsyncTaskScopeStopTest, AStopFromAnotherThreadDuringTheJoinEndsAPollAndSkipsTheQueuedRest) {
  StepHooks hooks;
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 1}, &hooks);
  PollState state;
  Event done;
  auto root = WaitForTask(PollForStopAndJoin(*scheduler, state));
  root.start(done);
  // The poller keeps the count above zero, so the scope stays alive and the join is suspended.
  ASSERT_TRUE(PollUntil([&] { return state.pollerStarted.load(); }));
  EXPECT_THAT(hooks.count(SchedulerStep::AsyncJoinRegistered), Eq(1));
  std::thread requester([&] { state.scope.load()->requestStop(); });
  requester.join();
  ASSERT_TRUE(done.wait());
  EXPECT_TRUE(state.pollerSawStop.load()) << "a running task sees the request when it polls";
  EXPECT_THAT(state.runs.load(), Eq(0)) << "the tasks queued behind it were skipped";
  EXPECT_THAT(state.destroyed.load(), Eq(kQueuedBehindPoller));
}

Task<void> StopThenSpawnInline(TaskScheduler& scheduler, int& inlineRuns, bool& queued) {
  AsyncTaskScope scope(scheduler);
  scope.requestStop();
  queued = scope.trySpawn([&] { ++inlineRuns; });
  scope.spawn([&] { ++inlineRuns; });
  co_await scope.join();
}

// With zero workers a spawn runs inline: it is not queued, so a stop requested before it does not
// skip it, and the join completes inline.
TEST(AsyncTaskScopeStopTest, AnInlineSpawnRunsEvenAfterAStop) {
  StepHooks hooks;
  auto scheduler = Peer::Make(TaskSchedulerOptions{.workerCount = 0}, &hooks);
  int inlineRuns = 0;
  bool queued = true;
  Event done;
  auto root = WaitForTask(StopThenSpawnInline(*scheduler, inlineRuns, queued));
  root.start(done);
  ASSERT_TRUE(done.wait());
  EXPECT_FALSE(queued);
  EXPECT_THAT(inlineRuns, Eq(1)) << "the declined trySpawn did not run; the spawn ran inline";
  EXPECT_THAT(hooks.count(SchedulerStep::AsyncJoinRegistered), Eq(0));
}

Task<void> SeededStoppedAndOpenScopes(TaskScheduler& scheduler, int& stoppedRuns, int& openRuns) {
  AsyncTaskScope stopped(scheduler);
  AsyncTaskScope open(scheduler);
  for (int i = 0; i < 3; ++i) {
    stopped.spawn([&] { ++stoppedRuns; });
    open.spawn([&] { ++openRuns; });
  }
  stopped.requestStop();
  co_await stopped.join();
  co_await open.join();
}

// On a seeded scheduler the replay thread drains the scope during its join and makes the same
// check: the stopped scope's tasks are discarded and a sibling scope's tasks still run.
TEST(AsyncTaskScopeStopTest, ASeededJoinDiscardsAStoppedScopesQueuedTasksOnly) {
  TaskScheduler scheduler(TaskSchedulerOptions{.workerCount = 4, .seed = 23});
  int stoppedRuns = 0;
  int openRuns = 0;
  Event done;
  auto root = WaitForTask(SeededStoppedAndOpenScopes(scheduler, stoppedRuns, openRuns));
  root.start(done);
  ASSERT_TRUE(done.wait());
  EXPECT_THAT(stoppedRuns, Eq(0));
  EXPECT_THAT(openRuns, Eq(3));
  EXPECT_THAT(Peer::LiveScopes(scheduler), Eq(0u));
}

TEST(AsyncTaskScopeDeathTest, RejectsDestroyingAnUnjoinedScope) {
  EXPECT_DEATH(
      {
        TaskScheduler scheduler(TaskSchedulerOptions{.workerCount = 0});
        const AsyncTaskScope scope(scheduler);
      },
      "must be joined before destruction");
}

TEST(AsyncTaskScopeDeathTest, RejectsDestroyingAnEmptyScopeBeforeJoinCompletes) {
  EXPECT_DEATH(
      {
        TaskScheduler scheduler(TaskSchedulerOptions{.workerCount = 0});
        AsyncTaskScope scope(scheduler);
        // Model an in-progress join without creating a coroutine or enqueueing a handle.
        AsyncTaskScopeTestPeer::MarkJoinStarted(scope);
      },
      "must be joined before destruction");
}

Task<void> JoinTwice(TaskScheduler& scheduler) {
  AsyncTaskScope scope(scheduler);
  co_await scope.join();
  co_await scope.join();
}

TEST(AsyncTaskScopeDeathTest, RejectsASecondJoin) {
  EXPECT_DEATH(
      {
        TaskScheduler scheduler(TaskSchedulerOptions{.workerCount = 0});
        Event done;
        auto root = WaitForTask(JoinTwice(scheduler));
        root.start(done);
      },
      "may be joined only once");
}

Task<void> Reopen(TaskScheduler& scheduler) {
  AsyncTaskScope scope(scheduler);
  co_await scope.join();
  scope.spawn([] {});
}

TEST(AsyncTaskScopeDeathTest, RejectsReopeningAfterJoin) {
  EXPECT_DEATH(
      {
        TaskScheduler scheduler(TaskSchedulerOptions{.workerCount = 0});
        Event done;
        auto root = WaitForTask(Reopen(scheduler));
        root.start(done);
      },
      "cannot be reopened after join");
}

}  // namespace
}  // namespace donner::tasks
