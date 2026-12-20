/// @file
/// The scheduler peer benchmark: workloads W1 to W8 on Donner's scheduler and on each available
/// peer, through the adapters in PeerAdapters.h. Each case builds its pool before timing, checks
/// its output in one untimed pass after its timed loop against the serial computation, with every
/// item counted exactly once, and reports the metric its workload names. Run one case per process
/// so that only one pool exists at a time.
///
/// Case names are `W<n>_<workload>/<peer>/threads:<participating>/<parameters>`.

#include <benchmark/benchmark.h>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <libfork/core.hpp>
#include <libfork/schedule.hpp>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "donner/base/ThreadingConfig.h"
#include "donner/base/tasks/AsyncTaskScope.h"
#include "donner/base/tasks/Task.h"
#include "donner/benchmarks/tasks/PeerAdapters.h"
#include "donner/benchmarks/tasks/PeerWorkloads.h"

namespace donner::benchmarks {
namespace {

using Clock = std::chrono::steady_clock;

/// Participating thread counts: 1, 2, 4, 8 and the machine's full count.
std::vector<int> ThreadCounts() {
  const int full = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
  std::vector<int> counts;
  for (int n : {1, 2, 4, 8}) {
    if (n < full) {
      counts.push_back(n);
    }
  }
  counts.push_back(full);
  return counts;
}

/// The process's peak resident set in KiB; `ru_maxrss` is in KiB on Linux and in bytes on macOS.
double PeakRssKiB() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
#if defined(__APPLE__)
  return static_cast<double>(usage.ru_maxrss) / 1024.0;
#else
  return static_cast<double>(usage.ru_maxrss);
#endif
}

/// Reports the per-unit time of \p units units per iteration.
void ReportPerUnit(benchmark::State& state, double units, const char* name) {
  state.counters[name] =
      benchmark::Counter(static_cast<double>(state.iterations()) * units,
                         benchmark::Counter::kIsRate | benchmark::Counter::kInvert);
}

// ------------------------------------------------------------------------------------------------
// Workload bodies, generic over the adapter.

/// Per-item visit counts for the one untimed validation pass after each case's timed loop, which
/// catches an item that ran twice or not at all; outside that pass no visit is counted.
class Visits {
public:
  explicit Visits(std::size_t items) : counts_(items) {}

  void count(std::size_t item) { counts_[item].fetch_add(1, std::memory_order_relaxed); }
  void call() { calls_.fetch_add(1, std::memory_order_relaxed); }

