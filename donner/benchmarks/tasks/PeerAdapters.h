#pragma once
/// @file
/// One thin adapter per scheduler in the peer benchmark, each expressing the workloads in that
/// scheduler's natural form. Every adapter is built for a number of *participating* threads: its
/// pool workers plus the calling thread when the scheduler lets the caller run tasks.
///
/// Each adapter provides, where the scheduler can express it:
/// - `run(body)`: runs `body` on the calling thread in the scheduler's context, so that it may
///   fork, spawn and loop.
/// - `fork2(a, b)`: runs both closures, possibly in parallel, and returns when both finished.
/// - `spawnEach(k, f)`: calls `f(i)` for `i` below `k` as tasks of one group and joins them.
/// - `parallelFor(n, grain, body)`: calls `body(first, last)` over `[0, n)`; grain 0 is the
///   scheduler's automatic grain.
/// - `group(setup)`: `setup(spawner)` and every task may call `spawner.trySpawn(f)`, which runs
///   `f` as a task of the group or returns false; the call returns when all have finished.
/// - `submitFromOutside(f)`: from a thread that runs no tasks, queues one task, and returns
///   once it ran, without running it on the calling thread.

#include <TaskScheduler.h>
#include <utils/JobSystem.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <taskflow/algorithm/for_each.hpp>
#include <taskflow/taskflow.hpp>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/tasks/ParallelFor.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tasks/TaskScope.h"

namespace donner::benchmarks {

/// Spins until \p flag is set; for latency measurements, where sleeping would add a wake.
inline void SpinUntil(const std::atomic<bool>& flag) {
  while (!flag.load(std::memory_order_acquire)) {}
}

/// Donner's scheduler. With \p adoptCaller, the calling thread is adopted, so it runs tasks while
/// it waits and the pool has one worker fewer than the participating count; otherwise every
/// participating thread is a worker and the caller is a plain waiter. Zero participating threads
/// without adoption is the zero-worker mode, where every spawn runs inline.
class DonnerAdapter {
public:
  DonnerAdapter(int participating, bool adoptCaller)
      : scheduler_(tasks::TaskSchedulerOptions{
            .workerCount =
                static_cast<std::size_t>(adoptCaller ? participating - 1 : participating)}) {
    if (adoptCaller) {
      adopted_.reset(new tasks::AdoptedThread(scheduler_.adopt()));
    }
  }

  DonnerAdapter(DonnerAdapter&&) = delete;

  template <typename F>
  void run(F&& body) {
    body();
  }

  template <typename A, typename B>
  void fork2(A&& a, B&& b) {
    tasks::Join(scheduler_, std::forward<A>(a), std::forward<B>(b));
  }

  template <typename F>
  void spawnEach(std::size_t k, const F& f) {
    tasks::TaskScope scope(scheduler_);
    for (std::size_t i = 0; i < k; ++i) {
      scope.spawn([&f, i] { f(i); });
    }
    scope.wait();
  }

  template <typename F>
  void parallelFor(std::size_t n, std::size_t grain, const F& body) {
    // Adaptive splitting is the automatic form: grain 1 lets it split down to single items.
    tasks::ParallelFor(scheduler_, 0, n, grain == 0 ? 1 : grain, body);
  }

  /// The spawner a group's tasks receive.
  class Spawner {
  public:
    explicit Spawner(tasks::TaskScope& scope) : scope_(scope) {}
    template <typename F>
    bool trySpawn(F&& f) {
      return scope_.trySpawn(std::forward<F>(f));
    }

  private:
    tasks::TaskScope& scope_;
  };

  template <typename Setup>
  void group(Setup&& setup) {
    tasks::TaskScope scope(scheduler_);
    Spawner spawner(scope);
    setup(spawner);
    scope.wait();
  }

  template <typename F>
  void submitFromOutside(F&& f) {
    tasks::TaskScope scope(scheduler_);
    scope.spawn(std::forward<F>(f));
    scope.wait();
  }

  [[nodiscard]] tasks::TaskScheduler& scheduler() { return scheduler_; }

private:
  tasks::TaskScheduler scheduler_;
  std::unique_ptr<tasks::AdoptedThread> adopted_;
};

/// Taskflow: an executor with every participating thread as a worker; the caller waits.
class TaskflowAdapter {
public:
  explicit TaskflowAdapter(int participating)
      : executor_(static_cast<std::size_t>(participating)) {}

