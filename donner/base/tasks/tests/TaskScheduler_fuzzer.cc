/// @file
/// Decodes a random fork-join program (scopes, joins, loops, coroutine awaits and stops), runs it
/// with zero workers, in seeded mode twice and with real workers, and checks every run against
/// sequential evaluation.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <vector>

#include "donner/base/tasks/AsyncTaskScope.h"
#include "donner/base/tasks/ParallelFor.h"
#include "donner/base/tasks/Task.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tasks/TaskScope.h"

namespace donner::tasks {
namespace {

/// Bounds that keep one input fast under the sanitizers.
constexpr std::size_t kMaxNodes = 96;
constexpr int kMaxDepth = 6;
constexpr std::size_t kMaxChildren = 5;
constexpr std::size_t kMaxLoopItems = 512;
constexpr std::size_t kMaxLoopSlots = 4 * kMaxLoopItems;

/// Turns a hang into a named abort; never binds on a passing run.
constexpr auto kHangGuard = std::chrono::seconds(120);

enum class Kind : std::uint8_t {
  Leaf,   //!< Writes its own slot.
  Scope,  //!< A `TaskScope` that spawns its children and waits.
  Join,   //!< `Join` of its two children.
  Loop,   //!< `ParallelFor` over its own loop slots.
  Async,  //!< A coroutine: an `AsyncTaskScope` that spawns or awaits its children, then joins.
};

struct Node {
  Kind kind = Kind::Leaf;
  std::vector<std::size_t> children;
  /// Scope and Async: the stop is requested before spawning the child at this index, or after the
  /// last child when it equals the child count. Negative: no stop.
  int stopBefore = -1;
  std::size_t loopBegin = 0;  //!< Loop: the first loop slot.
  std::size_t loopCount = 0;  //!< Loop: the number of loop slots.
  std::size_t loopGrain = 1;  //!< Loop: the requested grain.
};

/// Reads the input front to back; zero once it is exhausted, so every input decodes.
class ByteReader {
public:
  ByteReader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  std::uint8_t next() { return offset_ < size_ ? data_[offset_++] : 0; }

private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t offset_ = 0;
};

struct Program {
  std::vector<Node> nodes;
  std::size_t root = 0;
  std::size_t loopSlots = 0;
  std::size_t workers = 1;
  std::uint64_t seed = 0;
};

class Decoder {
public:
  Decoder(ByteReader& reader, Program& program) : reader_(reader), program_(program) {}

  std::size_t decodeAsync(int depth) {
    const std::size_t id = add(Kind::Async);
    decodeStop(id, reader_.next() % kMaxChildren + 1, depth, /*async=*/true);
    return id;
  }

  std::size_t decodePlain(int depth) {
    const std::uint8_t byte = reader_.next();
    const bool exhausted = depth >= kMaxDepth || program_.nodes.size() + 2 >= kMaxNodes;
    const Kind kind = exhausted ? Kind::Leaf : static_cast<Kind>(byte % 4);
    const std::size_t id = add(kind);
    switch (kind) {
      case Kind::Leaf: break;
      case Kind::Scope: decodeStop(id, (byte >> 2) % kMaxChildren + 1, depth, false); break;
      case Kind::Join: {
        const std::size_t a = decodePlain(depth + 1);
        const std::size_t b = decodePlain(depth + 1);
        program_.nodes[id].children = {a, b};
        break;
      }
      case Kind::Loop: {
        const std::size_t count =
            std::min<std::size_t>(reader_.next() * 2u, kMaxLoopSlots - program_.loopSlots);
        Node& node = program_.nodes[id];
        node.loopBegin = program_.loopSlots;
        node.loopCount = std::min(count, kMaxLoopItems);
        node.loopGrain = std::size_t{1} << (reader_.next() % 10);
        program_.loopSlots += node.loopCount;
        break;
      }
      case Kind::Async: std::abort();
    }
    return id;
  }

private:
  std::size_t add(Kind kind) {
    program_.nodes.push_back(Node{.kind = kind});
    return program_.nodes.size() - 1;
  }

  void decodeStop(std::size_t id, std::size_t childCount, int depth, bool async) {
    const std::uint8_t stop = reader_.next();
    std::vector<std::size_t> children;
    for (std::size_t i = 0; i < childCount && program_.nodes.size() + 2 < kMaxNodes; ++i) {
      const bool awaited = async && depth + 1 < kMaxDepth && (reader_.next() & 1) != 0;
      children.push_back(awaited ? decodeAsync(depth + 1) : decodePlain(depth + 1));
    }
    Node& node = program_.nodes[id];
    node.children = std::move(children);
    if ((stop & 0x80) != 0) {
      node.stopBefore = static_cast<int>((stop & 0x7f) % (node.children.size() + 1));
    }
  }