  [[nodiscard]] bool eachOnce() const {
    return std::all_of(counts_.begin(), counts_.end(), [](const std::atomic<std::uint32_t>& c) {
      return c.load(std::memory_order_relaxed) == 1;
    });
  }
  [[nodiscard]] std::uint64_t calls() const { return calls_.load(std::memory_order_relaxed); }

private:
  std::vector<std::atomic<std::uint32_t>> counts_;
  std::atomic<std::uint64_t> calls_{0};
};

/// The validation pass's counts, or null while timing. Set before the pass spawns any task and
/// cleared after its join, so the scheduler's publication orders it for every task.
Visits* gVisits = nullptr;

/// Counts visits for the lifetime of the object.
class ValidationPass {
public:
  explicit ValidationPass(Visits& visits) { gVisits = &visits; }
  ~ValidationPass() { gVisits = nullptr; }
  ValidationPass(const ValidationPass&) = delete;
  ValidationPass& operator=(const ValidationPass&) = delete;
};

inline void CountVisit(std::size_t item) {
  if (gVisits != nullptr) {
    gVisits->count(item);
  }
}

/// W2 and W4: writes each item's body result into `out`.
struct LoopBody {
  std::vector<std::uint64_t>* out;
  const std::vector<float>* costs;  //!< Per-item cost in ns, or null for a uniform cost.
  double uniformNs;
  void operator()(std::size_t first, std::size_t last) const {
    for (std::size_t i = first; i < last; ++i) {
      (*out)[i] = BusyBody::Run(i, costs != nullptr ? (*costs)[i] : uniformNs);
      CountVisit(i);
    }
  }
};

/// Select direct calls in the W6 reference. Recursive lambdas can otherwise introduce
/// out-of-line closure construction and an extra stack frame at every branch.
struct SerialRecursion {};

template <typename A>
std::uint64_t ForkFib(A& adapter, int n, int cutoff) {
  if (gVisits != nullptr) {
    gVisits->call();
  }
  if (n < 2) {
    return static_cast<std::uint64_t>(n);
  }
  if (n <= cutoff) {
    return SerialFib(n);
  }
  if constexpr (std::is_same_v<A, SerialRecursion>) {
    return ForkFib(adapter, n - 1, cutoff) + ForkFib(adapter, n - 2, cutoff);
  } else {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    adapter.fork2([&] { a = ForkFib(adapter, n - 1, cutoff); },
                  [&] { b = ForkFib(adapter, n - 2, cutoff); });
    return a + b;
  }
}

constexpr double kTreeNodeNs = 50;

/// Visits `node` and its subtree, forking over the child range by halves.
template <typename A>
void ForkWalkChildren(A& adapter, const Tree& tree, std::vector<std::uint64_t>& out,
                      std::uint32_t first, std::uint32_t last);

template <typename A>
void ForkWalk(A& adapter, const Tree& tree, std::vector<std::uint64_t>& out, std::uint32_t node) {
  out[node] = BusyBody::Run(node, kTreeNodeNs);
  CountVisit(node);
  ForkWalkChildren(adapter, tree, out, tree.firstChild[node], tree.endChild[node]);
}

template <typename A>
void ForkWalkChildren(A& adapter, const Tree& tree, std::vector<std::uint64_t>& out,
                      std::uint32_t first, std::uint32_t last) {
  if (last - first == 0) {
    return;
  }
  if (last - first == 1) {
    ForkWalk(adapter, tree, out, tree.children[first]);
    return;
  }
  const std::uint32_t middle = first + (last - first) / 2;
  adapter.fork2([&] { ForkWalkChildren(adapter, tree, out, first, middle); },
                [&] { ForkWalkChildren(adapter, tree, out, middle, last); });
}

void SerialWalk(const Tree& tree, std::vector<std::uint64_t>& out) {
  for (std::uint32_t node = 0; node < tree.size(); ++node) {
    out[node] = BusyBody::Run(node, kTreeNodeNs);
  }
}

/// Subtrees below this many elements are walked with an explicit stack instead of spawned.
constexpr std::uint32_t kStyleSpawnThreshold = 64;

/// W8: computes `node` from its parent's result, then its subtree, parents before children.
template <typename Spawner>
void StyleSubtree(Spawner& spawner, const Tree& tree, std::vector<std::uint64_t>& out,
                  std::uint32_t root, double bodyNs) {
  std::vector<std::uint32_t> stack{root};
  while (!stack.empty()) {
    const std::uint32_t node = stack.back();
    stack.pop_back();
    for (std::uint32_t c = tree.firstChild[node]; c < tree.endChild[node]; ++c) {
      const std::uint32_t child = tree.children[c];
      out[child] = BusyBody::Run(out[node] ^ child, bodyNs);
      CountVisit(child);
      if (tree.subtreeSize[child] >= kStyleSpawnThreshold &&
          spawner.trySpawn([&spawner, &tree, &out, child, bodyNs] {
            StyleSubtree(spawner, tree, out, child, bodyNs);
          })) {
        continue;
      }
      stack.push_back(child);
    }
  }
}

void SerialStyle(const Tree& tree, std::vector<std::uint64_t>& out, double bodyNs) {
  out[0] = BusyBody::Run(0, bodyNs);
  for (std::uint32_t node = 0; node < tree.size(); ++node) {
    for (std::uint32_t c = tree.firstChild[node]; c < tree.endChild[node]; ++c) {
      const std::uint32_t child = tree.children[c];
      out[child] = BusyBody::Run(out[node] ^ child, bodyNs);
    }
  }
}

template <typename A>
void StylePass(A& adapter, const Tree& tree, std::vector<std::uint64_t>& out, double bodyNs) {
  out[0] = BusyBody::Run(0, bodyNs);
  CountVisit(0);
  adapter.group([&](auto& spawner) { StyleSubtree(spawner, tree, out, 0, bodyNs); });
}

bool Matches(benchmark::State& state, const std::vector<std::uint64_t>& actual,
             const std::vector<std::uint64_t>& expected) {
  if (actual != expected) {
    state.SkipWithError("output differs from the serial computation");
    return false;
  }
  return true;
}

/// Clears `out`, runs `pass` once with visits counted, and checks that every item ran exactly
/// once and the output equals the serial computation.
template <typename Pass>
bool Validate(benchmark::State& state, std::vector<std::uint64_t>& out,
              const std::vector<std::uint64_t>& expected, Pass&& pass) {
  std::fill(out.begin(), out.end(), 0);
  Visits visits(out.size());
  {
    ValidationPass counting(visits);
    pass();
  }
  if (!visits.eachOnce()) {
    state.SkipWithError("an item ran more than once or not at all");
    return false;
  }
  return Matches(state, out, expected);
}

// ------------------------------------------------------------------------------------------------
// Peers and adapter construction.

enum class Peer { Donner, DonnerNonWorker, Taskflow, Enki, Filament, Libfork, ThreadPool };

const char* PeerName(Peer peer) {
  switch (peer) {
    case Peer::Donner: return "donner";
    case Peer::DonnerNonWorker: return "donner_non_worker";
    case Peer::Taskflow: return "taskflow";
    case Peer::Enki: return "enkits";
    case Peer::Filament: return "filament";
    case Peer::Libfork: return "libfork";
    case Peer::ThreadPool: return "std_thread_pool";
  }
  return "?";
}

/// Runs \p f with an adapter for \p peer at \p threads participating threads.
template <typename F>
void WithAdapter(Peer peer, int threads, F&& f) {
  switch (peer) {
    case Peer::Donner: {
      DonnerAdapter a(threads, /*adoptCaller=*/true);
      f(a);
      return;
    }
    case Peer::DonnerNonWorker: {
      DonnerAdapter a(threads, /*adoptCaller=*/false);
      f(a);
      return;
    }
    case Peer::Taskflow: {
      TaskflowAdapter a(threads);
      f(a);
      return;
    }
    case Peer::Enki: {
      EnkiAdapter a(threads);
      f(a);
      return;
    }
    case Peer::Filament: {
      FilamentAdapter a(threads);
      f(a);
      return;
    }
    case Peer::Libfork:
    case Peer::ThreadPool: return;
  }
}

/// Peers with fork-join, used by W1's joins, W3 and W8.
constexpr Peer kForkPeers[] = {Peer::Donner, Peer::Taskflow, Peer::Enki, Peer::Filament};

// ------------------------------------------------------------------------------------------------
// W1: empty spawn and join.

void W1SpawnJoin(benchmark::State& state, Peer peer, int threads, std::size_t k) {
  const auto body = [&](auto& a) {
    a.run([&] {
      for (auto _ : state) {
        a.spawnEach(k, [](std::size_t) {});
      }
      std::atomic<std::size_t> ran{0};
      a.spawnEach(k, [&](std::size_t) { ran.fetch_add(1, std::memory_order_relaxed); });
      if (ran.load() != k) {
        state.SkipWithError("a spawned task did not run exactly once");
      }
    });
  };
  if (peer == Peer::ThreadPool) {
    ThreadPoolAdapter a(threads);
    body(a);
  } else {
    WithAdapter(peer, threads, body);
  }
  ReportPerUnit(state, static_cast<double>(k), "ns_per_task");
}

void W1Join(benchmark::State& state, Peer peer, int threads, bool stolen) {
  WithAdapter(peer, threads, [&](auto& a) {
    a.run([&] {
      for (auto _ : state) {
        if (stolen) {
          // The second closure must start elsewhere before the first returns.
          std::atomic<bool> started{false};
          a.fork2([&] { SpinUntil(started); },
                  [&] { started.store(true, std::memory_order_release); });
        } else {
          a.fork2([] {}, [] {});
        }
      }
    });
  });
  ReportPerUnit(state, 1, "ns_per_join");
}

// ------------------------------------------------------------------------------------------------
// W2 and W4: loops.

constexpr std::size_t kLoopItems = 1'000'000;
constexpr std::size_t kUnevenItems = 100'000;

void Loop(benchmark::State& state, Peer peer, int threads, std::size_t items, std::size_t grain,
          const std::vector<float>* costs, double uniformNs) {
  std::vector<std::uint64_t> expected(items);
  LoopBody{&expected, costs, uniformNs}(0, items);
  std::vector<std::uint64_t> out(items);
  const LoopBody body{&out, costs, uniformNs};
  bool valid = false;
  const auto run = [&](auto& a) {
    a.run([&] {
      for (auto _ : state) {
        a.parallelFor(items, grain, body);
      }
      valid = Validate(state, out, expected, [&] { a.parallelFor(items, grain, body); });
    });
  };
  if (peer == Peer::ThreadPool) {
    ThreadPoolAdapter a(threads);
    run(a);
  } else {
    WithAdapter(peer, threads, run);
  }
  if (valid) {
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations() * items));
  }
}