  template <typename F>
  void run(F&& body) {
    tf::Taskflow flow;
    flow.emplace([&](tf::Runtime& rt) {
      Current scoped(&rt);
      body();
    });
    executor_.run(flow).wait();
  }

  template <typename A, typename B>
  void fork2(A&& a, B&& b) {
    // Forks nested in `a` attach to the same runtime, so the corun below also waits for them, as
    // in Taskflow's own recursive examples.
    tf::Runtime& rt = *current_;
    rt.silent_async([&b](tf::Runtime& inner) {
      Current scoped(&inner);
      b();
    });
    a();
    rt.corun();
  }

  template <typename F>
  void spawnEach(std::size_t k, const F& f) {
    tf::Runtime& rt = *current_;
    for (std::size_t i = 0; i < k; ++i) {
      rt.silent_async([&f, i](tf::Runtime& inner) {
        Current scoped(&inner);
        f(i);
      });
    }
    rt.corun();
  }

  template <typename F>
  void parallelFor(std::size_t n, std::size_t grain, const F& body) {
    tf::Taskflow flow;
    if (grain == 0) {
      flow.for_each_index(std::size_t{0}, n, std::size_t{1},
                          [&body](std::size_t i) { body(i, i + 1); });
    } else {
      const std::size_t chunks = (n + grain - 1) / grain;
      flow.for_each_index(std::size_t{0}, chunks, std::size_t{1}, [&body, grain, n](std::size_t c) {
        body(c * grain, std::min(n, (c + 1) * grain));
      });
    }
    executor_.corun(flow);
  }

  class Spawner {
  public:
    template <typename F>
    bool trySpawn(F&& f) {
      current_->silent_async([f = std::forward<F>(f)](tf::Runtime& inner) mutable {
        Current scoped(&inner);
        f();
        inner.corun();
      });
      return true;
    }
  };

  template <typename Setup>
  void group(Setup&& setup) {
    Spawner spawner;
    setup(spawner);
    current_->corun();
  }

  template <typename F>
  void submitFromOutside(F&& f) {
    executor_.silent_async(std::forward<F>(f));
    executor_.wait_for_all();
  }

private:
  /// The runtime of the task running on this thread.
  static inline thread_local tf::Runtime* current_ = nullptr;

  struct Current {
    explicit Current(tf::Runtime* rt) : previous(current_) { current_ = rt; }
    ~Current() { current_ = previous; }
    tf::Runtime* previous;
  };

  tf::Executor executor_;
};

/// enkiTS: the calling thread is enkiTS's main thread and runs tasks while it waits, so the pool
/// has one task thread fewer than the participating count.
class EnkiAdapter {
public:
  explicit EnkiAdapter(int participating) {
    scheduler_.Initialize(static_cast<std::uint32_t>(participating));
  }

  template <typename F>
  void run(F&& body) {
    body();
  }

  template <typename A, typename B>
  void fork2(A&& a, B&& b) {
    enki::TaskSet second(1, [&b](enki::TaskSetPartition, std::uint32_t) { b(); });
    scheduler_.AddTaskSetToPipe(&second);
    a();
    scheduler_.WaitforTask(&second);
  }

  template <typename F>
  void spawnEach(std::size_t k, const F& f) {
    enki::TaskSet set(static_cast<std::uint32_t>(k),
                      [&f](enki::TaskSetPartition range, std::uint32_t) {
                        for (std::uint32_t i = range.start; i < range.end; ++i) {
                          f(i);
                        }
                      });
    scheduler_.AddTaskSetToPipe(&set);
    scheduler_.WaitforTask(&set);
  }

  template <typename F>
  void parallelFor(std::size_t n, std::size_t grain, const F& body) {
    enki::TaskSet set(
        static_cast<std::uint32_t>(n),
        [&body](enki::TaskSetPartition range, std::uint32_t) { body(range.start, range.end); });
    if (grain != 0) {
      set.m_MinRange = static_cast<std::uint32_t>(grain);
    }
    scheduler_.AddTaskSetToPipe(&set);
    scheduler_.WaitforTask(&set);
  }

  /// Task sets live in a group-owned list until the group's wait, because enkiTS references them.
  class Spawner {
  public:
    explicit Spawner(EnkiAdapter& owner) : owner_(owner) {}

