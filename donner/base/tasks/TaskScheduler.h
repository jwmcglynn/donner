#pragma once
/// @file
/// The task scheduler: worker threads, their deques, the global queue for threads that are not
/// workers, and the sleep and publish protocol that keeps queued work from waiting on a sleeping
/// pool.

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "donner/base/ThreadingConfig.h"
#include "donner/base/Utils.h"
#include "donner/base/tasks/CoroutineFramePool.h"
#include "donner/base/tasks/ScopeStop.h"
#include "donner/base/tasks/WorkerPolicy.h"
#include "donner/base/tasks/WorkerStack.h"

#if DONNER_THREADING_ENABLED
#include <memory>
#include <mutex>
#include <ostream>
#include <utility>
#include <vector>

#include "donner/base/tasks/FalseSharing.h"
#include "donner/base/tasks/Parker.h"
#include "donner/base/tasks/ParkerPool.h"
#include "donner/base/tasks/SchedulerWork.h"
#include "donner/base/tasks/TaskRecord.h"
#include "donner/base/tasks/WorkStealingDeque.h"
#endif

namespace donner::tasks {

/// Options for a \ref TaskScheduler.
struct TaskSchedulerOptions {
  /// Workers to start in ordinary mode. Without a seed, zero runs every spawn inline.
  std::size_t workerCount = DefaultWorkerCount();

  /// Entries per worker or adopted deque; a power of two.
  std::size_t dequeCapacity = 4096;

  /// Live task records per worker or adopted slot.
  std::size_t maxTasksPerCreator = 4096;

  /// Shared record bound for submitters that are neither workers nor adopted by this scheduler.
  std::size_t maxExternalTasks = 64 * 1024;

  /// Steal rounds an idle worker makes before it tries to sleep.
  std::size_t idleSpinRounds = 1;

  /// Each worker's stack, rounded up to whole pages. At least the platform's minimum thread stack
  /// and twice \ref kStackReserveBytes.
  std::size_t workerStackBytes = 512 * 1024;

  /// Bytes of freed coroutine-frame allocations to retain. 0 disables reuse.
  std::size_t retainedCoroutineFrameBytes = 64 * 1024;
  /// Stack a worker waiting on a scope keeps free: it helps with other work only while it has more
  /// than this left. A heuristic that decides which worker helps, not a bound on depth.
  std::size_t helpMarginBytes = 128 * 1024;

  /// Run tasks of each joined scope in reproducible order on the constructing thread, without
  /// workers.
  std::optional<std::uint64_t> seed = std::nullopt;

  /// Requested class of each Apple worker, independent of its creator.
  WorkerQos workerQos = WorkerQos::kInteractive;

  /// Number of reserved non-worker deques. Zero disables thread adoption.
  std::size_t adoptableThreads = 1;
};

#if DONNER_THREADING_ENABLED

/// A worker's state word.
enum class WorkerState : std::uint8_t {
  Awake,          //!< Counted in the scheduler's awake count.
  AsleepShallow,  //!< Asleep in the idle loop, or waiting on a scope within its stack margin.
  AsleepDeep,     //!< Asleep while waiting on a scope past its stack margin.
  AwakeReserved,  //!< Counted awake and holding the incoming search credit.
};

/// Whether a worker in this state counts toward the scheduler's awake total.
constexpr bool IsWorkerAwake(WorkerState state) {
  return state == WorkerState::Awake || state == WorkerState::AwakeReserved;
}

/// Ostream output operator for \ref WorkerState, for test diagnostics.
inline std::ostream& operator<<(std::ostream& os, WorkerState state) {
  switch (state) {
    case WorkerState::Awake: return os << "Awake";
    case WorkerState::AsleepShallow: return os << "AsleepShallow";
    case WorkerState::AsleepDeep: return os << "AsleepDeep";
    case WorkerState::AwakeReserved: return os << "AwakeReserved";
  }
  UTILS_UNREACHABLE();
}

/// A point in the sleep, publish and shutdown protocols where a test can hold or delay a thread.
enum class SchedulerStep : std::uint8_t {
  AfterDrain,             //!< A sleeper drained its deque (step 1), before its waiting bit.
  AfterWaitingBit,        //!< A sleeper set its waiting bit (step 2), before it stores asleep.
  AfterSleeperDecrement,  //!< A sleeper stored asleep and decremented (step 3), before
                          //!< its re-check.
  BeforeSleeperWaits,     //!< A sleeper's re-check found nothing (step 4), before its wait.
  BeforeSelfWakeSwap,     //!< A sleeper decided to wake itself, before its swap.
  BeforeHandOff,     //!< The last awake worker, waiting past its margin with work queued, found a
                     //!< worker asleep shallow, before it wakes that worker.
  AfterPublishPush,  //!< A publisher queued work, before it reads the awake count.
  BetweenWakeSwapAndParkerChange,  //!< A waker made its swap, before it changes the parker.
  AfterStopFlagSet,                //!< The destructor set the stop flag, before its wakes.
  ScopeWaiterBeforePrepareWait,    //!< A scope's creator that is not a worker found tasks
                                   //!< outstanding, before it sets its parker's waiting bit.
  ScopeWaiterBeforeWait,  //!< A scope's creator that is not a worker set the waiting bit and its
                          //!< re-check found tasks outstanding, before it waits.
  ResumptionPublished,    //!< A coroutine resumption is visible; the publisher released the queue.
  AsyncJoinBeforeRegister,  //!< The awaiter loaded a nonzero count, before setting the join flag.
  AsyncJoinRegistered,      //!< The awaiter published its resumption, before returning.
  AsyncJoinFinisherAfterDecrement,  //!< The last task finished, before any resumption is queued.
  AsyncJoinBeforeEnqueue,       //!< The last finisher copied the resumption, before enqueueing it.
  ScopeFinisherAfterDecrement,  //!< A finisher's decrement brought its scope's count to zero,
                                //!< before it changes the recorded parker.
  ParallelForBeforeClaim,       //!< A loop participant is about to claim a range.
  ParallelForAfterClaim,        //!< A loop participant has claimed or exhausted the range.
  AfterSearchStart,  //!< A worker counted itself as searching before scanning outside its deque.
  WorkerBeforeStartupBarrier,  //!< A new worker is about to acquire the constructor's final roster.
  BeforeSearchStart,           //!< Before the worker starts an ordinary or reserved search.
  AfterEmptySearch,         //!< The retiring worker still counts as searching after its empty scan.
  AfterAdoptedPush,         //!< A slot's deque push was published, before the awake-count check.
  BeforeAdoptedStealClaim,  //!< A worker read an adopted entry, before claiming its top index.
};

/// Ostream output operator for \ref SchedulerStep, for test diagnostics.
std::ostream& operator<<(std::ostream& os, SchedulerStep step);

/**
 * Test seam: called at each \ref SchedulerStep with the index of the worker the step concerns.
 * Production schedulers have none, and each step then costs one branch on a search, wait or wake
 * transition. A supplied hook must outlive the scheduler and any resumption publication or join
 * registration still returning after its continuation ran.
 */
class SchedulerTestHooks {
public:
  virtual ~SchedulerTestHooks() = default;