void W4TaskSet(benchmark::State& state, Peer peer, int threads) {
  const std::vector<float> costs = HeavyTailedCosts(kUnevenItems, 4);
  std::vector<std::uint64_t> expected(kUnevenItems);
  LoopBody{&expected, &costs, 0}(0, kUnevenItems);
  std::vector<std::uint64_t> out(kUnevenItems);
  const LoopBody body{&out, &costs, 0};
  bool valid = false;
  WithAdapter(peer, threads, [&](auto& a) {
    a.run([&] {
      for (auto _ : state) {
        a.spawnEach(kUnevenItems, [&](std::size_t i) { body(i, i + 1); });
      }
      valid = Validate(state, out, expected,
                       [&] { a.spawnEach(kUnevenItems, [&](std::size_t i) { body(i, i + 1); }); });
    });
  });
  if (valid) {
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations() * kUnevenItems));
  }
}

// ------------------------------------------------------------------------------------------------
// W3: recursive fork-join.

constexpr int kFibN = 30;

/// Calls that ForkFib makes, its base cases and serial cutoffs included.
std::uint64_t FibCalls(int n, int cutoff) {
  return 1 + (n < 2 || n <= cutoff ? 0 : FibCalls(n - 1, cutoff) + FibCalls(n - 2, cutoff));
}

/// Forks that ForkFib makes: one per call above the cutoff and above the base case.
std::uint64_t FibForks(int n, int cutoff) {
  return n < 2 || n <= cutoff ? 0 : 1 + FibForks(n - 1, cutoff) + FibForks(n - 2, cutoff);
}