    template <typename F>
    bool trySpawn(F&& f) {
      enki::TaskSet* set = nullptr;
      {
        std::lock_guard lock(mutex_);
        set = &sets_.emplace_back(
            1, [f = std::forward<F>(f)](enki::TaskSetPartition, std::uint32_t) mutable { f(); });
      }
      owner_.scheduler_.AddTaskSetToPipe(set);
      return true;
    }

    void waitAll() {
      std::size_t waited = 0;
      while (true) {
        enki::TaskSet* next = nullptr;
        {
          std::lock_guard lock(mutex_);
          if (waited == sets_.size()) {
            return;
          }
          next = &sets_[waited];
        }
        owner_.scheduler_.WaitforTask(next);
        ++waited;
      }
    }

  private:
    EnkiAdapter& owner_;
    std::mutex mutex_;
    std::deque<enki::TaskSet> sets_;
  };

  template <typename Setup>
  void group(Setup&& setup) {
    Spawner spawner(*this);
    setup(spawner);
    spawner.waitAll();
  }

  template <typename F>
  void submitFromOutside(F&& f) {
    std::atomic<bool> done{false};
    enki::TaskSet set(1, [&](enki::TaskSetPartition, std::uint32_t) {
      f();
      done.store(true, std::memory_order_release);
    });
    scheduler_.AddTaskSetToPipe(&set);
    // Spin instead of WaitforTask, which would run the task on this thread.
    SpinUntil(done);
    scheduler_.WaitforTask(&set);
  }

private:
  enki::TaskScheduler scheduler_;
};

/// Filament's JobSystem: the calling thread is adopted and runs jobs while it waits, so the pool
/// has one worker fewer than the participating count.
class FilamentAdapter {
public:
  explicit FilamentAdapter(int participating)
      // Zero would ask Filament to choose a pool size; one participating thread is its
      // single-threaded mode.
      : jobs_(participating == 1 ? utils::JobSystem::SINGLE_THREADED
                                 : static_cast<std::uint32_t>(participating - 1),
              1) {
    jobs_.adopt();
  }

  ~FilamentAdapter() { jobs_.emancipate(); }

  template <typename F>
  void run(F&& body) {
    body();
  }

  template <typename A, typename B>
  void fork2(A&& a, B&& b) {
    auto* parent = jobs_.createJob();
    jobs_.run(jobs_.createJob(parent, Call(&b)));
    a();
    jobs_.runAndWait(parent);
  }

  template <typename F>
  void spawnEach(std::size_t k, const F& f) {
    // A parent counts its children in 14 bits and the pool holds 16,384 jobs, so a larger group
    // runs as consecutive waves.
    constexpr std::size_t kWave = 4096;
    for (std::size_t begin = 0; begin < k; begin += kWave) {
      const std::size_t end = std::min(k, begin + kWave);
      auto* parent = jobs_.createJob();
      for (std::size_t i = begin; i < end; ++i) {
        const F* fp = &f;
        jobs_.run(jobs_.createJob(
            parent, [fp, i](utils::JobSystem&, utils::JobSystem::Job*) { (*fp)(i); }));
      }
      jobs_.runAndWait(parent);
    }
  }

  /// A fixed chunk size; Filament's own automatic splitter is `CountSplitter<16>`.
  struct GrainSplitter {
    std::uint32_t grain;
    [[nodiscard]] std::uint32_t getChunkSize() const { return grain; }
  };

  template <typename F>
  void parallelFor(std::size_t n, std::size_t grain, const F& body) {
    const auto functor = [&body](std::uint32_t start, std::uint32_t count) {
      body(start, std::size_t{start} + count);
    };
    utils::JobSystem::Job* job =
        grain == 0 ? utils::jobs::parallel_for(jobs_, nullptr, 0, static_cast<std::uint32_t>(n),
                                               std::cref(functor), utils::jobs::CountSplitter<16>())
                   : utils::jobs::parallel_for(jobs_, nullptr, 0, static_cast<std::uint32_t>(n),
                                               std::cref(functor),
                                               GrainSplitter{static_cast<std::uint32_t>(grain)});
    jobs_.runAndWait(job);
  }

