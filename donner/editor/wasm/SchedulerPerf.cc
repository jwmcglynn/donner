/// @file
/// Informational scheduler workloads in the threaded editor Wasm configuration.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "donner/base/tasks/ParallelFor.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tasks/TaskScope.h"
#include "donner/base/tests/StallGuard.h"
#include "donner/benchmarks/tasks/PeerWorkloads.h"
#include "donner/editor/wasm/EditorTaskScheduler.h"

namespace {

using Clock = std::chrono::steady_clock;
using donner::benchmarks::BusyBody;
using donner::benchmarks::Tree;
using donner::tasks::TaskScheduler;
using donner::tasks::TaskScope;

constexpr int kTimedRepetitions = 15;
constexpr int kJoinsPerSample = 256;
constexpr int kWakeWarmupSamples = 100;
constexpr int kWakeSamples = 10'000;
constexpr auto kWakeIdleGap = std::chrono::milliseconds(10);
constexpr std::size_t kLoopItems = 1'000'000;
constexpr std::uint32_t kStyleSpawnThreshold = 64;

bool gFailed = false;
int gCases = 0;

enum class Phase {
  Core,
  W5External,
  W5Local,
};

std::optional<Phase> ParsePhase(int argc, char** argv) {
  if (argc != 2) {
    return std::nullopt;
  }
  const std::string_view argument(argv[1]);
  if (argument == "--phase=core") {
    return Phase::Core;
  }
  if (argument == "--phase=w5_external") {
    return Phase::W5External;
  }
  if (argument == "--phase=w5_local") {
    return Phase::W5Local;
  }
  return std::nullopt;
}

const char* PhaseName(Phase phase) {
  switch (phase) {
    case Phase::Core: return "core";
    case Phase::W5External: return "w5_external";
    case Phase::W5Local: return "w5_local";
  }
  return "invalid";
}

int ExpectedCases(Phase phase) {
  return phase == Phase::Core ? 50 : 1;
}

void Fail(const char* message) {
  std::fprintf(stderr, "DONNER_SCHEDULER_PERF_ERROR %s\n", message);
  std::fflush(stderr);
  gFailed = true;
}

void Progress(const char* workload, const char* name, const char* phase, int completed, int total) {
  std::printf("DONNER_SCHEDULER_PERF_PROGRESS workload=%s case=%s phase=%s completed=%d total=%d\n",
              workload, name, phase, completed, total);
  std::fflush(stdout);
}

bool WaitForStolenBranch(const std::atomic<bool>& started) {
  const donner::tests::HangGuard guard;
  while (guard.active() && !started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  return started.load(std::memory_order_acquire);
}

template <typename Work>
std::vector<double> Measure(TaskScheduler& scheduler, bool adopt, Work&& work) {
  std::vector<double> samples;
  samples.reserve(kTimedRepetitions);
  for (int repetition = 0; repetition < kTimedRepetitions; ++repetition) {
    if (adopt) {
      auto adopted = scheduler.adopt();
      if (!adopted) {
        Fail("the application pthread could not adopt the scheduler");
        return {};
      }
      const Clock::time_point start = Clock::now();
      work();
      if (gFailed) {
        return {};
      }
      samples.push_back(std::chrono::duration<double, std::nano>(Clock::now() - start).count());
    } else {
      const Clock::time_point start = Clock::now();
      work();
      if (gFailed) {
        return {};
      }
      samples.push_back(std::chrono::duration<double, std::nano>(Clock::now() - start).count());
    }
  }
  return samples;
}

double Percentile(std::vector<double> samples, double percentile) {
  std::ranges::sort(samples);
  return samples[static_cast<std::size_t>(percentile * (samples.size() - 1))];
}

void PrintMeasurement(const char* workload, const std::string& name, const char* mode,
                      const char* metric, const char* unit, const std::vector<double>& samples,
                      double scale = 1.0, std::size_t heldWorkers = 0) {
  if (samples.empty()) {
    return;
  }
  const auto [minimum, maximum] = std::ranges::minmax_element(samples);
  const double median = Percentile(samples, 0.5) / scale;
  const std::string isolation =
      heldWorkers == 0 ? "" : ",\"held_workers\":" + std::to_string(heldWorkers);
  std::printf(
      "DONNER_SCHEDULER_PERF {\"type\":\"measurement\",\"schema\":1,"
      "\"workload\":\"%s\",\"case\":\"%s\",\"mode\":\"%s\","
      "\"metric\":\"%s\",\"unit\":\"%s\",\"value\":%.17g,"
      "\"minimum\":%.17g,\"maximum\":%.17g,\"repetitions\":%zu%s}\n",
      workload, name.c_str(), mode, metric, unit, median, *minimum / scale, *maximum / scale,
      samples.size(), isolation.c_str());
  std::fflush(stdout);
  ++gCases;
}

// The adopted caller can take its own second branch back only if no worker steals it.
// Hold every worker outside the timed interval so the timed Join still has two empty closures.
bool HoldWorkers(TaskScope& holders, std::size_t count, std::atomic<std::size_t>& ready,
                 std::atomic<bool>& release) {
  for (std::size_t i = 0; i < count; ++i) {
    // Inline fallback would block the caller before it can release the workers.
    if (!holders.trySpawn([&] {
          ready.fetch_add(1, std::memory_order_release);
          release.wait(false, std::memory_order_acquire);
        })) {
      return false;
    }
  }
  const donner::tests::HangGuard guard;
  while (guard.active() && ready.load(std::memory_order_acquire) != count) {
    std::this_thread::yield();
  }
  return ready.load(std::memory_order_acquire) == count;
}

bool MeasureLocalJoins(TaskScheduler& scheduler) {
  auto adopted = scheduler.adopt();
  if (!adopted) {
    Fail("W1 local Join could not adopt the scheduler");
    return false;
  }
  std::atomic<std::size_t> ready{0};
  std::atomic<bool> release{false};
  TaskScope holders(scheduler);
  const bool isolated = HoldWorkers(holders, scheduler.workerCount(), ready, release);
  std::vector<double> samples;
  if (isolated) {
    std::thread::id second;
    donner::tasks::Join(scheduler, [] {}, [&] { second = std::this_thread::get_id(); });
    if (second != std::this_thread::get_id()) {
      Fail("W1 local Join ran on another thread");
    } else {
      // Adoption must surround the holder scope. Do not adopt again inside Measure.
      samples = Measure(scheduler, /*adopt=*/false, [&] {
        for (int i = 0; i < kJoinsPerSample; ++i) {
          donner::tasks::Join(scheduler, [] {}, [] {});
        }
      });
    }
  }
  release.store(true, std::memory_order_release);
  release.notify_all();
  holders.wait();
  if (!isolated) {
    Fail("W1 local Join could not reserve all scheduler workers");
    return false;
  }
  PrintMeasurement("W1", "join_unstolen", "adopted", "time_per_join", "ns_per_join", samples,
                   kJoinsPerSample, ready.load(std::memory_order_acquire));
  return !gFailed;
}

void MeasureStolenJoin(TaskScheduler& scheduler) {
  std::atomic<bool> started{false};
  bool stolenBranchStarted = false;
  donner::tasks::Join(
      scheduler, [&] { stolenBranchStarted = WaitForStolenBranch(started); },
      [&] { started.store(true, std::memory_order_release); });
  if (!stolenBranchStarted) {
    Fail("W1 forced-stolen Join did not run its second branch before the hang guard");
  }
}

bool RunW1(TaskScheduler& scheduler) {
  // Individual scheduling operations can be faster than one browser clock tick. Repeat complete
  // spawn-and-wait groups, keeping the requested concurrency within each group unchanged.
  constexpr std::size_t kTasksPerSample = 4096;
  for (const std::size_t tasks : {std::size_t{1}, std::size_t{64}, kTasksPerSample}) {
    const std::vector<double> samples = Measure(scheduler, /*adopt=*/true, [&] {
      for (std::size_t group = 0; group < kTasksPerSample / tasks; ++group) {
        TaskScope scope(scheduler);
        for (std::size_t i = 0; i < tasks; ++i) {
          scope.spawn([] {});
        }
        scope.wait();
      }
    });
    std::atomic<std::size_t> ran{0};
    {
      auto adopted = scheduler.adopt();
      if (!adopted) {
        Fail("W1 validation could not adopt the scheduler");
        return false;
      }
      TaskScope scope(scheduler);
      for (std::size_t i = 0; i < tasks; ++i) {
        scope.spawn([&] { ran.fetch_add(1, std::memory_order_relaxed); });
      }
      scope.wait();
    }
    if (ran.load(std::memory_order_relaxed) != tasks) {
      Fail("W1 did not run every spawned task exactly once");
      return false;
    }
    PrintMeasurement("W1", "spawn_join_k_" + std::to_string(tasks), "adopted", "time_per_task",
                     "ns_per_task", samples, static_cast<double>(kTasksPerSample));
  }
  if (!MeasureLocalJoins(scheduler)) {
    return false;
  }
  const std::vector<double> samples = Measure(scheduler, /*adopt=*/true, [&] {
    for (int i = 0; i < kJoinsPerSample && !gFailed; ++i) {
      MeasureStolenJoin(scheduler);
    }
  });
  PrintMeasurement("W1", "join_stolen", "adopted", "time_per_join", "ns_per_join", samples,
                   kJoinsPerSample);
  return !gFailed;
}

bool RunW2(TaskScheduler& scheduler) {
  for (const int bodyNs : {5, 25, 100}) {
    for (const std::size_t requestedGrain :
         {std::size_t{0}, std::size_t{1}, std::size_t{16}, std::size_t{256}, std::size_t{4096}}) {
      const std::size_t grain = requestedGrain == 0 ? 1 : requestedGrain;
      std::vector<std::uint64_t> output(kLoopItems);
      const auto body = [&](std::size_t first, std::size_t last) {
        for (std::size_t item = first; item < last; ++item) {
          output[item] = BusyBody::Run(item, bodyNs);
        }
      };
      const std::vector<double> samples = Measure(scheduler, /*adopt=*/true, [&] {
        donner::tasks::ParallelFor(scheduler, 0, kLoopItems, grain, body);
      });
      std::vector<std::uint64_t> expected(kLoopItems);
      for (std::size_t item = 0; item < kLoopItems; ++item) {
        expected[item] = BusyBody::Run(item, bodyNs);
      }
      if (output != expected) {
        Fail("W2 output differs from the serial computation");
        return false;
      }
      const std::string grainName = requestedGrain == 0 ? "auto" : std::to_string(requestedGrain);
      std::vector<double> throughput = samples;
      for (double& nanoseconds : throughput) {
        nanoseconds = static_cast<double>(kLoopItems) * 1e9 / nanoseconds;
      }
      PrintMeasurement("W2", "body_" + std::to_string(bodyNs) + "_grain_" + grainName, "adopted",
                       "throughput", "items_per_second", throughput);
    }
  }
  return !gFailed;
}

double ExternalWakeSample(TaskScheduler& scheduler) {
  std::this_thread::sleep_for(kWakeIdleGap);
  Clock::time_point started;
  bool ranOnWorker = false;
  const Clock::time_point submitted = Clock::now();
  {
    TaskScope scope(scheduler);
    scope.spawn([&] {
      started = Clock::now();
      ranOnWorker = TaskScheduler::IsCurrentThreadWorker();
    });
    scope.wait();
  }
  if (!ranOnWorker) {
    Fail("W5 external submission did not wake a scheduler worker");
  }
  return std::chrono::duration<double, std::nano>(started - submitted).count();
}

double LocalWakeSample(TaskScheduler& scheduler) {
  std::this_thread::sleep_for(kWakeIdleGap);
  Clock::time_point pushed;
  Clock::time_point startedAt;
  std::atomic<bool> started{false};
  std::atomic<bool> ranOnWorker{false};
  std::atomic<bool> stolenBeforeRelease{false};
  {
    TaskScope outer(scheduler);
    outer.spawn([&] {
      ranOnWorker.store(TaskScheduler::IsCurrentThreadWorker(), std::memory_order_relaxed);
      pushed = Clock::now();
      donner::tasks::Join(
          scheduler, [&] { stolenBeforeRelease.store(WaitForStolenBranch(started)); },
          [&] {
            startedAt = Clock::now();
            started.store(true, std::memory_order_release);
          });
    });
    outer.wait();
  }
  if (!ranOnWorker.load(std::memory_order_relaxed)) {
    Fail("W5 local push did not originate on a scheduler worker");
  }
  if (!stolenBeforeRelease.load(std::memory_order_relaxed)) {
    Fail("W5 local push was not stolen before the hang guard");
  }
  return std::chrono::duration<double, std::nano>(startedAt - pushed).count();
}

template <typename Sample>
void RunWakeCase(TaskScheduler& scheduler, const char* name, Sample sample) {
  Progress("W5", name, "warmup", 0, kWakeWarmupSamples);
  for (int i = 0; i < kWakeWarmupSamples; ++i) {
    (void)sample(scheduler);
    if (gFailed) {
      return;
    }
  }
  Progress("W5", name, "warmup", kWakeWarmupSamples, kWakeWarmupSamples);
  std::vector<double> latencies;
  latencies.reserve(kWakeSamples);
  Progress("W5", name, "measure", 0, kWakeSamples);
  for (int i = 0; i < kWakeSamples; ++i) {
    latencies.push_back(sample(scheduler));
    if (gFailed) {
      return;
    }
    if ((i + 1) % 1000 == 0) {
      Progress("W5", name, "measure", i + 1, kWakeSamples);
    }
  }
  const double p50 = Percentile(latencies, 0.50);
  const double p99 = Percentile(latencies, 0.99);
  const double maximum = *std::ranges::max_element(latencies);
  std::printf(
      "DONNER_SCHEDULER_PERF {\"type\":\"measurement\",\"schema\":1,"
      "\"workload\":\"W5\",\"case\":\"%s\",\"mode\":\"editor\","
      "\"metric\":\"wake_latency\",\"unit\":\"ns\",\"value\":%.17g,"
      "\"p99\":%.17g,\"maximum\":%.17g,\"samples\":%zu,"
      "\"idle_cpu_percent_of_core\":null}\n",
      name, p50, p99, maximum, latencies.size());
  std::fflush(stdout);
  ++gCases;
}

void StyleSubtree(TaskScope& scope, const Tree& tree, std::vector<std::uint64_t>& output,
                  std::uint32_t root, double bodyNs) {
  std::vector<std::uint32_t> stack{root};
  while (!stack.empty()) {
    const std::uint32_t node = stack.back();
    stack.pop_back();
    for (std::uint32_t childIndex = tree.firstChild[node]; childIndex < tree.endChild[node];
         ++childIndex) {
      const std::uint32_t child = tree.children[childIndex];
      output[child] = BusyBody::Run(output[node] ^ child, bodyNs);
      if (tree.subtreeSize[child] >= kStyleSpawnThreshold &&
          scope.trySpawn([&scope, &tree, &output, child, bodyNs] {
            StyleSubtree(scope, tree, output, child, bodyNs);
          })) {
        continue;
      }
      stack.push_back(child);
    }
  }
}

void StylePass(TaskScheduler& scheduler, const Tree& tree, std::vector<std::uint64_t>& output,
               double bodyNs) {
  output[0] = BusyBody::Run(0, bodyNs);
  TaskScope scope(scheduler);
  StyleSubtree(scope, tree, output, 0, bodyNs);
  scope.wait();
}

void SerialStyle(const Tree& tree, std::vector<std::uint64_t>& output, double bodyNs) {
  output[0] = BusyBody::Run(0, bodyNs);
  for (std::uint32_t node = 0; node < tree.size(); ++node) {
    for (std::uint32_t childIndex = tree.firstChild[node]; childIndex < tree.endChild[node];
         ++childIndex) {
      const std::uint32_t child = tree.children[childIndex];
      output[child] = BusyBody::Run(output[node] ^ child, bodyNs);
    }
  }
}

bool RunW8(TaskScheduler& scheduler) {
  for (const std::uint32_t elements : {200u, 622u, 1000u, 4425u, 5137u}) {
    const Tree tree = donner::benchmarks::StyleTree(elements, elements);
    for (const int bodyNs : {1000, 5000}) {
      std::vector<std::uint64_t> expected(tree.size());
      SerialStyle(tree, expected, bodyNs);
      std::vector<std::uint64_t> serialOutput(tree.size());
      const std::vector<double> serialSamples =
          Measure(scheduler, /*adopt=*/false, [&] { SerialStyle(tree, serialOutput, bodyNs); });
      if (serialOutput != expected) {
        Fail("W8 serial output is not deterministic");
        return false;
      }
      const std::string caseName =
          "elements_" + std::to_string(elements) + "_body_" + std::to_string(bodyNs);
      PrintMeasurement("W8", caseName, "serial", "pass_time", "ns", serialSamples);
      for (const bool adopt : {false, true}) {
        std::vector<std::uint64_t> output(tree.size());
        const std::vector<double> samples =
            Measure(scheduler, adopt, [&] { StylePass(scheduler, tree, output, bodyNs); });
        if (output != expected) {
          Fail("W8 output differs from the serial computation");
          return false;
        }
        PrintMeasurement("W8", caseName, adopt ? "adopted" : "non_worker", "pass_time", "ns",
                         samples);
      }
    }
  }
  return !gFailed;
}

bool RunPhase(TaskScheduler& scheduler, Phase phase) {
  switch (phase) {
    case Phase::Core: return RunW1(scheduler) && RunW2(scheduler) && RunW8(scheduler);
    case Phase::W5External: RunWakeCase(scheduler, "external", ExternalWakeSample); break;
    case Phase::W5Local: RunWakeCase(scheduler, "local_push", LocalWakeSample); break;
  }
  return !gFailed;
}

}  // namespace

int main(int argc, char** argv) {
  const std::optional<Phase> parsedPhase = ParsePhase(argc, argv);
  if (!parsedPhase) {
    Fail("expected exactly one --phase=core, --phase=w5_external, or --phase=w5_local argument");
    return 1;
  }
  const Phase phase = *parsedPhase;
  BusyBody::Calibrate();
  const donner::tasks::TaskSchedulerOptions options =
      donner::editor::wasm::EditorWasmTaskSchedulerOptions();
  std::size_t workers = 0;
  {
    TaskScheduler scheduler(options);
    workers = scheduler.workerCount();
    std::printf(
        "DONNER_SCHEDULER_PERF {\"type\":\"metadata\",\"schema\":1,\"phase\":\"%s\","
        "\"workers\":%zu,"
        "\"requested_workers\":%zu,\"busy_rounds_per_ns\":%.17g}\n",
        PhaseName(phase), workers, options.workerCount, BusyBody::RoundsPerNanosecond());
    std::fflush(stdout);
    if (workers != donner::editor::wasm::kEditorWasmSchedulerWorkers) {
      Fail("the benchmark did not obtain the editor scheduler's requested workers");
      return 1;
    }
    if (!RunPhase(scheduler, phase)) {
      return 1;
    }
  }
  if (gCases != ExpectedCases(phase) || gFailed) {
    Fail("the benchmark did not complete the expected workload matrix");
    return 1;
  }
  std::printf(
      "DONNER_SCHEDULER_PERF {\"type\":\"complete\",\"schema\":1,"
      "\"phase\":\"%s\",\"cases\":%d,\"workers\":%zu}\n",
      PhaseName(phase), gCases, workers);
  std::fflush(stdout);
  return 0;
}