  ByteReader& reader_;
  Program& program_;
};

std::uint32_t Mix(std::uint64_t a, std::uint64_t b) {
  std::uint64_t x = a * 0x9e3779b97f4a7c15u + b + 0x632be59bd9b4e019u;
  x ^= x >> 31;
  x *= 0xbf58476d1ce4e5b9u;
  x ^= x >> 29;
  // Never zero, so an unwritten slot is distinguishable from a written one.
  return static_cast<std::uint32_t>(x) | 1u;
}

/// How a spawned node entered its scope's queue, recorded by the spawner.
enum class Spawned : std::uint8_t {
  Inline,            //!< The scheduler declined the spawn and it ran on the spawner.
  QueuedBeforeStop,  //!< Queued before its scope requested a stop.
  QueuedAfterStop,   //!< Queued after its scope requested a stop.
};

/// One run's outputs: a plain value per slot, which only the scope joins publish, and an atomic
/// run count per slot, which catches a task that ran twice.
struct Outputs {
  explicit Outputs(const Program& program)
      : values(program.nodes.size(), 0),
        runs(program.nodes.size()),
        spawned(program.nodes.size(), Spawned::Inline),
        loopValues(program.loopSlots, 0),
        loopRuns(program.loopSlots) {}

  std::vector<std::uint32_t> values;
  std::vector<std::atomic<std::uint32_t>> runs;
  /// Written only by each spawned node's spawner, before its scope's join.
  std::vector<Spawned> spawned;
  std::vector<std::uint32_t> loopValues;
  std::vector<std::atomic<std::uint32_t>> loopRuns;
  /// In seeded mode, where one thread runs everything: each node, and each loop subrange as
  /// \ref kSubrangeMark plus its first slot, in the order it started.
  std::vector<std::uint64_t>* order = nullptr;
};

constexpr std::uint64_t kSubrangeMark = std::uint64_t{1} << 32;

class Runner {
public:
  Runner(TaskScheduler& scheduler, const Program& program, Outputs& outputs)
      : scheduler_(scheduler), program_(program), outputs_(outputs) {}

  void runPlain(std::size_t id) {
    const Node& node = program_.nodes[id];
    enter(id);
    switch (node.kind) {
      case Kind::Leaf: break;
      case Kind::Scope: {
        TaskScope scope(scheduler_);
        for (std::size_t i = 0; i < node.children.size(); ++i) {
          if (node.stopBefore == static_cast<int>(i)) {
            scope.requestStop();
          }
          spawnChild(scope, node.children[i]);
        }
        if (node.stopBefore == static_cast<int>(node.children.size())) {
          scope.requestStop();
        }
        scope.wait();
        break;
      }
      case Kind::Join:
        Join(
            scheduler_, [this, &node] { runPlain(node.children[0]); },
            [this, &node] { runPlain(node.children[1]); });
        break;
      case Kind::Loop:
        ParallelFor(scheduler_, 0, node.loopCount, node.loopGrain,
                    [this, &node, id](std::size_t first, std::size_t last) {
                      if (outputs_.order != nullptr) {
                        outputs_.order->push_back(kSubrangeMark + node.loopBegin + first);
                      }
                      for (std::size_t i = first; i < last; ++i) {
                        outputs_.loopValues[node.loopBegin + i] = Mix(id, i);
                        outputs_.loopRuns[node.loopBegin + i].fetch_add(1,
                                                                        std::memory_order_relaxed);
                      }
                    });
        break;
      case Kind::Async: std::abort();
    }
  }

  Task<void> runAsync(TaskScheduler& scheduler, std::size_t id) {
    const Node& node = program_.nodes[id];
    enter(id);
    AsyncTaskScope scope(scheduler);
    for (std::size_t i = 0; i < node.children.size(); ++i) {
      if (node.stopBefore == static_cast<int>(i)) {
        scope.requestStop();
      }
      const std::size_t child = node.children[i];
      if (program_.nodes[child].kind == Kind::Async) {
        co_await runAsync(scheduler, child);
      } else {
        spawnChild(scope, child);
      }
    }
    if (node.stopBefore == static_cast<int>(node.children.size())) {
      scope.requestStop();
    }
    co_await scope.join();
  }

private:
  void enter(std::size_t id) {
    outputs_.values[id] = Mix(id, program_.seed);
    outputs_.runs[id].fetch_add(1, std::memory_order_relaxed);
    if (outputs_.order != nullptr) {
      outputs_.order->push_back(id);
    }
  }