  /// Returns the platform create function to use for the zero-based startup \p attempt.
  virtual WorkerThreadCreate workerThreadCreate(std::size_t /*attempt*/) { return &pthread_create; }

  /// Applies the worker's platform QoS hint, or injects a refusal in a test.
  virtual int setWorkerQos(WorkerQos qos) { return detail::TrySetCurrentWorkerQos(qos); }

  /**
   * Called at \p step.
   *
   * @param step The protocol step.
   * @param worker The worker the step concerns: the sleeper, the woken worker or the finisher;
   *   zero for \ref SchedulerStep::AfterPublishPush, \ref SchedulerStep::AfterStopFlagSet and the
   *   scope steps on a non-worker. \ref SchedulerStep::AfterAdoptedPush reports the slot index.
   */
  virtual void at(SchedulerStep step, std::size_t worker) = 0;

  /**
   * Whether the last-awake rule applies. Tests that must be observed failing without the rule
   * return false; with it off, the last awake worker waiting past its margin sleeps even when work
   * is queued.
   */
  [[nodiscard]] virtual bool lastAwakeRule() const { return true; }

  /// Lets a test isolate the mandatory publish handshake when an optional wake hint is missed.
  [[nodiscard]] virtual bool allowParallelismWake() const { return true; }
};

class TaskScheduler;

/// A thread-affine claim on one scheduler slot. Destroy it after its synchronous scopes.
class AdoptedThread {
public:
  /// Constructs an empty guard.
  AdoptedThread() = default;
  AdoptedThread(const AdoptedThread&) = delete;
  AdoptedThread& operator=(const AdoptedThread&) = delete;
  AdoptedThread(AdoptedThread&&) = delete;
  AdoptedThread& operator=(AdoptedThread&&) = delete;

  /// Publishes any remaining asynchronous records and returns the slot to the scheduler.
  ~AdoptedThread();

  /// Whether the calling thread obtained a slot.
  [[nodiscard]] explicit operator bool() const { return scheduler_ != nullptr; }

private:
  friend class TaskScheduler;
  AdoptedThread(TaskScheduler& scheduler, std::size_t index)
      : scheduler_(&scheduler), index_(index) {}