void W3Fib(benchmark::State& state, Peer peer, int threads, int cutoff) {
  const std::uint64_t expected = SerialFib(kFibN);
  std::uint64_t result = 0;
  std::uint64_t calls = 0;
  WithAdapter(peer, threads, [&](auto& a) {
    a.run([&] {
      for (auto _ : state) {
        result = ForkFib(a, kFibN, cutoff);
      }
      Visits visits(0);
      ValidationPass counting(visits);
      result = ForkFib(a, kFibN, cutoff);
      calls = visits.calls();
    });
  });
  if (result != expected || calls != FibCalls(kFibN, cutoff)) {
    state.SkipWithError("fib differs from the serial computation or a call ran twice");
  }
  ReportPerUnit(state, static_cast<double>(FibForks(kFibN, cutoff)), "ns_per_fork");
}

/// libfork's coroutine form of the fork-join workloads.
inline constexpr auto kLibforkFib = [](auto fib, int n, int cutoff) -> lf::task<std::uint64_t> {
  if (n < 2) {
    co_return static_cast<std::uint64_t>(n);
  }
  if (n <= cutoff) {
    co_return SerialFib(n);
  }
  std::uint64_t a = 0;
  std::uint64_t b = 0;
  co_await lf::fork(&a, fib)(n - 1, cutoff);
  co_await lf::call(&b, fib)(n - 2, cutoff);
  co_await lf::join;
  co_return a + b;
};

void W3FibLibfork(benchmark::State& state, int threads, int cutoff) {
  const std::uint64_t expected = SerialFib(kFibN);
  std::uint64_t result = 0;
  lf::lazy_pool pool(static_cast<std::size_t>(threads));
  for (auto _ : state) {
    result = lf::sync_wait(pool, kLibforkFib, kFibN, cutoff);
  }
  if (result != expected) {
    state.SkipWithError("fib differs from the serial computation");
  }
  ReportPerUnit(state, static_cast<double>(FibForks(kFibN, cutoff)), "ns_per_fork");
}

/// Donner's coroutines cannot have two child coroutines in flight from one parent, so there is no
/// pure coroutine form of W3. This hybrid, reported separately and outside the acceptance
/// comparison, spawns the first child as a closure (the closure form below it) into an
/// `AsyncTaskScope` and awaits the second as a `Task`.
tasks::Task<std::uint64_t> HybridFib(tasks::TaskScheduler& scheduler, DonnerAdapter& adapter, int n,
                                     int cutoff) {
  if (n < 2) {
    co_return static_cast<std::uint64_t>(n);
  }
  if (n <= cutoff) {
    co_return SerialFib(n);
  }
  tasks::AsyncTaskScope scope(scheduler);
  std::uint64_t a = 0;
  scope.spawn([&] { a = ForkFib(adapter, n - 1, cutoff); });
  const std::uint64_t b = co_await HybridFib(scheduler, adapter, n - 2, cutoff);
  co_await scope.join();
  co_return a + b;
}