  /// Closures live in a group-owned list; each job holds only a pointer to its closure.
  class Spawner {
  public:
    Spawner(FilamentAdapter& owner, utils::JobSystem::Job* parent)
        : owner_(owner), parent_(parent) {}

    template <typename F>
    bool trySpawn(F&& f) {
      std::function<void()>* closure = nullptr;
      {
        std::lock_guard lock(mutex_);
        closure = &closures_.emplace_back(std::forward<F>(f));
      }
      utils::JobSystem::Job* job = owner_.jobs_.createJob(
          parent_, [closure](utils::JobSystem&, utils::JobSystem::Job*) { (*closure)(); });
      if (job == nullptr) {
        return false;  // The job pool is full; the caller runs the work itself.
      }
      owner_.jobs_.run(job);
      return true;
    }

  private:
    FilamentAdapter& owner_;
    utils::JobSystem::Job* parent_;
    std::mutex mutex_;
    std::deque<std::function<void()>> closures_;
  };

  template <typename Setup>
  void group(Setup&& setup) {
    auto* parent = jobs_.createJob();
    Spawner spawner(*this, parent);
    setup(spawner);
    jobs_.runAndWait(parent);
  }

  template <typename F>
  void submitFromOutside(F&& f) {
    std::atomic<bool> done{false};
    struct Work {
      F* f;
      std::atomic<bool>* done;
    } work{&f, &done};
    jobs_.run(jobs_.createJob(nullptr, [work](utils::JobSystem&, utils::JobSystem::Job*) {
      (*work.f)();
      work.done->store(true, std::memory_order_release);
    }));
    // Spin instead of waiting, which would run the job on this thread.
    SpinUntil(done);
  }

private:
  template <typename F>
  static auto Call(F* f) {
    return [f](utils::JobSystem&, utils::JobSystem::Job*) { (*f)(); };
  }

  utils::JobSystem jobs_;
};

/// The baseline: a fixed pool of threads sharing one mutex, one condition variable and one FIFO.
/// It expresses only flat work: a waiter does not run tasks, so nested forks would deadlock.
class ThreadPoolAdapter {
public:
  explicit ThreadPoolAdapter(int participating) {
    for (int i = 0; i < participating; ++i) {
      threads_.emplace_back([this] { workerLoop(); });
    }
  }

  ~ThreadPoolAdapter() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    available_.notify_all();
    for (std::thread& thread : threads_) {
      thread.join();
    }
  }

  template <typename F>
  void run(F&& body) {
    body();
  }

  template <typename F>
  void spawnEach(std::size_t k, const F& f) {
    Latch latch(k);
    {
      std::lock_guard lock(mutex_);
      for (std::size_t i = 0; i < k; ++i) {
        queue_.emplace_back([&f, &latch, i] {
          f(i);
          latch.countDown();
        });
      }
    }
    available_.notify_all();
    latch.wait();
  }

  template <typename F>
  void parallelFor(std::size_t n, std::size_t grain, const F& body) {
    const std::size_t chunk =
        grain == 0 ? std::max<std::size_t>(1, n / (8 * threads_.size())) : grain;
    const std::size_t chunks = (n + chunk - 1) / chunk;
    spawnEach(chunks,
              [&body, chunk, n](std::size_t c) { body(c * chunk, std::min(n, (c + 1) * chunk)); });
  }

  template <typename F>
  void submitFromOutside(F&& f) {
    spawnEach(1, [&f](std::size_t) { f(); });
  }

private:
  class Latch {
  public:
    explicit Latch(std::size_t count) : count_(count) {}
    void countDown() {
      std::lock_guard lock(mutex_);
      if (--count_ == 0) {
        done_.notify_all();
      }
    }
    void wait() {
      std::unique_lock lock(mutex_);
      done_.wait(lock, [this] { return count_ == 0; });
    }

  private:
    std::mutex mutex_;
    std::condition_variable done_;
    std::size_t count_;
  };

  void workerLoop() {
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock lock(mutex_);
        available_.wait(lock, [this] { return stop_ || !queue_.empty(); });
        if (queue_.empty()) {
          return;
        }
        task = std::move(queue_.front());
        queue_.pop_front();
      }
      task();
    }
  }

  std::mutex mutex_;
  std::condition_variable available_;
  std::deque<std::function<void()>> queue_;
  bool stop_ = false;
  std::vector<std::thread> threads_;
};

}  // namespace donner::benchmarks