  TaskScheduler* scheduler_ = nullptr;
  std::size_t index_ = 0;
};

class TaskSchedulerTestPeer;
class ScheduleAwaitable;
namespace detail {
struct ParallelForAccess;
class TaskPromiseBase;
}  // namespace detail
class TaskScope;

/**
 * A work-stealing task scheduler.
 *
 * A worker that waits on a \ref TaskScope it created applies three rules in order: it runs an
 * entry of its own deque above the scope's watermark (the deque's bottom index when the scope was
 * created), returns once the scope's count is zero, and otherwise, while it has more than
 * \ref TaskSchedulerOptions::helpMarginBytes of stack left, helps by taking from the global queue
 * or stealing. Past its margin, or when it finds nothing, it sleeps with the same steps as an idle
 * worker, asleep deep when past its margin. The last awake worker does not sleep while work is
 * queued: it hands the work to a worker asleep shallow if there is one, and otherwise runs it
 * itself even past its margin.
 *
 * Workers and adopted slots each own a bounded deque and record pool. Unadopted submitters use a
 * global FIFO. A worker scans the FIFO and the adopted deques as separate outside sources in
 * rotating order before stealing from its peers, and visits outside sources at least once per
 * 61 consecutive local takes.
 *
 * A worker that finds nothing for \ref TaskSchedulerOptions::idleSpinRounds rounds sleeps on its
 * parker: it drains its deque into the global queue, sets the parker's waiting bit, stores asleep
 * in its state word and decrements the awake count, then re-checks the stop flag, global queue
 * and adopted deques before it waits. A thread that pushes onto the global queue increments the
 * count, then reads the awake count and, if no worker is awake, wakes an asleep worker. Both sides
 * use sequentially consistent operations, so either the sleeper sees the work or the publisher sees
 * no worker awake: whenever a task is queued, at least one worker is awake.
 *
 * Work reaches the scheduler through a \ref TaskScope, which counts its outstanding tasks: the
 * thread that finishes a task decrements its scope's count and, on reaching zero, changes the
 * parker the scope recorded, waking the scope's creator.
 *
 * With a seed, submissions and joins take place on the constructing thread. A join runs queued
 * tasks of the joined scope in seeded order; a nested wait therefore cannot recursively run its
 * parent's siblings. Even seed zero selects this mode. Without a seed and with zero workers
 * every spawn runs inline on the spawning thread.
 */
class TaskScheduler {
public:
  /**
   * Starts the workers.
   *
   * @param options The scheduler's options.
   */
  explicit TaskScheduler(TaskSchedulerOptions options);

  TaskScheduler(const TaskScheduler&) = delete;
  TaskScheduler(TaskScheduler&&) = delete;
  TaskScheduler& operator=(const TaskScheduler&) = delete;
  TaskScheduler& operator=(TaskScheduler&&) = delete;

  /// Sets the stop flag, wakes and joins every worker, then closes the parker pool. Fails a release
  /// assertion if a \ref TaskScope or \ref AdoptedThread is live, if work remains, or if the awake
  /// count disagrees with the workers' state words.
  ~TaskScheduler();

  /// Number of worker threads that successfully started. A seeded scheduler starts none.
  [[nodiscard]] std::size_t workerCount() const { return workers_.size(); }

  /**
   * Logical width for clients deciding whether to use scoped scheduling. Zero means work runs
   * inline, including when no requested worker started. In ordinary mode this is the number of
   * live workers. Seeded replay queues work on its constructing thread with a fixed width of four.
   * A logical piece does not identify a worker or index per-thread storage.
   */
  [[nodiscard]] std::size_t schedulingWidth() const {
    if (seeded_) {
      assertSeededOwner();
      return 4;
    }
    return workerCount();
  }

  /**
   * Whether the caller can join a synchronous scope without running tasks from other scopes.
   * Ordinary external and adopted callers qualify. A worker of this scheduler can help
   * unrelated work during a join. A seeded scope is usable only on its constructing thread.
   */
  [[nodiscard]] bool canJoinWithoutRunningUnrelatedTasks() const;

  /// Number of workers whose startup QoS hint the platform refused. These workers still run.
  [[nodiscard]] std::size_t workerQosRefusals() const {
    return workerQosRefusals_.load(std::memory_order_relaxed);
  }

  /// Requested stack bytes per worker, before platform page rounding.
  [[nodiscard]] std::size_t workerStackBytes() const { return options_.workerStackBytes; }

  /// Calling thread's usable stack, if measurable. Workers use their configured stack bounds.
  /// Compare against the current frame on this thread only.
  [[nodiscard]] static std::optional<StackBounds> TryCurrentThreadUsableStack();

  /// True when the calling thread is a worker thread owned by any live \ref TaskScheduler.
  /// Adopted threads and ordinary external threads return false.
  [[nodiscard]] static bool IsCurrentThreadWorker() noexcept;

  /// True when the options asked for zero workers.
  [[nodiscard]] bool threadingDisabledByConfiguration() const { return options_.workerCount == 0; }

  /// Suspends and queues the caller on this scheduler unless it has zero workers.
  [[nodiscard]] ScheduleAwaitable schedule() noexcept;

  /// Claims a slot for the calling non-worker, which must have no live synchronous scope.
  /// Returns an empty guard in inline or seeded mode, or if all slots are already claimed.
  [[nodiscard]] AdoptedThread adopt();

private:
  friend class TaskSchedulerTestPeer;
  friend class AdoptedThread;
  friend struct detail::ParallelForAccess;
  friend class AsyncTaskScope;
  friend class ScheduleAwaitable;
  friend class detail::TaskPromiseBase;
  friend class TaskScope;

  struct AdoptedSlot;

  /// What a task's finisher touches: its scope's counter and the parker the scope recorded; and
  /// the scope's stop request, which the thread that takes the task checks before running it.
  struct ScopeLink {
    std::atomic<std::uint64_t>* counter;
    Parker<>* parker;
    AsyncTaskScope* asyncScope = nullptr;
    const ScopeStop* stop = nullptr;
    std::uint64_t birthThread = 0;
    std::uint64_t birthOrder = 0;
  };