/// A host coroutine that awaits one task and signals the waiting thread when it finishes.
class Root {
public:
  struct promise_type {
    Root get_return_object() {
      return Root(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_always initial_suspend() const noexcept { return {}; }
    struct FinalAwaiter {
      bool await_ready() const noexcept { return false; }
      void await_suspend(std::coroutine_handle<promise_type> handle) const noexcept {
        promise_type& p = handle.promise();
        std::lock_guard lock(*p.mutex);
        *p.done = true;
        p.cv->notify_all();
      }
      void await_resume() const noexcept {}
    };
    FinalAwaiter final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    [[noreturn]] void unhandled_exception() const noexcept { std::abort(); }
    std::mutex* mutex = nullptr;
    std::condition_variable* cv = nullptr;
    bool* done = nullptr;
  };

  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;
  ~Root() { handle_.destroy(); }

  void runToCompletion() {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    handle_.promise().mutex = &mutex;
    handle_.promise().cv = &cv;
    handle_.promise().done = &done;
    handle_.resume();
    std::unique_lock lock(mutex);
    cv.wait(lock, [&] { return done; });
  }

private:
  explicit Root(std::coroutine_handle<promise_type> handle) : handle_(handle) {}
  std::coroutine_handle<promise_type> handle_;
};

Root AwaitFib(tasks::Task<std::uint64_t> task, std::uint64_t& result) {
  result = co_await task;
}

void W3FibHybrid(benchmark::State& state, int threads, int cutoff) {
  DonnerAdapter adapter(threads, /*adoptCaller=*/false);
  std::uint64_t result = 0;
  for (auto _ : state) {
    Root root = AwaitFib(HybridFib(adapter.scheduler(), adapter, kFibN, cutoff), result);
    root.runToCompletion();
  }
  if (result != SerialFib(kFibN)) {
    state.SkipWithError("fib differs from the serial computation");
  }
  ReportPerUnit(state, static_cast<double>(FibForks(kFibN, cutoff)), "ns_per_fork");
}

const Tree& TreeFor(bool balanced) {
  if (balanced) {
    static const Tree kBalanced = BalancedTree(4, 8);  // 87,381 nodes.
    return kBalanced;
  }
  static const Tree kUnbalanced = GeometricTree(2000, 4, 0.2499, 200'000, 19);
  return kUnbalanced;
}

void W3Walk(benchmark::State& state, Peer peer, int threads, bool balanced) {
  const Tree& tree = TreeFor(balanced);
  std::vector<std::uint64_t> expected(tree.size());
  SerialWalk(tree, expected);
  std::vector<std::uint64_t> out(tree.size());
  bool valid = false;
  WithAdapter(peer, threads, [&](auto& a) {
    a.run([&] {
      for (auto _ : state) {
        ForkWalk(a, tree, out, 0);
      }
      valid = Validate(state, out, expected, [&] { ForkWalk(a, tree, out, 0); });
    });
  });
  if (valid) {
    ReportPerUnit(state, static_cast<double>(tree.size()), "ns_per_node");
  }
  state.counters["peak_rss_kb"] = PeakRssKiB();
}

/// The tree and outputs libfork's walk reads; libfork tasks take their arguments by value.
const Tree* gLibforkTree = nullptr;
std::vector<std::uint64_t>* gLibforkOut = nullptr;

inline constexpr auto kLibforkWalk = [](auto walk, std::uint32_t node) -> lf::task<void> {
  const Tree& tree = *gLibforkTree;
  (*gLibforkOut)[node] = BusyBody::Run(node, kTreeNodeNs);
  CountVisit(node);
  const std::uint32_t first = tree.firstChild[node];
  const std::uint32_t last = tree.endChild[node];
  for (std::uint32_t c = first; c < last; ++c) {
    if (c + 1 == last) {
      co_await lf::call(walk)(tree.children[c]);
    } else {
      co_await lf::fork(walk)(tree.children[c]);
    }
  }
  co_await lf::join;
};

void W3WalkLibfork(benchmark::State& state, int threads, bool balanced) {
  const Tree& tree = TreeFor(balanced);
  std::vector<std::uint64_t> expected(tree.size());
  SerialWalk(tree, expected);
  std::vector<std::uint64_t> out(tree.size());
  gLibforkTree = &tree;
  gLibforkOut = &out;
  lf::lazy_pool pool(static_cast<std::size_t>(threads));
  for (auto _ : state) {
    lf::sync_wait(pool, kLibforkWalk, std::uint32_t{0});
  }
  if (Validate(state, out, expected,
               [&] { lf::sync_wait(pool, kLibforkWalk, std::uint32_t{0}); })) {
    ReportPerUnit(state, static_cast<double>(tree.size()), "ns_per_node");
  }
  state.counters["peak_rss_kb"] = PeakRssKiB();
}

// ------------------------------------------------------------------------------------------------
// W5: wake latency from idle.

/// Percentile \p p (0 to 1) of \p samples, which it sorts.
double Percentile(std::vector<double>& samples, double p) {
  std::sort(samples.begin(), samples.end());
  return samples[static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1))];
}

void ReportLatencies(benchmark::State& state, std::vector<double>& latenciesNs) {
  state.counters["p50_ns"] = Percentile(latenciesNs, 0.50);
  state.counters["p99_ns"] = Percentile(latenciesNs, 0.99);
  state.counters["max_ns"] = latenciesNs.back();
}

/// CPU time the whole process consumed while idle for one second, in percent of one core.
double IdleCpuPercent() {
  rusage before{};
  getrusage(RUSAGE_SELF, &before);
  const auto start = Clock::now();
  std::this_thread::sleep_for(std::chrono::seconds(1));
  rusage after{};
  getrusage(RUSAGE_SELF, &after);
  const auto micros = [](const rusage& u) {
    return static_cast<double>(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e6 +
           static_cast<double>(u.ru_utime.tv_usec + u.ru_stime.tv_usec);
  };
  const double wallMicros = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
  return 100.0 * (micros(after) - micros(before)) / wallMicros;
}

constexpr auto kIdleGap = std::chrono::milliseconds(10);

/// Untimed samples each W5 process takes first, about 1 s. They are its warm-up: one timed
/// iteration takes 10,000 samples of at least 10 ms, so the benchmark library's own warm-up would
/// run a whole iteration, and the run driver passes no warm-up time for W5.
constexpr int kWakeLeadInSamples = 100;

/// A thread that is not a pool worker submits one task after the pool was idle for 10 ms.
void W5External(benchmark::State& state, Peer peer, int threads, int samples) {
  std::vector<double> latencies;
  double idleCpu = 0;
  const auto measure = [&](auto& a) {
    const auto sample = [&] {
      std::this_thread::sleep_for(kIdleGap);
      Clock::time_point started;
      const Clock::time_point submitted = Clock::now();
      a.submitFromOutside([&] { started = Clock::now(); });
      return std::chrono::duration<double, std::nano>(started - submitted).count();
    };
    for (int s = 0; s < kWakeLeadInSamples; ++s) {
      sample();
    }
    for (auto _ : state) {
      for (int s = 0; s < samples; ++s) {
        latencies.push_back(sample());
      }
    }
    // A burst, then the idle window.
    std::vector<std::uint64_t> out(kLoopItems);
    a.run([&] { a.parallelFor(kLoopItems, 256, LoopBody{&out, nullptr, 25}); });
    idleCpu = IdleCpuPercent();
  };
  if (peer == Peer::ThreadPool) {
    ThreadPoolAdapter a(threads);
    measure(a);
  } else {
    WithAdapter(peer, threads, measure);
  }
  ReportLatencies(state, latencies);
  state.counters["idle_cpu_percent_of_core"] = idleCpu;
}

/// A worker pushes one task locally after the pool was idle for 10 ms; another thread takes it.
void W5LocalPush(benchmark::State& state, Peer peer, int threads, int samples) {
  std::vector<double> latencies;
  WithAdapter(peer, threads, [&](auto& a) {
    a.run([&] {
      const auto sample = [&] {
        std::this_thread::sleep_for(kIdleGap);
        std::atomic<bool> started{false};
        Clock::time_point startedAt;
        const Clock::time_point pushed = Clock::now();
        a.fork2([&] { SpinUntil(started); },
                [&] {
                  startedAt = Clock::now();
                  started.store(true, std::memory_order_release);
                });
        return std::chrono::duration<double, std::nano>(startedAt - pushed).count();
      };
      for (int s = 0; s < kWakeLeadInSamples; ++s) {
        sample();
      }
      for (auto _ : state) {
        for (int s = 0; s < samples; ++s) {
          latencies.push_back(sample());
        }
      }
    });
  });
  ReportLatencies(state, latencies);
}

// ------------------------------------------------------------------------------------------------
// W6: single-thread overhead.

enum class Overhead { Serial, ZeroWorkers, OneWorker, CompiledOut };

const char* OverheadName(Overhead mode) {
  switch (mode) {
    case Overhead::Serial: return "serial";
    case Overhead::ZeroWorkers: return "donner_zero_workers";
    case Overhead::OneWorker: return "donner_one_worker";
    case Overhead::CompiledOut: return "donner_compiled_out";
  }
  return "?";
}

void W6Loop(benchmark::State& state, Overhead mode) {
  std::vector<std::uint64_t> expected(kLoopItems);
  const LoopBody reference{&expected, nullptr, 25};
  reference(0, kLoopItems);
  std::vector<std::uint64_t> out(kLoopItems);
  const LoopBody body{&out, nullptr, 25};
  bool valid = false;
  if (mode == Overhead::Serial) {
    for (auto _ : state) {
      body(0, kLoopItems);
      benchmark::ClobberMemory();
    }
    valid = Validate(state, out, expected, [&] { body(0, kLoopItems); });
  } else {
    const bool worker = mode == Overhead::OneWorker;
    DonnerAdapter a(worker ? 1 : 0, /*adoptCaller=*/false);
    if (a.scheduler().workerCount() != (worker ? 1u : 0u)) {
      state.SkipWithError("W6 did not obtain the requested worker count");
      return;
    }
    for (auto _ : state) {
      a.parallelFor(kLoopItems, 256, body);
      benchmark::ClobberMemory();
    }
    valid = Validate(state, out, expected, [&] { a.parallelFor(kLoopItems, 256, body); });
  }
  if (valid) {
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations() * kLoopItems));
  }
}