  /// Spawns \p child into \p scope, recording whether it was queued, or runs it inline.
  template <typename Scope>
  void spawnChild(Scope& scope, std::size_t child) {
    // Recorded before the spawn: once queued, the child may run and finish at once.
    outputs_.spawned[child] =
        scope.stopRequested() ? Spawned::QueuedAfterStop : Spawned::QueuedBeforeStop;
    if (!scope.trySpawn([this, child] { runPlain(child); })) {
      outputs_.spawned[child] = Spawned::Inline;
      runPlain(child);
    }
  }

  TaskScheduler& scheduler_;
  const Program& program_;
  Outputs& outputs_;
};

/// The host's root coroutine; it signals when the awaited task has finished.
class Root {
public:
  struct Done {
    void set() {
      std::lock_guard lock(mutex);
      done = true;
      cv.notify_all();
    }

    void wait() {
      std::unique_lock lock(mutex);
      if (!cv.wait_for(lock, kHangGuard, [this] { return done; })) {
        std::abort();
      }
    }

    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
  };

  struct promise_type {
    Root get_return_object() {
      return Root(std::coroutine_handle<promise_type>::from_promise(*this));
    }

    std::suspend_always initial_suspend() const noexcept { return {}; }

    struct FinalAwaiter {
      bool await_ready() const noexcept { return false; }
      void await_suspend(std::coroutine_handle<promise_type> handle) const noexcept {
        handle.promise().done->set();
      }
      void await_resume() const noexcept {}
    };

    FinalAwaiter final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    [[noreturn]] void unhandled_exception() const noexcept { std::abort(); }
    Done* done = nullptr;
  };

  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;
  ~Root() { handle_.destroy(); }