  /**
   * Starts the workers, with a test seam called at each protocol step. Reached only through the
   * test peer.
   *
   * @param options The scheduler's options.
   * @param testHooks Called at each \ref SchedulerStep. See \ref SchedulerTestHooks for lifetime.
   */
  TaskScheduler(TaskSchedulerOptions options, SchedulerTestHooks* testHooks);

  /// A worker's state: its deque, record pool and parker, its state word, and its thread.
  struct alignas(kFalseSharingBytes) Worker {
    Worker(TaskScheduler& scheduler, std::size_t index, const TaskSchedulerOptions& options);

    TaskScheduler& scheduler;
    const std::size_t index;
    WorkStealingDeque<SchedulerWork*> deque;
    CreatorRecordPool<> pool;
    Parker<> parker;
    alignas(kFalseSharingBytes) std::atomic<WorkerState> state{WorkerState::Awake};
    pthread_t thread{};

    // Owner-only state.
    bool searching = false;  //!< Counted in the shared searcher total while looking for work.
    StackBounds stack;       //!< The configured part of the worker's stack,
                             //!< recorded when it starts.
    std::uint32_t stealRng;  //!< Seeded generator for the steal round's offset.
    std::size_t localRunsSinceOutside = 0;  //!< Tasks run from the own deque since the last
                                            //!< outside take.
    std::size_t outsideCursor = 0;          //!< Rotating cursor into the outside sources.
  };

  struct alignas(kFalseSharingBytes) AdoptedSlot {
    AdoptedSlot(TaskScheduler& scheduler, std::size_t index, const TaskSchedulerOptions& options)
        : scheduler(scheduler),
          index(index),
          deque(options.dequeCapacity),
          pool(options.maxTasksPerCreator) {}

    TaskScheduler& scheduler;
    const std::size_t index;
    WorkStealingDeque<TaskRecord*> deque;
    CreatorRecordPool<> pool;
    Parker<> parker;
    // Owner-only state; transferred between owners through the slot mask.
    StackBounds stack;
    AdoptedSlot* previousOnThread = nullptr;
  };

  /**
   * Spawns \p work as a task, or returns false and leaves \p work untouched: with zero workers,
   * when the spawning thread's record pool is at its bound, or when the spawning worker's deque is
   * full. \p work is copied or moved into the record, as it was passed, only once the spawn cannot
   * fail.
   *
   * @param work The task's closure.
   * @param scope The scope the task counts in, or null for a task no scope accounts for (tests
   *   only). Its count is incremented before the task is pushed, so the task's decrement follows.
   */
  template <typename F>
  [[nodiscard]] bool trySpawn(F&& work, const ScopeLink* scope = nullptr) {
    if (workers_.empty()) {
      if (innermostOnAdoptedThread_ != nullptr) {
        (void)adoptedSubmissionNeedsGlobal(scope);
      }
      return seeded_ && trySpawnSeeded(std::forward<F>(work), scope);
    }
    if (Worker* worker = currentWorker()) {
      TaskRecord* record = worker->pool.tryAllocate();
      if (record == nullptr) {
        return false;
      }
      if (worker->deque.full()) {
        worker->pool.releaseFromCreator(record);
        return false;
      }
      prepareRecord(record, std::forward<F>(work), scope);
      const bool pushed = worker->deque.push(record);
      UTILS_RELEASE_ASSERT_MSG(pushed, "A worker deque that was not full rejected a push");
      wakeForParallelism();
      return true;
    }
    if (adoptedOnThread_ != nullptr) {
      const bool global = adoptedSubmissionNeedsGlobal(scope);
      if (AdoptedSlot* slot = currentAdoptedSlot()) {
        return trySpawnAdopted(*slot, global, std::forward<F>(work), scope);
      }
    }
    TaskRecord* record = allocateExternalRecord();
    if (record == nullptr) {
      return false;
    }
    prepareRecord(record, std::forward<F>(work), scope);
    publishToGlobalQueue(record);
    return true;
  }

  template <typename F>
  bool trySpawnAdopted(AdoptedSlot& slot, bool global, F&& work, const ScopeLink* scope) {
    if (!global && slot.deque.full()) {
      return false;
    }
    TaskRecord* record = slot.pool.tryAllocate();
    if (record == nullptr) {
      return false;
    }
    prepareRecord(record, std::forward<F>(work), scope);
    if (global) {
      publishToGlobalQueue(record);
    } else {
      const bool pushed = slot.deque.pushPublished(record);
      UTILS_RELEASE_ASSERT_MSG(pushed, "A nonfull adopted deque rejected a push");
      hook(SchedulerStep::AfterAdoptedPush, slot.index);
      wakeAfterPublish();
    }
    wakeForParallelism();
    return true;
  }

  /// Spawns \p work as a task, or runs it inline on this thread when \ref trySpawn cannot.
  template <typename F>
  void spawn(F&& work, const ScopeLink* scope = nullptr) {
    // A declined trySpawn leaves the closure untouched, so it is still there to run.
    if (!trySpawn(std::forward<F>(work), scope)) {
      work();  // NOLINT(bugprone-use-after-move): not moved when declined.
    }
  }