/// Run one complete tree per iteration, then validate the recursion and its execution context
/// in a separate pass. The submitting thread must stay out of the single worker's subtree.
template <typename Run>
void MeasureW6Fib(benchmark::State& state, int cutoff, bool worker, Run&& run) {
  std::uint64_t result = 0;
  for (auto _ : state) {
    int n = kFibN;
    benchmark::DoNotOptimize(n);
    run([&](auto& adapter) { result = ForkFib(adapter, n, cutoff); });
    benchmark::DoNotOptimize(result);
  }
  const std::uint64_t expected = SerialFib(kFibN);
  if (result != expected) {
    state.SkipWithError("timed Fibonacci result differs from the serial computation");
    return;
  }
  Visits visits(0);
  bool workerRoot = false;
  {
    ValidationPass counting(visits);
    run([&](auto& adapter) {
      workerRoot = tasks::TaskScheduler::IsCurrentThreadWorker();
      result = ForkFib(adapter, kFibN, cutoff);
    });
  }
  if (workerRoot != worker || result != expected || visits.calls() != FibCalls(kFibN, cutoff)) {
    state.SkipWithError("W6 recursion ran on the wrong thread or visited the wrong call tree");
    return;
  }
  state.counters["validated_calls"] = static_cast<double>(visits.calls());
  state.counters["worker_root"] = workerRoot ? 1.0 : 0.0;
}

void W6Fib(benchmark::State& state, Overhead mode, int cutoff) {
  if (mode == Overhead::Serial) {
    SerialRecursion serial;
    MeasureW6Fib(state, cutoff, false, [&](auto&& body) { body(serial); });
    return;
  }

  const bool worker = mode == Overhead::OneWorker;
  DonnerAdapter adapter(worker ? 1 : 0, /*adoptCaller=*/false);
  if (worker) {
    MeasureW6Fib(state, cutoff, true,
                 [&](auto&& body) { adapter.submitFromOutside([&] { body(adapter); }); });
  } else {
    MeasureW6Fib(state, cutoff, false, [&](auto&& body) { body(adapter); });
  }
}