  /// Runs the coroutine until it finishes, on whichever threads resume it.
  void runToCompletion() {
    Done done;
    handle_.promise().done = &done;
    handle_.resume();
    done.wait();
  }

private:
  explicit Root(std::coroutine_handle<promise_type> handle) : handle_(handle) {}
  std::coroutine_handle<promise_type> handle_;
};

Root AwaitRoot(Task<void> task) {
  co_await task;
}

void Run(TaskScheduler& scheduler, const Program& program, Outputs& outputs) {
  Runner runner(scheduler, program, outputs);
  if (program.nodes[program.root].kind == Kind::Async) {
    Root root = AwaitRoot(runner.runAsync(scheduler, program.root));
    root.runToCompletion();
  } else {
    runner.runPlain(program.root);
  }
}

enum class Expect : std::uint8_t { MustRun, MayRun, MustNotRun };

/// How the scheduler under test runs a program.
enum class Mode : std::uint8_t {
  Inline,   //!< Zero workers: every spawn runs inline, so the run is sequential evaluation.
  Seeded,   //!< The constructing thread runs a scope's queued tasks only in that scope's join.
  Workers,  //!< Real workers may take a queued task as soon as it is queued.
};

/// Prints what failed and stops the fuzzer.
[[noreturn]] void Fail(const char* what, std::size_t id, unsigned observed, int expected) {
  std::fprintf(stderr, "task scheduler fuzzer: %s at node %zu: observed %u, expected %d\n", what,
               id, observed, expected);
  std::abort();
}

/// Aborts unless node \p id's own run count and value match \p expect. @return Whether it ran.
bool CheckNode(const Program& program, const Outputs& outputs, std::size_t id, Expect expect) {
  const std::uint32_t runs = outputs.runs[id].load(std::memory_order_relaxed);
  const bool ran = runs == 1;
  const bool allowed = expect == Expect::MayRun || ran == (expect == Expect::MustRun);
  if (runs > 1 || !allowed) {
    Fail("run count", id, runs, static_cast<int>(expect));
  }
  if (outputs.values[id] != (ran ? Mix(id, program.seed) : 0u)) {
    Fail("value", id, outputs.values[id], ran ? 1 : 0);
  }
  return ran;
}

/// Aborts unless every loop slot of node \p id was written once if the node ran, else never.
void CheckLoopSlots(const Node& node, const Outputs& outputs, std::size_t id, bool ran) {
  for (std::size_t i = 0; i < node.loopCount; ++i) {
    const std::size_t slot = node.loopBegin + i;
    const std::uint32_t runs = outputs.loopRuns[slot].load(std::memory_order_relaxed);
    if (runs != (ran ? 1u : 0u) || outputs.loopValues[slot] != (ran ? Mix(id, i) : 0u)) {
      Fail("loop slot", id, runs, static_cast<int>(i));
    }
  }
}

/// What a child of \p parent must have done. Nothing below a skipped node runs; an awaited
/// coroutine and an inline spawn always run; a queued child of a scope that requested a stop is
/// skipped in seeded mode, where it could run only in that scope's join, and with workers when it
/// was queued after the stop, and may be skipped with workers when it was queued before.
Expect ChildExpect(const Program& program, const Outputs& outputs, const Node& parent,
                   std::size_t child, bool parentRan, Mode mode) {
  if (!parentRan) {
    return Expect::MustNotRun;
  }
  const Spawned spawned = outputs.spawned[child];
  if (program.nodes[child].kind == Kind::Async || spawned == Spawned::Inline ||
      parent.stopBefore < 0) {
    return Expect::MustRun;
  }
  if (mode == Mode::Inline) {
    Fail("queued spawn", child, static_cast<unsigned>(spawned), 0);
  }
  if (mode == Mode::Seeded || spawned == Spawned::QueuedAfterStop) {
    return Expect::MustNotRun;
  }
  return Expect::MayRun;
}

/// Checks the outputs of one run against sequential evaluation.
void Check(const Program& program, const Outputs& outputs, Mode mode) {
  std::vector<std::pair<std::size_t, Expect>> pending{{program.root, Expect::MustRun}};
  while (!pending.empty()) {
    const auto [id, expect] = pending.back();
    pending.pop_back();
    const Node& node = program.nodes[id];
    const bool ran = CheckNode(program, outputs, id, expect);
    CheckLoopSlots(node, outputs, id, ran);
    for (std::size_t child : node.children) {
      pending.emplace_back(child, ChildExpect(program, outputs, node, child, ran, mode));
    }
  }
}

/// Small bounds for the seeded and worker runs, decoded from the configuration byte, so that
/// spawns also take the inline fallback: a deque of \ref deque entries, and record pools of the
/// same size or, so that a full deque is reachable too, four times larger.
struct Bounds {
  std::size_t deque = 0;  //!< Zero keeps the default bounds.
  std::size_t records = 0;
};

TaskSchedulerOptions RunOptions(std::size_t workers, std::optional<std::uint64_t> seed,
                                Bounds bounds) {
  TaskSchedulerOptions options{.workerCount = workers, .seed = seed};
  if (bounds.deque != 0) {
    options.dequeCapacity = bounds.deque;
    options.maxTasksPerCreator = bounds.records;
    options.maxExternalTasks = bounds.records;
  }
  return options;
}

}  // namespace
}  // namespace donner::tasks

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  using namespace donner::tasks;  // NOLINT(google-build-using-namespace): fuzzer entry point.

  ByteReader reader(data, size);
  Program program;
  const std::uint8_t config = reader.next();
  program.workers = config % 4 + 1;
  Bounds bounds;
  if ((config & 0x10) != 0) {
    bounds.deque = std::size_t{2} << ((config >> 2) & 3);
    bounds.records = (config & 0x20) != 0 ? 4 * bounds.deque : bounds.deque;
  }
  program.seed = reader.next();
  Decoder decoder(reader, program);
  program.root = (config & 0x80) != 0 ? decoder.decodeAsync(0) : decoder.decodePlain(0);

  {
    TaskScheduler scheduler(TaskSchedulerOptions{.workerCount = 0});
    Outputs outputs(program);
    Run(scheduler, program, outputs);
    Check(program, outputs, Mode::Inline);
  }

  // The same seed reproduces the same schedule, so both runs start the same nodes and loop
  // subranges in the same order.
  std::vector<std::uint64_t> seededOrder[2];
  for (std::vector<std::uint64_t>& order : seededOrder) {
    TaskScheduler scheduler(RunOptions(0, program.seed, bounds));
    Outputs outputs(program);
    outputs.order = &order;
    Run(scheduler, program, outputs);
    Check(program, outputs, Mode::Seeded);
  }
  if (seededOrder[0] != seededOrder[1]) {
    Fail("seeded order", 0, static_cast<unsigned>(seededOrder[0].size()),
         static_cast<int>(seededOrder[1].size()));
  }

  {
    TaskScheduler scheduler(RunOptions(program.workers, std::nullopt, bounds));
    Outputs outputs(program);
    Run(scheduler, program, outputs);
    Check(program, outputs, Mode::Workers);
  }
  return 0;
}