  /// Stores \p work in \p record and links it to \p scope, counting it there.
  template <typename F>
  static void prepareRecord(TaskRecord* record, F&& work, const ScopeLink* scope) {
    record->setClosure(std::forward<F>(work));
    if (scope != nullptr) {
      record->setScope(scope->counter, scope->parker, scope->stop);
      record->setAsyncScope(scope->asyncScope);
      // Relaxed: the push that publishes the task orders this before the task's decrement.
      scope->counter->fetch_add(1, std::memory_order_relaxed);
    }
  }

  /// Decrements \p counter for a finished task and, on reaching zero, wakes the scope's creator
  /// through \p parker: with the swap rule when the parker is a worker's, so a creator asleep in
  /// its wait is counted awake before it runs.
  void finishScopeTask(std::atomic<std::uint64_t>* counter, Parker<>* parker,
                       std::size_t workerIndex);

  /// The worker whose parker is \p parker, or null for a parker of the \ref ParkerPool.
  Worker* workerOwning(const Parker<>* parker) const;

  /**
   * The wait of a scope's creator that is a worker: rules 1 to 3, and the sleep steps when they
   * find nothing. Returns once \p count is zero.
   *
   * @param worker The calling worker, the scope's creator.
   * @param count The scope's count.
   * @param watermark The worker's deque bottom index when the scope was created.
   */
  void waitOnScope(Worker& worker, const std::atomic<std::uint64_t>& count,
                   WorkStealingDeque<SchedulerWork*>::Index watermark);

  /// Whether a waiting worker with \p remaining bytes of stack helps, for a margin of \p margin:
  /// only with more than the margin left.
  static constexpr bool HelpsWithin(std::size_t remaining, std::size_t margin) {
    return remaining > margin;
  }

  /// What a waiting worker's sleep ended with.
  enum class WaitSleep : std::uint8_t {
    ScopeComplete,        //!< Its re-check saw the scope's count at zero.
    Resume,               //!< Go back to the rules.
    RunQueuedPastMargin,  //!< It is the last awake worker, past its margin, work is queued and no
                          //!< worker is asleep shallow: take that work.
  };

  /**
   * Sleep steps 1 to 5 for a worker waiting on a scope.
   *
   * @param worker The calling worker.
   * @param count The scope's count, re-checked in step 4.
   * @param pastMargin Whether the worker is past its margin: it then stores asleep deep, and the
   *   last-awake rule applies to it.
   */
  WaitSleep sleepWhileWaiting(Worker& worker, const std::atomic<std::uint64_t>& count,
                              bool pastMargin);

  /// A worker asleep shallow other than \p self, or null.
  Worker* findAsleepShallow(const Worker& self) const;

  AdoptedSlot* currentAdoptedSlot() const;
  static bool adoptedSubmissionNeedsGlobal(const ScopeLink* scope);
  static void recordAdoptedBirth(ScopeLink& scope);
  void initializeAdoptedSlots();
  std::optional<std::size_t> claimAdoptedSlot();
  void releaseAdoptedSlot(std::size_t index);
  bool hasAdoptedThread() const;
  TaskRecord* stealFromSlot(AdoptedSlot& slot, std::size_t workerIndex);

  /// The calling thread's worker of this scheduler, or null.
  Worker* currentWorker() const;

  template <typename F>
  bool trySpawnSeeded(F&& work, const ScopeLink* scope) {
    TaskRecord* record = allocateSeededRecord();
    if (record == nullptr) {
      return false;
    }
    prepareRecord(record, std::forward<F>(work), scope);
    enqueueSeededRecord(record);
    return true;
  }

  struct SeededState;
  void checkSeededOwner() const;
  void assertSeededOwner() const {
    if (seeded_) {
      checkSeededOwner();
    }
  }
  TaskRecord* allocateSeededRecord();
  void enqueueSeededRecord(TaskRecord* record);
  void drainSeededUntil(const std::atomic<std::uint64_t>& count);

  /// Allocates a record from the external pool. @return Null at its bound.
  TaskRecord* allocateExternalRecord();

  /// Queues a resumption on the current worker or, if unavailable or full, the global queue.
  void enqueueResumption(CoroutineResumption& resumption);

  /// Links \p work into the global queue, then wakes a worker if none is awake.
  void publishToGlobalQueue(SchedulerWork* work);

  /// Links a resumption and finishes the wake handshake before making the entry available.
  void publishResumption(CoroutineResumption& resumption);

  /// Links a work item while the caller holds the global mutex.
  void linkGlobal(SchedulerWork* work);

  /// Wakes a sleeping worker if the publish handshake finds no worker awake.
  void wakeAfterPublish();

  /// Takes the oldest global entry. @return Null if the queue is empty.
  SchedulerWork* takeGlobal();

  /// Takes from the outside sources from the worker's cursor. @return Null if all are empty.
  SchedulerWork* takeOutside(Worker& worker);

  /// Tries outside sources first, then one round of steals.
  SchedulerWork* findOtherWork(Worker& worker);

  /// The next task for an awake worker in its idle loop. @return Null if a steal round found none.
  SchedulerWork* findTask(Worker& worker);

  /// Probes every other worker once from a seeded offset. @return Null if none had work.
  SchedulerWork* stealFromWorkers(Worker& worker);