// ------------------------------------------------------------------------------------------------
// W8: a style-pass-shaped tree walk, started by a thread that is not a pool worker.

void W8Style(benchmark::State& state, Peer peer, int threads, std::uint32_t elements,
             double bodyNs) {
  const Tree tree = StyleTree(elements, elements);
  std::vector<std::uint64_t> expected(tree.size());
  SerialStyle(tree, expected, bodyNs);
  std::vector<std::uint64_t> out(tree.size());
  if (peer == Peer::Libfork || peer == Peer::ThreadPool) {
    return;
  }
  WithAdapter(peer, threads, [&](auto& a) {
    a.run([&] {
      for (auto _ : state) {
        StylePass(a, tree, out, bodyNs);
      }
      Validate(state, out, expected, [&] { StylePass(a, tree, out, bodyNs); });
    });
  });
}

void W8Serial(benchmark::State& state, std::uint32_t elements, double bodyNs) {
  const Tree tree = StyleTree(elements, elements);
  std::vector<std::uint64_t> out(tree.size());
  for (auto _ : state) {
    SerialStyle(tree, out, bodyNs);
    benchmark::DoNotOptimize(out.data());
  }
}

// ------------------------------------------------------------------------------------------------
// Registration.

std::string Name(const char* workload, const char* peer, int threads, const std::string& rest) {
  return std::string(workload) + "/" + peer + "/threads:" + std::to_string(threads) +
         (rest.empty() ? "" : "/" + rest);
}

template <typename F>
void Register(const std::string& name, F&& f) {
  benchmark::RegisterBenchmark(name, std::forward<F>(f))
      ->UseRealTime()
      ->Unit(benchmark::kNanosecond);
}

/// The quiet-machine gate's fixed calibration loop: a fixed number of rounds of the busy body on
/// one thread, not calibrated per process, so a change in the core's speed between the gate's
/// checks moves its time. Its median before and after a run must agree within 3 percent.
void Calibration(benchmark::State& state) {
  std::uint64_t sink = 0;
  for (auto _ : state) {
    sink ^= BusyBody::RunRounds(sink, 8'000'000);
  }
  benchmark::DoNotOptimize(sink);
}

std::string GrainName(std::size_t grain) {
  return grain == 0 ? std::string("auto") : std::to_string(grain);
}