  /**
   * The victim at position \p k of a steal round by worker \p self among \p workers workers,
   * starting at \p offset: every other worker exactly once, in index order from the offset.
   */
  static std::size_t StealVictim(std::size_t self, std::size_t workers, std::size_t offset,
                                 std::size_t k) {
    const std::size_t others = workers - 1;
    return (self + 1 + (offset + k) % others) % workers;
  }

  /// Runs \p work after checking the worker stack reserve.
  void runTask(Worker& worker, SchedulerWork* work);

  /// Runs or discards the closure, returns it to its pool, and notifies its scope.
  void runRecord(CreatorRecordPool<>& localPool, std::size_t workerIndex, TaskRecord* record);

  /// Bytes of stack left below the caller's frame on the calling worker, of any scheduler; empty on
  /// a thread that is not a worker.
  static std::optional<std::size_t> CurrentWorkerStackRemaining();

  /// A worker thread's entry point; \p worker is its \ref Worker.
  static void* WorkerEntry(void* worker);

  struct SleepPreparation {
    Parker<>::Word token;
    std::int64_t awakeBefore;
    bool rescanPeers;
  };

  /// Drains the deque, prepares the parker, and accounts for the sleeping worker.
  SleepPreparation prepareSleep(Worker& worker, WorkerState state);

  /// Sleeps an idle worker. @return False when the stop flag is set and the worker must exit.
  bool trySleep(Worker& worker);

  /// Whether queued work is visible to a sleeper's re-check.
  bool queuedWorkVisible() const;

  /// Swaps \p worker from asleep to awake, incrementing the awake count only if the swap
  /// succeeds. @return True if this call's swap succeeded.
  bool swapToAwake(Worker& worker);

  /// The swap rule for a thread waking another worker: the swap, then a parker change.
  void wakeWorker(Worker& worker);

  /// Finish the owner's park, consuming any credit reserved by its optional waker.
  void finishSleep(Worker& worker);

  /// A withdrawing shallow searcher checks peer work after publishing its sleep state.
  bool runAfterFinalSearch(Worker& worker, const SleepPreparation& sleep);

  /// A local publisher can initiate a recruitment chain only if nobody is already searching.
  void wakeForParallelism() {
    if (awake_.load(std::memory_order_relaxed) < static_cast<std::int64_t>(workers_.size()) &&
        searching_.load(std::memory_order_relaxed) == 0) {
      std::size_t expected = 0;
      if (searching_.compare_exchange_strong(expected, 1, std::memory_order_relaxed)) {
        passSearchCredit();
      }
    }
  }

  /// Pass one counted credit to a shallow sleeper, or return it if nobody can use it.
  void passSearchCredit();

  /// Retain the last search credit until its successor is selected.
  void finishSearchWithWork(Worker& worker);

  /// Adds the owner to the search count once, even across consecutive idle probes.
  void startSearching(Worker& worker);

  /// Removes the owner and returns whether it was the last searcher.
  bool stopSearching(Worker& worker);

  /// Wakes one asleep worker, preferring one asleep shallow.
  void wakeAsleepWorker();

  /// The idle loop of one worker.
  void workerMain(Worker& worker);

  void hook(SchedulerStep step, std::size_t worker) {
    if (testHooks_ != nullptr) {
      testHooks_->at(step, worker);
    }
  }

  const TaskSchedulerOptions options_;
  SchedulerTestHooks* const testHooks_;

  /// Unique for the life of the process, so a thread's parker entry is never confused with that of
  /// a destroyed scheduler at the same address.
  const std::uint64_t generation_;

  /// Parkers for non-worker scope creators; closed after the workers are joined.
  const std::shared_ptr<ParkerPool> parkerPool_;

  /// Live \ref TaskScope objects. Relaxed: the destructor's check needs only the happens-before
  /// that a correct program already has between a scope's destruction and the scheduler's.
  std::atomic<std::size_t> liveScopes_{0};

  std::atomic<std::size_t> workerQosRefusals_{0};

  /// Tasks the last awake worker ran past its margin, taken from queued work after no worker was
  /// asleep shallow to hand it to. Relaxed: a count tests read at quiescence.
  std::atomic<std::uint64_t> pastMarginRuns_{0};

  /// Protects the global queue's list and the external record pool. On its own cache line, away
  /// from the read-mostly options and hooks pointer, as the deque separates its indices.
  alignas(kFalseSharingBytes) std::mutex globalMutex_;
  SchedulerWork* globalHead_ = nullptr;
  SchedulerWork* globalTail_ = nullptr;
  ExternalRecordPool externalPool_;
  // Frame allocation and return do not contend with the queue's mutex on one cache line.
  alignas(kFalseSharingBytes) CoroutineFramePool framePool_;

  alignas(kFalseSharingBytes) std::atomic<std::int64_t> globalQueued_{0};
  alignas(kFalseSharingBytes) std::atomic<std::int64_t> awake_{0};
  /// Counts owner-enrolled searchers plus any credit being passed to an incoming searcher.
  alignas(kFalseSharingBytes) std::atomic<std::size_t> searching_{0};
  alignas(kFalseSharingBytes) std::atomic<bool> stop_{false};

  static thread_local AdoptedSlot* adoptedOnThread_;
  static thread_local const ScopeLink* innermostOnAdoptedThread_;
  /// Non-worker synchronous scopes live on the calling thread, across schedulers.
  static thread_local std::size_t threadScopeCount_;
  std::vector<std::unique_ptr<AdoptedSlot>> adoptedSlots_;
  std::unique_ptr<std::atomic<std::uint64_t>[]> claimedSlots_;

  std::unique_ptr<SeededState> seeded_;
  std::vector<std::unique_ptr<Worker>> workers_;
};

namespace detail {

/// Internal access to the optional loop instrumentation.
struct ParallelForAccess {
  /// Reports a loop claim step with its worker's index, or zero on the caller.
  static void Notify(TaskScheduler& scheduler, SchedulerStep step) {
    if (scheduler.testHooks_ != nullptr) {
      const auto* worker = scheduler.currentWorker();
      scheduler.hook(step, worker == nullptr ? 0 : worker->index);
    }
  }
};

}  // namespace detail

/// Stores its queue entry in the suspended caller's frame.
class ScheduleAwaitable {
public:
  ScheduleAwaitable(const ScheduleAwaitable&) = delete;
  ScheduleAwaitable& operator=(const ScheduleAwaitable&) = delete;

  [[nodiscard]] bool await_ready() const noexcept {
    scheduler_.assertSeededOwner();
    return scheduler_.workerCount() == 0;
  }
  void await_suspend(std::coroutine_handle<> handle) noexcept;
  void await_resume() const noexcept {}

private:
  friend class TaskScheduler;
  explicit ScheduleAwaitable(TaskScheduler& scheduler) : scheduler_(scheduler) {}

  TaskScheduler& scheduler_;
  CoroutineResumption resumption_;
};

#else  // DONNER_THREADING_ENABLED

// Threading compiled out: the same API, with every task run inline on its calling thread. The
// options are accepted and ignored, including a seed: no worker starts, and the scheduling width is
// zero, so every client takes its serial path.

class TaskScheduler;
class TaskScope;
class AsyncTaskScope;
namespace detail {
struct ParallelForAccess;
class TaskPromiseBase;
}  // namespace detail

/// The steps a parallel loop reports to test hooks. Without threading there are no hooks.
enum class SchedulerStep : std::uint8_t {
  ParallelForBeforeClaim,  //!< A loop participant is about to claim a range.
  ParallelForAfterClaim,   //!< A loop participant has claimed or exhausted the range.
};

/// Always empty without threading: there are no slots to adopt.
class AdoptedThread {
public:
  AdoptedThread() = default;
  AdoptedThread(const AdoptedThread&) = delete;
  AdoptedThread& operator=(const AdoptedThread&) = delete;
  AdoptedThread(AdoptedThread&&) = delete;
  AdoptedThread& operator=(AdoptedThread&&) = delete;

  /// Always false.
  [[nodiscard]] explicit operator bool() const { return false; }
};

/// Never suspends: the coroutine continues on the calling thread.
class ScheduleAwaitable {
public:
  ScheduleAwaitable(const ScheduleAwaitable&) = delete;
  ScheduleAwaitable& operator=(const ScheduleAwaitable&) = delete;

  [[nodiscard]] bool await_ready() const noexcept { return true; }
  void await_suspend(std::coroutine_handle<>) const noexcept {}
  void await_resume() const noexcept {}

private:
  friend class TaskScheduler;
  ScheduleAwaitable() = default;
};

/**
 * The task scheduler with threading compiled out: it starts no thread, and every scope runs each
 * spawned task inline on the spawning thread. It takes no locks: calls on one scheduler, including
 * the default scheduler, must not overlap, and a program that uses it from several threads must
 * serialize those calls itself.
 */
class TaskScheduler {
public:
  /// Accepts \p options and ignores everything but the coroutine frame retention.
  explicit TaskScheduler(TaskSchedulerOptions options)
      : options_(options), framePool_(options.retainedCoroutineFrameBytes) {}

  TaskScheduler(const TaskScheduler&) = delete;
  TaskScheduler(TaskScheduler&&) = delete;
  TaskScheduler& operator=(const TaskScheduler&) = delete;
  TaskScheduler& operator=(TaskScheduler&&) = delete;

  /// Fails a release assertion if a \ref TaskScope, \ref AsyncTaskScope or coroutine frame of
  /// this scheduler is live.
  ~TaskScheduler() {
    framePool_.assertNoLiveFrames();
    UTILS_RELEASE_ASSERT_MSG(
        liveScopes_ == 0, "A task scheduler was destroyed with a live TaskScope or AsyncTaskScope");
  }

  /// Always zero.
  [[nodiscard]] std::size_t workerCount() const { return 0; }

  /// Always zero: work runs inline.
  [[nodiscard]] std::size_t schedulingWidth() const { return 0; }

  /// Always true: a join runs only the caller's own work.
  [[nodiscard]] bool canJoinWithoutRunningUnrelatedTasks() const { return true; }

  /// Always zero.
  [[nodiscard]] std::size_t workerQosRefusals() const { return 0; }

  /// The requested worker stack size; no worker uses it.
  [[nodiscard]] std::size_t workerStackBytes() const { return options_.workerStackBytes; }

  /// Always empty: no thread has measured stack bounds.
  [[nodiscard]] static std::optional<StackBounds> TryCurrentThreadUsableStack() {
    return std::nullopt;
  }