/// W1's spawns, W2, W4's loop and W5's external wake, which every peer can express.
void RegisterFlatCases(Peer peer, int threads) {
  for (const std::size_t k : {std::size_t{1}, std::size_t{64}, std::size_t{4096}}) {
    Register(Name("W1_spawn_join", PeerName(peer), threads, "k:" + std::to_string(k)),
             [=](benchmark::State& s) { W1SpawnJoin(s, peer, threads, k); });
  }
  for (const double ns : {5.0, 25.0, 100.0}) {
    for (const std::size_t grain :
         {std::size_t{1}, std::size_t{16}, std::size_t{256}, std::size_t{4096}, std::size_t{0}}) {
      Register(
          Name("W2_parallel_for", PeerName(peer), threads,
               "body_ns:" + std::to_string(static_cast<int>(ns)) + "/grain:" + GrainName(grain)),
          [=](benchmark::State& s) { Loop(s, peer, threads, kLoopItems, grain, nullptr, ns); });
    }
  }
  for (const std::size_t grain : {std::size_t{1}, std::size_t{0}}) {
    Register(Name("W4_uneven_loop", PeerName(peer), threads, "grain:" + GrainName(grain)),
             [=](benchmark::State& s) {
               static const std::vector<float> costs = HeavyTailedCosts(kUnevenItems, 4);
               Loop(s, peer, threads, kUnevenItems, grain, &costs, 0);
             });
  }
  // With one participating thread, enkiTS and Filament have no thread that is not the submitter.
  if (threads >= 2) {
    // The submitter must not run tasks, so Donner's case uses its non-worker form.
    const Peer submitter = peer == Peer::Donner ? Peer::DonnerNonWorker : peer;
    Register(Name("W5_external_wake", PeerName(submitter), threads, "samples:10000"),
             [=](benchmark::State& s) { W5External(s, submitter, threads, 10'000); });
  }
}

/// W1's joins, W3, W4's task set and W5's local push, which need fork-join.
void RegisterForkCases(Peer peer, int threads) {
  Register(Name("W1_join_unstolen", PeerName(peer), threads, ""),
           [=](benchmark::State& s) { W1Join(s, peer, threads, false); });
  if (threads >= 2) {
    Register(Name("W1_join_stolen", PeerName(peer), threads, ""),
             [=](benchmark::State& s) { W1Join(s, peer, threads, true); });
    Register(Name("W5_local_push_wake", PeerName(peer), threads, "samples:10000"),
             [=](benchmark::State& s) { W5LocalPush(s, peer, threads, 10'000); });
  }
  for (const int cutoff : {0, 12}) {
    Register(Name("W3_fib", PeerName(peer), threads, "cutoff:" + std::to_string(cutoff)),
             [=](benchmark::State& s) { W3Fib(s, peer, threads, cutoff); });
  }
  for (const bool balanced : {true, false}) {
    Register(Name("W3_tree", PeerName(peer), threads, balanced ? "balanced" : "unbalanced"),
             [=](benchmark::State& s) { W3Walk(s, peer, threads, balanced); });
  }
  Register(Name("W4_uneven_task_set", PeerName(peer), threads, ""),
           [=](benchmark::State& s) { W4TaskSet(s, peer, threads); });
}

/// W3's coroutine forms: libfork's, and Donner's hybrid outside the comparison.
void RegisterCoroutineCases(int threads) {
  for (const int cutoff : {0, 12}) {
    Register(Name("W3_fib_coroutine", "libfork", threads, "cutoff:" + std::to_string(cutoff)),
             [=](benchmark::State& s) { W3FibLibfork(s, threads, cutoff); });
    // Outside the acceptance comparison: Donner has no pure coroutine fork.
    Register(Name("W3_fib_hybrid_not_compared", "donner_non_worker", threads,
                  "cutoff:" + std::to_string(cutoff)),
             [=](benchmark::State& s) { W3FibHybrid(s, threads, cutoff); });
  }
  for (const bool balanced : {true, false}) {
    Register(Name("W3_tree_coroutine", "libfork", threads, balanced ? "balanced" : "unbalanced"),
             [=](benchmark::State& s) { W3WalkLibfork(s, threads, balanced); });
  }
}

constexpr std::uint32_t kStyleElements[] = {200, 622, 1000, 4425, 5137};
constexpr double kStyleBodyNs[] = {1000, 5000};

std::string StyleParameters(std::uint32_t elements, double ns) {
  return "elements:" + std::to_string(elements) +
         "/body_ns:" + std::to_string(static_cast<int>(ns));
}

void RegisterStyleCases(Peer peer, int threads) {
  for (const std::uint32_t elements : kStyleElements) {
    for (const double ns : kStyleBodyNs) {
      Register(Name("W8_style", PeerName(peer), threads, StyleParameters(elements, ns)),
               [=](benchmark::State& s) { W8Style(s, peer, threads, elements, ns); });
    }
  }
}

/// The serial references and W6's single-thread overhead cases.
void RegisterSingleThreadCases() {
  Register("W0_calibration/serial/threads:1", Calibration);
  for (const std::uint32_t elements : kStyleElements) {
    for (const double ns : kStyleBodyNs) {
      Register("W8_style/serial/threads:1/" + StyleParameters(elements, ns),
               [=](benchmark::State& s) { W8Serial(s, elements, ns); });
    }
  }
#if DONNER_THREADING_ENABLED
  constexpr Overhead kModes[] = {Overhead::Serial, Overhead::ZeroWorkers, Overhead::OneWorker};
#else
  constexpr Overhead kModes[] = {Overhead::Serial, Overhead::CompiledOut};
#endif
  for (const Overhead mode : kModes) {
    Register(std::string("W6_loop/") + OverheadName(mode) + "/body_ns:25/grain:256",
             [=](benchmark::State& s) { W6Loop(s, mode); });
    for (const int cutoff : {0, 12}) {
      Register(std::string("W6_fib/") + OverheadName(mode) + "/cutoff:" + std::to_string(cutoff),
               [=](benchmark::State& s) { W6Fib(s, mode, cutoff); });
    }
  }
}

/// Filament's JobSystem runs at most 32 threads, pool and adopted threads together.
constexpr int kFilamentMaxThreads = 32;

bool Registers(Peer peer, int threads) {
  return peer != Peer::Filament || threads <= kFilamentMaxThreads;
}

void RegisterAll() {
  RegisterSingleThreadCases();
  if constexpr (DONNER_THREADING_ENABLED) {
    for (const int threads : ThreadCounts()) {
      for (const Peer peer :
           {Peer::Donner, Peer::Taskflow, Peer::Enki, Peer::Filament, Peer::ThreadPool}) {
        if (!Registers(peer, threads)) {
          continue;
        }
        RegisterFlatCases(peer, threads);
      }
      for (const Peer peer : kForkPeers) {
        if (!Registers(peer, threads)) {
          continue;
        }
        RegisterForkCases(peer, threads);
      }
      RegisterCoroutineCases(threads);
      for (const Peer peer :
           {Peer::Donner, Peer::DonnerNonWorker, Peer::Taskflow, Peer::Enki, Peer::Filament}) {
        if (!Registers(peer, threads)) {
          continue;
        }
        RegisterStyleCases(peer, threads);
      }
    }
  }
}

}  // namespace
}  // namespace donner::benchmarks

int main(int argc, char** argv) {
  donner::benchmarks::BusyBody::Calibrate();
  // On stderr, so that the case listing on stdout holds only case names.
  std::fprintf(stderr, "busy_rounds_per_ns=%.4f\n",
               donner::benchmarks::BusyBody::RoundsPerNanosecond());
  donner::benchmarks::RegisterAll();
  benchmark::Initialize(&argc, argv);
  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  return 0;
}