  /// Always false: threading is compiled out and no worker threads exist.
  [[nodiscard]] static bool IsCurrentThreadWorker() noexcept { return false; }

  /// Always true: threading is compiled out.
  [[nodiscard]] bool threadingDisabledByConfiguration() const { return true; }

  /// Continues the caller inline.
  [[nodiscard]] ScheduleAwaitable schedule() noexcept { return ScheduleAwaitable(); }

  /// Always returns an empty guard.
  [[nodiscard]] AdoptedThread adopt() { return {}; }

private:
  friend class TaskScope;
  friend class AsyncTaskScope;
  friend class detail::TaskPromiseBase;

  const TaskSchedulerOptions options_;
  CoroutineFramePool framePool_;
  std::size_t liveScopes_ = 0;
};

/// A scope whose spawns run inline on the spawning thread. Joined by construction.
class TaskScope {
public:
  /// @param scheduler Counts the scope as live; must outlive it.
  explicit TaskScope(TaskScheduler& scheduler) : scheduler_(scheduler) { ++scheduler_.liveScopes_; }
  ~TaskScope() { --scheduler_.liveScopes_; }

  TaskScope(const TaskScope&) = delete;
  TaskScope(TaskScope&&) = delete;
  TaskScope& operator=(const TaskScope&) = delete;
  TaskScope& operator=(TaskScope&&) = delete;

  /// Runs \p work now, on the calling thread.
  template <typename F>
  void spawn(F&& work) {
    work();
  }

  /// Returns false and leaves \p work with the caller: nothing can be queued.
  template <typename F>
  [[nodiscard]] bool trySpawn(F&&) {
    return false;
  }

  /// Returns at once: every spawn has already run.
  void wait() {}

  /// Records the request. Spawns run inline, so none is skipped.
  void requestStop() { stop_.request(); }

  /// Whether \ref requestStop was called.
  [[nodiscard]] bool stopRequested() const { return stop_.requested(); }

private:
  TaskScheduler& scheduler_;
  ScopeStop stop_;
};

/// Runs \p a, then \p b, on the calling thread.
template <typename A, typename B>
void Join(TaskScheduler&, A&& a, B&& b) {
  a();
  b();
}

/// A coroutine's scope whose spawns run inline; its join completes without suspending.
class AsyncTaskScope {
public:
  /// @param scheduler Counts the scope as live; must outlive it.
  explicit AsyncTaskScope(TaskScheduler& scheduler) : scheduler_(scheduler) {
    ++scheduler_.liveScopes_;
  }

  /// Fails a release assertion unless the scope was joined.
  ~AsyncTaskScope() {
    UTILS_RELEASE_ASSERT_MSG(joinCompleted_, "An AsyncTaskScope must be joined before destruction");
    --scheduler_.liveScopes_;
  }

  AsyncTaskScope(const AsyncTaskScope&) = delete;
  AsyncTaskScope(AsyncTaskScope&&) = delete;
  AsyncTaskScope& operator=(const AsyncTaskScope&) = delete;
  AsyncTaskScope& operator=(AsyncTaskScope&&) = delete;

  /// Runs \p work now. Fails a release assertion after the join started.
  template <typename F>
  void spawn(F&& work) {
    assertCanSpawn();
    work();
  }

  /// Returns false and leaves \p work with the caller. Fails a release assertion after the join
  /// started.
  template <typename F>
  [[nodiscard]] bool trySpawn(F&&) {
    assertCanSpawn();
    return false;
  }

  /// Completes without suspending: every spawn has already run.
  class JoinAwaitable {
  public:
    JoinAwaitable(const JoinAwaitable&) = delete;
    JoinAwaitable& operator=(const JoinAwaitable&) = delete;

    [[nodiscard]] bool await_ready() const noexcept { return true; }
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept { scope_.joinCompleted_ = true; }

  private:
    friend class AsyncTaskScope;
    explicit JoinAwaitable(AsyncTaskScope& scope) : scope_(scope) {}

    AsyncTaskScope& scope_;
  };

  /// Records the request. Spawns run inline, so none is skipped.
  void requestStop() { stop_.request(); }

  /// Whether \ref requestStop was called.
  [[nodiscard]] bool stopRequested() const { return stop_.requested(); }

  /// Joins; fails a release assertion on a second join.
  [[nodiscard]] JoinAwaitable join() noexcept {
    UTILS_RELEASE_ASSERT_MSG(!joinStarted_, "An AsyncTaskScope may be joined only once");
    joinStarted_ = true;
    return JoinAwaitable(*this);
  }

private:
  void assertCanSpawn() const {
    UTILS_RELEASE_ASSERT_MSG(!joinStarted_, "An AsyncTaskScope cannot be reopened after join");
  }

  TaskScheduler& scheduler_;
  ScopeStop stop_;
  bool joinStarted_ = false;
  bool joinCompleted_ = false;
};

namespace detail {

/// Loop instrumentation, which has no hooks to call without threading.
struct ParallelForAccess {
  static void Notify(TaskScheduler&, SchedulerStep) {}
};

}  // namespace detail

#endif  // DONNER_THREADING_ENABLED

}  // namespace donner::tasks
