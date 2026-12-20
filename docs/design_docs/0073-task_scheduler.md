# Design: Work-Stealing Task Scheduler

**Status:** Draft
**Author:** Claude Fable 5.2
**Drafted by:** Claude Opus 5.5
**Requested by:** Jeff McGlynn
**Created:** 2026-11-23
**Tracking:** [#2697](https://github.com/jwmcglynn/donner/issues/2697); [#2660](https://github.com/jwmcglynn/donner/issues/2660) (first client)

## Summary

Donner has no shared way to run work in parallel. The editor renders on one dedicated worker
thread, the document access coordinator serializes DOM access, and the one design that plans a
thread pool, [0061-multithreaded_rendering](0061-multithreaded_rendering.md), proposes a
renderer-owned pool for filter row bands that does not exist yet. This design adds a general task
scheduler to the base library, `donner/base/tasks/`, for every parallel client:

- Work stealing: one deque per worker, idle workers steal from busy ones, and a thread waiting on
  its children runs them instead of blocking.
- Built for small work: work below a caller-chosen grain runs inline with no scheduling cost, and
  parallel loops split adaptively, only as far as idle workers ask for.
- Structured: every task belongs to a scope that its creator joins, so nothing outlives the call
  that started it.
- Coroutines: a coroutine can `co_await` a task, a scope or the scheduler itself to continue on a
  worker.
- Same code path at any worker count: zero workers runs everything inline on the caller, and a
  seeded deterministic mode runs tasks on one thread in a reproducible order so ordering-dependent
  failures reproduce.
- On by default, configurable: the default configuration runs workers, a runtime option sets the
  worker count or disables them, and one Donner-wide build setting, exposed to consumer modules,
  compiles threading out of the scheduler and the renderer for targets that cannot have threads.
  `svg::Renderer` stays synchronous, Geode may fan CPU-only prepare work out to the scheduler, and
  the editor's render worker stays a dedicated thread with an inline mode.
- Best in class, and benchmarked: measured against named peer schedulers (oneTBB, Taskflow,
  enkiTS, Google Filament's JobSystem, libfork) with acceptance thresholds stated against the best
  peer.

Its first planned client is parallel style traversal, Part D of
[0072-css_cascade](0072-css_cascade.md). The scheduler is implemented before that work and no
milestone here depends on a 0072 milestone. Geode geometry prefetch, path-data parsing on load and
image decoding are ranked as the next clients ([Candidate Clients](#candidate-clients)) so the API
is not shaped by one user.

## Goals

- **Small-task overhead.** Targets, not yet measured: spawning and running an empty task that
  the owner itself pops costs at most 50 ns, and a `Join` of two empty closures that is not stolen
  costs at most 100 ns, on the benchmark in [Peer benchmarks](#peer-benchmarks) at `-c opt`. The
  work-first principle (below) is why these are plausible: the owner's fast path has no
  read-modify-write atomic.
- **Best in class.** On every workload of the [peer benchmarks](#peer-benchmarks) the scheduler
  meets the acceptance thresholds stated there against the fastest of the named peers on the same
  platform, in one build with one toolchain. A missed threshold changes the design until it is met,
  or is recorded as an open question with the measured data; it is never waived silently.
- **On by default, off at no cost.** The default configuration of every shipped target that can
  have threads runs workers ([Configuration](#configuration)). With zero workers at run time, or
  with threading compiled out, every client runs serially on the calling thread with identical
  results, and the peer benchmarks' single-thread workload costs at most 2 percent over a plain
  serial loop. With threading compiled out, Donner's own object files in the default library
  configuration and in the shipped plain Wasm module reference no thread, pthread,
  condition-variable, once, static-guard or atomic-wait symbol, checked by a symbol check over
  Donner's object files; native Geode needs driver threads and is excluded
  ([Renderer threading](#renderer-threading)).
- **Scaling.** A parallel loop over 1,000,000 units of about 100 ns each runs at least 3 times
  faster on 4 workers than inline, and a loop whose total work is below the grain runs inline with
  no task created (asserted by a counter, not a time).
- **Idle behavior.** Idle workers sleep after a bounded spin, and no submitted task waits on a
  sleeping pool (no lost wakeup): proven by a stress test with injected delays between the
  sleep decision and the sleep, observed red with the wake protocol deliberately broken.
- **Same results at every worker count.** Clients that write disjoint outputs get identical
  results at 0, 1 and N workers and in the seeded mode; the scheduler's own fuzzer checks this for
  random fork-join programs.
- **Web.** In the threaded editor Wasm build the scheduler runs its workers on pre-created
  pthreads; in the non-threaded Wasm builds it compiles to the inline path with no thread code
  linked. Size growth is measured against the enforced ceilings; targets, not yet measured: at most
  2 KiB in the non-threaded renderer module and at most 24 KiB in the editor module. In the editor
  build, whose linear memory is fixed, the scheduler's memory (worker stacks, deques, task slots,
  frame pool) has a measured budget that fits the measured peak heap with headroom.
- **Race coverage.** The scheduler's tests and its clients' parallel tests run under
  ThreadSanitizer in a target reachable from `bazel test //...`.

## Non-Goals

- No detached threads, fire-and-forget tasks or tasks that outlive their scope.
- No priorities, deadlines, timers or IO reactor; this is a compute scheduler.
- No exceptions: the repository builds with `-fno-exceptions`. Errors are values.
- No preemption or fairness guarantees between unrelated clients; clients bound their own work.
- No change to the document access model in threaded builds: tasks never acquire document guards.
  (With threading compiled out, concurrent document access is unavailable; see
  [Renderer threading](#renderer-threading).)
- No GPU command scheduling; Geode keeps its own submission model.
- No client designs here beyond naming their fit; each client is designed in its own document.
- No benchmark against schedulers that cannot be built in the same C++ Bazel build with the same
  toolchain (Rayon, language runtimes, operating-system thread pools); they are cited, not
  compared. Peer libraries are benchmark-only and never linked into a shipped target.
- No guarantee that threading compiled out removes threads the platform itself creates (GPU
  driver callback queues, the browser's worker model); targets that need those stay threaded.

## Next Steps

- Qualify the first scheduler client against the serial result and use the peer benchmarks to
  measure its grain and adoption thresholds. The scheduler package runs under ThreadSanitizer and
  AddressSanitizer in the native Linux CI graph.
- Land S7's build setting early, so the compiled-out lane runs from the first client onward.

## Implementation Plan

Estimates are engineering days, including tests and review fixes. No milestone here depends on a
milestone of [0072-css_cascade](0072-css_cascade.md); the scheduler lands first.

- [x] Milestone S1: Core scheduler (9.75 days)
  - [x] The Chase-Lev deque on a fixed-capacity ring with the memory orders of Le et al., and
        its linearization stress test (1.25 days): `//donner/base/tasks:work_stealing_deque`,
        which also has the sequentially consistent form, and `//donner/base/tasks:deque_tests`.
  - [x] The scheduler object and its worker threads, each with its deque and record pool; the
        mutex-protected FIFO global queue and its `globalQueued` count; submission from threads
        that are not workers through the external record pool (0.5 day):
        `//donner/base/tasks:task_scheduler` and `//donner/base/tasks:task_scheduler_tests`.
  - [x] The idle loop's periodic outside take on the rotating cursor (0.25 day): the global FIFO
        and each adopted deque are separate sources.
  - [x] Steal rounds: every outside source from the rotating cursor, then every other worker
        once from a seeded offset (0.5 day).
  - [x] `TaskScope` and `Join` from threads that are not workers: scope records, spawns to the
        global queue, and the creator's sleep on the scope's parker (0.5 day):
        `//donner/base/tasks:task_scheduler` and `//donner/base/tasks:task_scope_tests`.
  - [x] `ParkerPool`: parker slots for threads that are not workers, shared by reference count,
        with the per-thread sweep of closed pools (0.25 day): `//donner/base/tasks:parker_pool`,
        `//donner/base/tasks:parker_pool_tests` and
        `//donner/base/tasks:scope_main_thread_exit_test`.
  - [x] `TaskScope` and `Join` on workers: watermarks, rules 1 to 3 and help within the margin;
        and `TaskScope::requestStop()` and `stopRequested()` for every creator, the scope's stop
        flag that a queued task of the scope checks before it runs, still completing its scope's
        accounting (0.75 day: 0.5 for the waits, and 0.25 for the stop, which no item budgeted;
        `AsyncTaskScope`'s stop in S3 reuses the check): `//donner/base/tasks:task_scheduler`
        and `//donner/base/tasks:worker_scope_tests`. The stop request is `ScopeStop`
        (`//donner/base/tasks:task_record`), whose `SkipsQueuedTask` is the check.
  - [x] The parker: the word with the waiting bit and the epoch, its wait, and a notify only
        when the bit was set (0.25 day): `//donner/base/tasks:parker` and
        `//donner/base/tasks:parker_tests`.
  - [x] The sleep steps 1 to 5 for an idle worker, the state words and the `awake` count, the
        swap rule, the publish protocol in read-modify-write form, drain before sleep, and
        shutdown with the stop flag (1 day): `//donner/base/tasks:task_scheduler_tests`.
  - [x] The asleep deep state, the last-awake rule and the hand-off, for a waiting worker past
        its margin (0.5 day): `//donner/base/tasks:worker_scope_tests`.
  - [x] The parker word as the standard library's native wait type, `std::int64_t` on Apple
        and `std::int32_t` elsewhere, both widths tested on every platform, and the wake cost
        of the contention table measured against the native path (0.25 day):
        `//donner/base/tasks:parker_tests` and `//donner/base/tasks:parker_wait_bench`.
  - [x] Per-creator record pools, cross-thread record return and their bounds (0.75 day):
        `//donner/base/tasks:task_record` and `//donner/base/tasks:task_record_tests`.
  - [x] Adopted threads: slot ownership, publish and sleep visibility, lifetime assertions, and
        rotating outside-source fairness (1.75 days): `//donner/base/tasks:adopted_thread_tests`
        and `//donner/base/tasks:adopted_scheduling_tests`.
  - [x] The parallelism wake with per-worker `searching` flags (0.5 day):
        `//donner/base/tasks:parallelism_wake_tests`.
  - [x] Worker stacks: workers created with an explicit stack size (`workerStackBytes`), each
        worker's stack bounds recorded when it starts, the remaining-stack accessor the waits use,
        and the stack-floor assertion (0.25 day): `//donner/base/tasks:worker_stack` and
        `//donner/base/tasks:worker_stack_tests`.
  - [x] Worker QoS, `DefaultWorkerCount()` and partial thread startup (0.25 day):
        `//donner/base/tasks:worker_policy_tests`. Workers see the final dense roster before
        scheduling. If every requested start fails, ordinary submissions run inline.
  - [x] `trySpawn` declining at each bound and the zero-worker inline mode (0.25 day):
        `//donner/base/tasks:task_scheduler_tests`.
  - Done when: deque linearization stress tests, scope and join tests at 0, 1 and 4 workers, the
    liveness tests listed under [Internals](#internals), and the lost-wakeup injected-delay test
    (red with the protocol broken) are green. For the queued-work liveness case, disabling the
    last-awake rule through a test hook must leave work pending with every worker asleep.
- [x] Milestone S2: Parallel loops and determinism (3.5 days). Requires S1 worker scopes and joins.
  Scaling a fork from an otherwise sleeping pool also needs S1's parallelism wake.
  - [x] `ParallelFor` with grain, adaptive splitting, a const-invocable shared body and a
        4096-chunk cap (1.5 days): `//donner/base/tasks:parallel_for_tests`.
  - [x] Shared-cursor comparison behind the same range contract (0.5 day):
        `//donner/base/tasks:parallel_for_scaling_bench`. S6 compares both on W2 and W4.
  - [x] Seeded deterministic execution (1 day): `//donner/base/tasks:seeded_scheduler_tests`.
  - [x] Delay hooks and claim counters (0.5 day): `//donner/base/tasks:parallel_for_tests`.
  - Done when: the inline-below-grain counter test, seeded replay test and scaling benchmark
    target exist and pass. The benchmark checks each output against the serial computation and
    reports speedup independently of correctness.
- [x] Milestone S3: Coroutines (3.25 days). After S1.
  - [x] `AsyncTaskScope` cooperative stop through the worker-scope stop check (0.25 day):
        `//donner/base/tasks:async_task_scope_tests`. The scope embeds a `ScopeStop` and links it
        to every task record it spawns, so `SkipsQueuedTask` skips its queued tasks wherever a
        thread takes one, a worker or the seeded replay thread; a skipped task still finishes its
        scope's accounting and can be the finisher that resumes the join. The scope supports
        spawns, one join, the stop, and the destructor assertion.
  - [x] `Task<T>`, `TaskScheduler::schedule()` and the `AsyncTaskScope` join awaitable, frame
        allocation from the scheduler's pool (3 days).
    - A coroutine returning `Task<T>` takes `TaskScheduler&` as its first explicit parameter,
      including for member coroutines. The scheduler is selected before the body starts.
      `retainedCoroutineFrameBytes` defaults to 64 KiB; zero disables reuse. The limit counts
      requested allocation bytes for free frames, including trailers and padding. The allocator's
      own overhead is outside the limit. The pool allocates on an exact-size cache miss.
    - A Task is lazy and move-only, and has one await. The host supplies the root coroutine.
      An owner may discard an unstarted Task and must survive an in-progress await. The caller
      serializes owner operations, and the allocating scheduler must outlive the Task frame
      even if allocation was elided. The frame can be freed on another thread.
    - The creating coroutine joins its AsyncTaskScope once. Only its outstanding work can spawn
      after join starts, and the scope cannot be reopened after completion. The last finisher
      acquires the waiting handle before enqueueing the resumption and does not access the scope
      or its frame after enqueueing. The registering awaiter does not touch its frame after
      publishing the join flag.
      The join completes when the coroutine runs `await_resume`, including the inline path.
      Destruction requires a completed join and a zero count. The frame owner, including an
      external coroutine host, keeps the coroutine alive until its join completes.
    - A resumption uses the publisher's worker deque or the intrusive global FIFO if that deque is
      full or the publisher is external. The global wake handshake finishes before unlocking the
      FIFO. The publisher does not access the scheduler or frame once a consumer can take it.
      The scheduler used for a resumption stays alive until the continuation resumes.
    - A seeded schedule is ready on the replay thread. A resumption published by an adopted
      caller goes to the global queue. Worker waits implement deep sleep and hand-off. The
      coroutine ThreadSanitizer cases cover 0, 1 and 4 workers.
  - Done when: coroutine tests at 0, 1 and 4 workers, including resumption from a non-worker
    thread, registration racing completion, and nested awaits, pass under ThreadSanitizer. The
    race test covers both outcomes: the last task finishing while `await_suspend` registers, so
    that the compare-and-swap fails on a zero count and the coroutine continues without
    suspending, then reads a non-atomic result its tasks wrote; and the suspending outcome.
    ThreadSanitizer must report no race on either, and must be observed reporting one with the
    failure ordering weakened to relaxed.
- [x] Milestone S4: ThreadSanitizer target and fuzzer (3.25 days). After S1.
  - [x] ThreadSanitizer and AddressSanitizer variants of the scheduler package's tests, reachable
        from `//...` through a configuration transition, so the native CI invocation and its
        affected-target selection run them on Linux (0.75 day): `SANITIZER_VARIANT_PACKAGES` in
        `build_defs/sanitizer_variants.bzl` requests both variants for every eligible scheduler
        test.
  - [x] Register each client's parallel tests as it lands (0.75 day). Both landed clients use the
        per-test policy: the style pass runs
        `//donner/svg/components/style:ci_tsan_style_parallel_tests`, and the renderer's scheduler
        option runs `//donner/benchmarks:ci_tsan_css_cascade_renderer_options_tests`, the cases
        that draw with real workers, a worker-side draw, a seeded draw and an adopted draw. A
        client that lands later registers its own parallel tests the same way.
  - [x] `//donner/base/tasks:task_scheduler_fuzzer` (1.5 days); see
        [Testing and Validation](#testing-and-validation).
  - [x] `//donner/base/tasks:deque_tests` in the variant: `ci_tsan_deque_tests` checks the deque's
        sequentially consistent form, and reports a data race on the stolen entry's payload with
        that form's bottom store in `push` or bottom load in `steal` made relaxed (0.25 day).
  - Done when: the variant runs the scheduler tests in normal CI and the fuzzer is green.
- [x] Milestone S5: WebAssembly (3 days). After S1.
  - [x] The inline path for Emscripten without pthreads, and the editor build's scheduler
        configuration with its probe: pool sizing, worker stack size, start-up with failed starts,
        and memory measurements (2.5 days).
    - [x] The inline path: `DONNER_THREADING_ENABLED` is 0 without `__EMSCRIPTEN_PTHREADS__`
          ([Configuration](#configuration)).
    - [x] The editor build's scheduler options, `editor::wasm::EditorWasmTaskSchedulerOptions()`
          (2 workers, 512 KiB stacks, 1,024-entry deques, 4,096 external records), and
          `//donner/editor/wasm:editor_scheduler_probe_test` with
          `editor_scheduler_failed_start_probe_test`: threaded modules built like the
          editor's create that scheduler on the application pthread that owns the GPU, record the
          workers they got and the heap the scheduler holds, show every worker's sleep taking the
          pass-through branch of the editor's futex wait, and start with the workers they got when
          a thread start is refused. Measured right after construction, before any task runs:
          531,792 bytes of heap per worker and 5,144 bytes for the rest, 1,068,728 bytes with both
          workers.
    - Shipped editor start-up, `PTHREAD_POOL_SIZE = 4`, the editor smoke test with worker count
      and peak-heap headroom checks, and the Asyncify size measurement landed in Milestone S8.
  - [x] The parker's wait and wake in the threaded build as `emscripten_futex_wait` and
        `emscripten_futex_wake` on its 32-bit word, since that toolchain's `std::atomic::wait`
        is timed polling with an empty notify (0.5 day):
        `//donner/base/tasks/wasm:parker_futex_probe_test`, a threaded module run under Node that
        counts its own futex calls on a parker's word.
  - Done when: both Wasm builds pass their size tests, the probe records the worker count it
    obtained and the heap the scheduler holds, and a test shows scheduler workers' sleeps take the
    pass-through branch of the editor's wrapped futex wait.
- [ ] Milestone S6: Peer benchmarks (6.25 days). After S2 and S3.
  - [x] Benchmark-only pinned modules for Taskflow, enkiTS, Filament JobSystem and libfork
        (1.5 days): `//third_party/scheduler_peers:peers.bzl`, a `dev_dependency` extension;
        `//donner/benchmarks/tasks:peer_smoke_tests` builds each with the repository's flags and
        checks a parallel sum or a fork-join on each, and
        `//donner/benchmarks/tasks:peer_dependency_audit_test` checks that `//:donner`,
        `donner-cli` and the native editor reach none of them. oneTBB is unavailable (below).
  - [x] Adapters and workloads W1 to W8 (2 days):
        `//donner/benchmarks/tasks:task_scheduler_peer_bench`, one adapter per peer in
        `PeerAdapters.h` and the workloads in `PeerBench.cc`, each case checked against the serial
        computation. Cells a peer cannot express are not registered. W6's compiled-out cell is the
        separately runnable `//donner/benchmarks/tasks:task_scheduler_peer_bench_no_threads`, built
        through the threading-disabled product transition; `peer_bench_variant_tests` checks that
        the existing report parser recognizes its distinct rows.
  - [x] The quiet-machine gate, a fresh process per repetition, the confirmation rule and the
        reporting script (1.25 days): `//donner/benchmarks/tasks:run_peer_bench`, with the
        statistics and acceptance rules in `peer_bench_report.py` and their tests in
        `//donner/benchmarks/tasks:peer_bench_report_tests`. It applies every rule under
        Acceptance at 8 participating threads (W5's p99 and idle CPU, W6 against the serial loop
        and W7's scaling efficiency included), judges W1 against the peers that spawn one task per
        item and reports it against all peers beside that, lists rows outside the comparison
        (libfork's coroutine forms, which no Donner form matches, the hybrid row, W8's serial
        reference and non-worker form, and the unbalanced tree's peak resident memory) and the unavailable peers, and marks a run whose gate failed or was
        skipped. Its calibration case runs a fixed number of rounds, so a change in the cores'
        speed moves it. It reads other processes' CPU time per case from the system's busy time
        in `/proc/stat` minus its own and its children's on Linux, and from `ps` elsewhere. The
        record takes the platform, the frequency governor, and on macOS the power source,
        thermal state and core counts; the compiler, the peers' pins and switches and each
        peer's sleep primitive are supplied with `--record` for each run.
  - [ ] Runs on the three native platforms and the editor Wasm build, with results recorded in
        this document (1.5 days). Each platform runs every gated cell at 8 participating threads
        (W1 to W5 and W8), W7's scaling subset (W2 with the 25 ns body at grain 256, W3 with
        cutoff 12, and W8 at 5,137 elements with the 5 us body, at 1, 2, 4 and 8 threads and the
        full count) and W6, about 260 cases: the whole registered matrix, near 1,000 cases with
        15 interleaved repetitions each and W5's 100 s processes, does not fit a quiet-machine
        window. `run_peer_bench` runs the full matrix when given every case. The test-only
        `//donner/editor/wasm/tests:scheduler_wasm_perf_test` runs Donner's W1, W2 and W8 cells,
        while `scheduler_wasm_perf_w5_external_test` and `scheduler_wasm_perf_w5_local_test` each
        run one real 10,000-sample W5 cell. All three use the editor's two-worker scheduler in a
        COOP/COEP browser and report 52 measurements across the three JSON attachments.
        Native acceptance needs a quiet run of each platform's comparison set.
  - [x] Verify, before relying on them, that each peer builds in the repository's configuration
        (exceptions and RTTI off) and toolchains, as recorded per peer under
        [Peer benchmarks](#peer-benchmarks). Taskflow, enkiTS, Filament and libfork build and pass
        `peer_smoke_tests`; oneTBB does not build exception-free and is unavailable, recorded with
        its reason; the maintainer declined an exceptions exemption for it. A peer that cannot be built exception-free is not built in
        tree.
  - Done when: every acceptance threshold under [Peer benchmarks](#peer-benchmarks) is met or is
    recorded as an open question with its measured data, and the overhead goals are met. Tuning
    work to close a gap is not in this estimate.
- [x] Milestone S7: Configuration and threading switch (2.25 days). After S1; the build setting
      itself can land first.
  - [x] `//donner/base:threading` with its `donner.configure(threading = ...)` attribute, the
        CMake option `DONNER_THREADING`, the scheduler's inline implementation selected by it, and
        the preprocessor rule for Emscripten without pthreads (0.75 day):
        `//donner/base:threading_config` (`DONNER_THREADING_ENABLED`).
  - [x] The compiled-out test variant through a configuration transition, added to
        `CARRIED_VARIANT_SETTINGS`, with the scheduler tests (0.5 day):
        `//donner/base/tasks:ci_no_threads_scheduler_api_tests` and
        `//donner/base/tasks:ci_no_threads_default_task_scheduler_tests`, listed in
        `build_defs/threading_variants.bzl`.
  - [x] `DefaultTaskScheduler()` and its configure and shutdown calls (0.75 day):
        `//donner/base/tasks:default_task_scheduler_tests`. The `--threads` option of `donner-cli`
        is in S8's `svg::RendererOptions` item, which makes the CLI's renderer use the default
        scheduler.
  - [x] Document the setting, the module attribute, the CMake option and the runtime option in
        `docs/building.md` and `docs/multithreading.md` (0.25 day). The breaking changes of
        [Renderer threading](#renderer-threading) are documented with S8, which makes them.
  - Done when: the compiled-out variant and the default (threaded) build both run the scheduler
    tests in CI, and a consumer-module build with `threading = False` builds `@donner//:donner`.
- [x] Milestone S8: Renderer threading and the render worker (13 days). After S5 and S7.
  - [x] The Donner lock type and the conversions in the software path (`PackagedResource`,
        `SubDocumentAdmission`, `CatalogEncodedFontStore`, `DocumentResourceFamilyBudget`, the
        style pass's worker registry, the scheduler's own mutexes, `SystemFontProvider`'s once
        flag), and `-fno-threadsafe-statics` for Donner's sources when compiled out (1.5 days).
  - [x] `svg::RendererOptions` replacing the two `Renderer` constructors, with the scheduler
        field and the serial option, and the `--threads` option of `donner-cli`, which configures
        the default scheduler that field falls back to (0.5 day):
        `//donner/svg/renderer/tests:renderer_options_tests` and
        `//donner/svg/tool:donner_svg_tool_threads_tests`, each also as `ci_no_threads_` and
        `ci_tsan_` variants.
  - [x] The render worker named `editor::RenderWorker`, with no alias, constructed from a
        `RenderWorkerOptions` that holds its start mode, across the editor, the editor-control
        tool, the replay tool and the tests (1.5 days): `//donner/editor/tests:render_worker_tests`.
        The options' `RenderThreadMode` and scheduler fields belong to the `Inline` mode item.
  - [x] The shared iteration function, `Inline` mode, `runIdleWork` slices, and the
        style-source annotation parse run inline when compiled out, with `DocumentState`'s locks
        converted, the symbol check's `DocumentState` allow-list entry removed, and
        `ThreadingMode::ConcurrentDom` rejected when compiled out (4.5 days):
        `//donner/editor/tests:render_worker_inline_tests` and
        `//donner/svg/tests:svg_document_threading_mode_tests`, each also as `ci_no_threads_`
        variants.
  - [x] The editor Wasm build creates its scheduler at start-up on the application pthread from
        `EditorWasmTaskSchedulerOptions()` and raises `PTHREAD_POOL_SIZE` by its worker count; an
        editor smoke test records the worker count it obtained and the peak heap with the scheduler
        running, and the fixed memory keeps the headroom its build contract requires; the
        Asyncify-instrumented size is measured, and the GPU bridge entry points reject calls from
        scheduler workers with a debug assertion (1.5 days):
        `EditorShell::taskScheduler_` (`donner/editor/EditorShell.{h,cc}`),
        `-sPTHREAD_POOL_SIZE=4` (`donner/editor/wasm/BUILD.bazel`,
        `//donner/editor/wasm:editor_wasm_transition_tests`),
        `//donner/editor/wasm:wasm_geode_package_size_tests` (`--require-task-scheduler`,
        `editor-asyncify.wasm` 10,193,666 B raw / 3,317,676 B gzip / 39,725 B largest body,
        `editor.wasm` JSPI 5,608,416 B raw / 2,299,821 B gzip / 27,974 B largest body — all
        within existing ceilings without `ASYNCIFY_REMOVE`),
        `TaskScheduler::IsCurrentThreadWorker()` + debug assertions in `BrowserGpuOwner.cc` /
        `EmscriptenBrowserBridge.cc` (`//donner/editor/wasm/tests:wgpu_readback_contract_tests`),
        and `window.__donnerTaskSchedulerStartup` / heap headroom checks in
        `donner/editor/wasm/tests/smoke.spec.ts`.
  - [x] The render-worker tests parameterised by mode (preemption tests in `Dedicated` only),
        replay pixel goldens identical across modes, and a ThreadSanitizer run of the render worker
        in `Dedicated` mode with scheduler workers (2 days):
        `//donner/editor/tests:render_worker_tests`, `ci_no_threads_render_worker_tests`,
        `ci_tsan_render_worker_tests`, `//donner/editor/tests:rnr_replay_tests`, and
        `ci_no_threads_rnr_replay_tests`.
  - [x] The native symbol check of [Renderer threading](#renderer-threading) over Donner's own
        object files, `//donner:threading_symbol_check_test`, and
        `//donner:threading_symbol_allowlist_test` holding the allow list empty (0.5 day).
  - [x] Native Geode, the Geode editor and the Geode browser module marked incompatible with the
        setting (the maintainer decided on 2026-11-30 that Geode always builds with threads) (0.5 day).
  - [x] The plain Wasm module's target-level transition to `threading = false`, registered in
        `build_defs/check_variant_transitions.py` because it writes a `CARRIED_VARIANT_SETTINGS`
        member, and the symbol check run on it in the Wasm CI job (0.5 day):
        `donner/svg/renderer/wasm/plain_wasm_transition.bzl` (`plain_wasm_cc_binary` and
        `plain_wasm_threading_disabled_test`) and
        `//donner/svg/renderer/wasm:threading_symbol_check_test`.
  - Done when: the compiled-out variant renders the renderer's golden tests and the editor's
    replay goldens bit-identically to the threaded build, and the symbol check is green on both
    the native compiled-out build and the plain Wasm module, and was observed red with one
    `std::mutex` reinstated.
- [ ] Release gate, before the first client ships with workers enabled (no estimate; checks):
  - [ ] Every peer-benchmark threshold met, or recorded as an open question the maintainer
        accepted with its data.
  - [x] The ThreadSanitizer, AddressSanitizer and UndefinedBehaviorSanitizer lanes clean on the
        scheduler and on that client.
  - [x] The default (threaded) build, the runtime zero-worker runs and the compiled-out variant
        all green in CI, the editor's replay goldens identical in `Dedicated` and `Inline`, and
        the symbol check green on the native compiled-out build and the shipped plain Wasm
        module.
  - [x] Bit-identical output between serial and threaded runs for every client that ships,
        asserted by that client's differential tests at 0, 1 and N workers.

| Milestone | Days |
| --------- | ---: |
| S1 Core scheduler | 9.75 |
| S2 Parallel loops and determinism | 3.5 |
| S3 Coroutines | 3.25 |
| S4 ThreadSanitizer target and fuzzer | 3.25 |
| S5 WebAssembly | 3 |
| S6 Peer benchmarks | 6.25 |
| S7 Configuration and threading switch | 2.25 |
| S8 Renderer threading and the render worker | 13 |
| **Committed total** | **44.25** |

Total committed estimate: 44.25 engineering days. Geode always builds with threads, so there is
no threadless Geode browser module follow-on. The Geode prepare fan-out (Candidate client 1) is
estimated with its own design, not here. Part D of
[0072-css_cascade](0072-css_cascade.md) needs S1 to S3, and S4 for its race coverage; its release
with workers on needs the release gate.

## Background

### Donner Today

- **Threads.** `donner/editor/RenderWorker` owns one worker `std::thread` that owns the renderer
  for its lifetime. `donner/svg/DocumentState.h` implements the document access coordinator with a
  mutex and condition variables, and `ThreadingMode::ConcurrentDom` lets several threads use one
  document through `DocumentReadAccess` and `DocumentWriteAccess`
  ([0033-multithreading_and_dom_lifetime](0033-multithreading_and_dom_lifetime.md)). The Geode
  browser device and its Emscripten bridge synchronize with the application pthread. Nothing in
  `donner/base/` creates threads, and there is no pool.
- **Planned pool.** [0061-multithreaded_rendering](0061-multithreaded_rendering.md) (Draft)
  specifies one renderer-owned pool, `RenderWorkerPool`, for filter row bands, with joinable units,
  no detached threads, a zero-worker inline mode on the same code path and a ThreadSanitizer lane,
  and rejects task-graph or coroutine scheduling for the filter graph as premature. It is not
  implemented. This scheduler meets those contracts and lets 0061 build its band submission on it
  instead of a pool of its own.
- **Coroutines.** The build is C++20 (`--config=c++20` in `.bazelrc`). Coroutines are already in
  production: `ElementTraversalGenerator` in `donner/base/element/ElementTraversalGenerators.h` is a
  `co_yield` generator used by selector matching, so coroutine support is exercised by every
  toolchain the repository builds with, including libc++, libstdc++ host builds and Emscripten.
- **Errors.** `.bazelrc` passes `-fno-exceptions` to every build; errors are explicit values
  (`ParseResult`, diagnostics).
- **Sanitizers.** `.bazelrc` defines `--config=tsan`. The scheduler package's `ci_tsan_` and
  `ci_asan_` variants and the parallel style pass's `ci_tsan_style_parallel_tests` run in the
  native CI invocation on Linux, built through configuration transitions (the AddressSanitizer variants with
  leak detection off on both Linux lanes: the self-hosted lane's remote test sandbox blocks the
  ptrace that LeakSanitizer needs, and the hosted lane shares the same variant definition; an
  invocation that sets a sanitizer config of its own skips the variants and runs the plain tests
  under that config), and the nightly Sanitizers workflow runs the AddressSanitizer and
  UndefinedBehaviorSanitizer lanes over `//donner/...`. Repository rules keep one native Bazel
  invocation in CI and express variants as target-level transitions, and correctness tests carry no
  short deadlines; hang guards only.
- **WebAssembly.** The plain `wasm` configuration does not pass `-pthread`. The editor's Wasm build
  (`donner/editor/wasm/BUILD.bazel`) passes `-pthread`, `-sPROXY_TO_PTHREAD`,
  `-sOFFSCREENCANVASES_TO_PTHREAD=#canvas` and `-sPTHREAD_POOL_SIZE=2`, and
  `donner/editor/wasm/enable-threads.js` installs `Cross-Origin-Opener-Policy: same-origin` and
  `Cross-Origin-Embedder-Policy: require-corp` so the page is cross-origin isolated. The root
  `AGENTS.md` requires the application pthread to keep servicing GPU dispatch while it is blocked,
  through the editor's owner-only wait adapter. Wasm module and JavaScript size ceilings are
  enforced by `//donner/svg/renderer/wasm:graph_wasm_size_tests` and `//tools/ci:wasm_size_tests`.
  The same size tests, and `//donner/editor/wasm:wasm_geode_package_size_tests` for the editor,
  fail when a module whose renderers are serial links a task scheduler or the scheduled style
  pass. They read the function names that `--emit-symbol-map` writes beside each module.

### Prior Work

- **Work-first principle.** Cilk-5's scheduler is built on "Minimize the scheduling overhead
  borne by the work of a computation. Specifically, move overheads out of the work and onto the
  critical path", which brought a spawn to "between 2 and 6 times the cost of a C function call"
  ([Frigo, Leiserson and Randall, PLDI 1998](https://people.cs.umass.edu/~emery/classes/cmpsci691w-spring2006/papers/cilk5.pdf)).
  `Join` and `spawn` here follow it: the cost of parallelism is paid by thieves, not by the owner.
- **Work-stealing deque.** Chase and Lev's deque
  ([SPAA 2005](https://www.dre.vanderbilt.edu/%7Eschmidt/PDF/work-stealing-dequeue.pdf)) is "the state-of-the-art algorithm for the
  work-stealing deque": each worker pushes and pops at the bottom of its own growable array,
  thieves take from the top, and with sequentially consistent atomics it "involves only one atomic
  compare-and-swap (CAS) per steal, no CAS on push, and no CAS on take except when the deque has
  exactly only one element left". Le, Pop, Cohen and Zappa Nardelli give a C11 version with
  relaxed and release-acquire atomics plus a sequentially consistent fence in `take` and in
  `steal`, prove the algorithm correct on the ARM and POWER memory models, and show that a naive
  sequentially consistent translation inserts redundant barriers
  ([Correct and Efficient Work-Stealing for Weak Memory Models, PPoPP 2013](https://fzn.fr/readings/ppopp13.pdf)).
  Donner runs on Arm (Apple silicon) as well as x86-64, so the weak-memory proof matters. The
  paper's C11 listing uses unsigned indices, which underflow when `take` runs on an empty deque in
  its initial state
  ([Wingo, 2022](https://wingolog.org/archives/2022/10/03/on-correct-and-efficient-work-stealing-for-weak-memory-models));
  the original algorithm uses signed indices, and so does this design.
- **Sleeping without lost wakeups.** Rayon's workers search for work for several rounds, become
  "sleepy", search once more, and sleep only if a jobs event counter is unchanged; a thread that
  posts work toggles the counter and wakes sleepers, and a final check of the injection queue
  closes the remaining race for work submitted from outside the pool
  ([rayon-core sleep README](https://github.com/rayon-rs/rayon/blob/main/rayon-core/src/sleep/README.md)).
- **Join and adaptive splitting.** Rayon's `join` pushes the second closure to the local deque,
  runs the first, then runs the second itself unless it was stolen, helping with other work while
  it waits ([join/mod.rs](https://github.com/rayon-rs/rayon/blob/main/rayon-core/src/join/mod.rs)).
  Its parallel iterators use thief-splitting: "starts by splitting into enough jobs for every
  worker thread, and then resets itself whenever a job is actually stolen into a different thread"
  ([plumbing/mod.rs](https://github.com/rayon-rs/rayon/blob/main/src/iter/plumbing/mod.rs)).
- **Grain size.** oneTBB's rule of thumb is that a chunk "should take at least 100,000 clock
  cycles to execute"
  ([Controlling Chunking](https://uxlfoundation.github.io/oneTBB/main/tbb_userguide/Controlling_Chunking_os.html)),
  and that a loop "needs to take at least a million clock cycles to make it worth using
  parallel_for"
  ([Automatic Chunking](https://uxlfoundation.github.io/oneTBB/main/tbb_userguide/Automatic_Chunking.html)).
  A successful steal costs hundreds of cycles, rising with core count, in a measured TBB study
  ([Contreras and Martonosi, IISWC 2008](https://mrmgroup.cs.princeton.edu/papers/contreras-iiswc2008.pdf)).
  oneTBB's `task_group` is the structured fork-join this design's `TaskScope` mirrors
  ([task_group](https://oneapi-spec.uxlfoundation.org/specifications/oneapi/latest/elements/onetbb/source/task_scheduler/task_group/task_group_cls)).
- **Wake-up protocols.** Taskflow keeps at least one worker stealing while any worker is active
  and puts the rest to sleep on a two-phase event count derived from Eigen's
  ([Taskflow, TPDS](https://arxiv.org/pdf/2004.10908),
  [nonblocking_notifier.hpp](https://github.com/taskflow/taskflow/blob/master/taskflow/core/nonblocking_notifier.hpp)).
- **Coroutines on a scheduler.** In C++26 `std::execution` a scheduler's `schedule()` "returns a
  sender that completes on the scheduler"
  ([P2300R10](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p2300r10.html)), and
  `as_awaitable` lets a coroutine `co_await` a sender by starting it in `await_suspend` and
  resuming from its receiver ([exec.as.awaitable](https://eel.is/c++draft/exec.as.awaitable));
  libunifex's `task` reschedules onto its scheduler after each await
  ([task.hpp](https://github.com/facebookexperimental/libunifex/blob/main/include/unifex/task.hpp)).
  cppcoro's `co_await threadPool.schedule()` suspends and enqueues the coroutine, and its pool
  uses local queues, a global queue for remote work and stealing
  ([cppcoro](https://github.com/lewissbaker/cppcoro)). Returning a `coroutine_handle` from
  `await_suspend` (symmetric transfer) keeps chained resumptions in constant stack space
  ([Baker, 2020](https://lewissbaker.github.io/2020/05/11/understanding_symmetric_transfer)).
- **Context.** Chromium's task system prefers sequences to locks and threads: "Sequenced execution
  (on virtual threads) is strongly preferred to single-threaded execution"
  ([threading_and_tasks.md](https://chromium.googlesource.com/chromium/src/+/HEAD/docs/threading_and_tasks.md)).
- **Small work in a parallel style engine.** Stylo hands children to other workers only in chunks
  (`work_unit_max`, 16 nodes by default in Firefox) and keeps a configurable `local_queue_size` of
  work local, with per-thread style contexts
  ([parallel.rs](https://github.com/servo/stylo/blob/main/style/parallel.rs)).
- **Coroutines in WebAssembly.** Emscripten's coroutine support for JavaScript promises "uses LLVM
  coroutines and so, doesn't depend on either Asyncify or JSPI"
  ([PR #20420](https://github.com/emscripten-core/emscripten/pull/20420)), so C++20 coroutines are
  an ordinary compiler transform on the web as well.
- **Threads on the web.** See [WebAssembly](#webassembly).

### Prior Art: Filament JobSystem

Google Filament's `utils::JobSystem` was compared with this design from its source at release tag
`v1.81.0` (`libs/utils/include/utils/JobSystem.h`, `libs/utils/src/JobSystem.cpp` and
`WorkStealingDequeue.h`). Its 2026 redesign uses a pooled, fixed-size job (one 64-byte record with
48 bytes of inline storage, from one preallocated pool behind a lock-free free list) and a
`parallel_for` in which one root job and at most one helper per thread claim chunks from a shared
atomic cursor. The redesign's commit message reports
`BM_JobSystemParallelFor` falling from 3.71 ms to 0.10 ms on a 16-core Apple silicon Mac and from
4.02 ms to 0.63 ms on a Pixel 8 Pro; that is the commit's own claim, not reproduced here.

Donner adopts:

- Caller participation: a thread may adopt a worker slot so its spawns go to its own deque
  (`JobSystem::adopt`); here the adopted thread runs only its own deque's entries and its pushes
  publish (see [Adopted threads](#internals)).
- A wake check on every local push when threads sleep, as Filament's `put` does.
- Notifying a parker only when its owner may be asleep, as Filament keeps waiter bits beside the
  running count.
- Sequentially consistent read-modify-write pairs instead of standalone fences for the sleep
  handshake, and an all-sequentially-consistent deque form for ThreadSanitizer builds.
- Fixed-capacity deques, a stated bound on steal probes with a seeded per-worker generator, a
  const-invocable `ParallelFor` body, a cap on chunk count, and the shared-cursor loop as a
  measured variant.
- Worker QoS on Apple platforms, which Filament sets to one interactive class for every thread.

Donner keeps different:

- Per-worker slot free lists, not one global pool: no shared compare-and-swap per task.
- No global count of queued jobs: Filament updates `mActiveJobs` on every put, pop and steal;
  the owner path here has no read-modify-write.
- No one-slot `nextJob` cache: it would hold a stealable entry outside the deque's index space and
  break the watermark argument.
- Bounded helping: a Filament waiter runs any job with no stack guard; here watermarks, the margin
  and the stack-floor assertion bound it.
- Capacity failure runs work inline or returns false from `trySpawn`; Filament's `create` returns
  null and running a null job does nothing, so work can be dropped.
- A global queue for threads that are not workers, coroutines, cooperative stop and the seeded
  deterministic mode, none of which Filament has.

## Proposed Architecture

### API

All types live in `namespace donner::tasks`, in `donner/base/tasks/` (a new `donner_cc_library`
target, so code that never schedules work does not link it).

```cpp
enum class WorkerQos { kInteractive, kUserInitiated, kDefault };  // Apple QoS; ignored elsewhere.

struct TaskSchedulerOptions {
  // Without a seed, zero runs work inline on the caller.
  std::size_t workerCount = DefaultWorkerCount();
  std::size_t dequeCapacity = 4096;          // Entries per deque; a power of two.
  std::size_t maxTasksPerCreator = 4096;     // Live task records per worker or adopted slot.
  std::size_t maxExternalTasks = 64 * 1024;  // Live task records for all other threads together.
  std::size_t helpMarginBytes = 128 * 1024;  // Stack kept free when stealing while waiting.
  std::size_t workerStackBytes = 512 * 1024; // Each worker's stack, in whole pages.
  std::size_t idleSpinRounds = 1;            // Steal rounds before sleeping; set from S6's W5.
  std::optional<std::uint64_t> seed;         // Seeded deterministic mode (tests).
  WorkerQos workerQos = WorkerQos::kInteractive;
  std::size_t adoptableThreads = 1;          // Slots reserved for adopt(); fixed at construction.
};

// CPUs available to the caller (affinity and visible bandwidth quotas on Linux, active CPU
// count elsewhere), minus one for the caller, clamped to 1..32. Zero with threading compiled out.
std::size_t DefaultWorkerCount();

// The process-wide scheduler that Donner entry points use when given none. Created with the
// configured (or default) options on first use and kept until ShutdownDefaultTaskScheduler() or
// process exit. At exit it is intentionally leaked, never destroyed by a static destructor: its
// workers stay parked and it stays reachable from a static pointer. A program that wants a clean
// exit calls ShutdownDefaultTaskScheduler().
TaskScheduler& DefaultTaskScheduler();       // Release-asserts after shutdown; no re-creation.
bool ConfigureDefaultTaskScheduler(TaskSchedulerOptions options); // False once it exists.
void ShutdownDefaultTaskScheduler();         // Joins its workers; asserts no scope is live.

class TaskScheduler {
public:
  explicit TaskScheduler(TaskSchedulerOptions options);
  ~TaskScheduler();      // Joins every worker; asserts no scope and no AdoptedThread is live.
  std::size_t workerCount() const;           // Workers actually started (may be fewer).
  // Use this query to select the scheduled path, including single-thread seeded replay.
  std::size_t schedulingWidth() const;
  // True when threading is compiled out or the options asked for zero workers; false when workers
  // were requested, even if none started. Clients use it to tell a configured disable apart from
  // failed starts.
  bool threadingDisabledByConfiguration() const;
  ScheduleAwaitable schedule();              // co_await: continue on a worker.
  // Gives the calling thread a slot for the lifetime of the returned object (see Adopted
  // threads). Empty when no slot is free, with zero workers, in seeded mode, and with threading
  // compiled out. Asserts the thread is not a worker and has no live TaskScope.
  [[nodiscard]] AdoptedThread adopt();
};

class TaskScope {        // Joined synchronously (wait() or destructor) on its creating thread.
public:
  explicit TaskScope(TaskScheduler& scheduler);
  ~TaskScope();                              // Joins.
  template <typename F> void spawn(F&& work);   // From the creator or any task of this scope.
  template <typename F> bool trySpawn(F&& work); // False at a bound; caller keeps work.
  void wait();                               // Runs queued work while waiting.
  void requestStop();                        // Cooperative cancellation.
  bool stopRequested() const;
};

class AsyncTaskScope {   // Joined by a coroutine with co_await join().
public:
  explicit AsyncTaskScope(TaskScheduler& scheduler);
  ~AsyncTaskScope();                         // Asserts it was joined and its count is zero.
  template <typename F> void spawn(F&& work);
  template <typename F> bool trySpawn(F&& work);
  JoinAwaitable join();                      // co_await: resume when every spawn finished.
  void requestStop();
  bool stopRequested() const;
};

template <typename A, typename B> void Join(TaskScheduler& scheduler, A&& a, B&& b);
template <typename F>
void ParallelFor(TaskScheduler& scheduler, std::size_t begin, std::size_t end,
                 std::size_t grain, F&& body);  // body(std::size_t first, std::size_t last)

template <typename T> class Task;             // Lazily started coroutine; co_await yields T.
```

- **Two scope types.** How a scope is joined is fixed when it is constructed, because where its
  spawns may go and whether it has a watermark depend on it (below). `TaskScope` is joined on the
  thread that created it, which it asserts; `AsyncTaskScope` is joined only by `co_await join()`
  and has no synchronous wait. A coroutine that wants a synchronous scope uses `TaskScope` and
  must not suspend while it is live; if it resumes elsewhere and waits there, the creating-thread
  assertion fails.
- **Join** on a worker or an adopted thread pushes `b` to that thread's deque, runs `a` itself,
  then takes `b` back and runs it if no one stole it, as Rayon's `join` does; the work-first
  principle, so an unstolen join costs about two calls and a deque push and pop. If `b` was
  stolen, the caller waits as a scope's creator does (below). On any other thread, `Join` spawns
  `b` through the global queue, runs `a`, and then waits for `b` as a non-worker scope wait does;
  it cannot take `b` back.
- **ParallelFor.** Both partitioners use the half-open interval `[begin, end)`. Reversed bounds
  fail a release assertion before any unsigned subtraction. An empty range returns normally
  without calling the body. Zero grain becomes one before the 4096-chunk cap applies: the
  effective grain is the larger of that normalized value and `ceil((end - begin) / 4096)`.
  The body is one shared, const-invocable instance. A nonempty range too small for two full grains
  runs inline without allocating a task.
  - The adaptive partitioner offers the right half to a flat scope and continues iteratively on
    the left. The initial split budget is sized to the worker count. Each half inherits part of
    the budget, and a half taken by another thread can split afresh. A declined submission leaves
    the entire remaining interval with the submitter.
  - The comparison partitioner submits a root and bounded helpers. Each claims a chunk ordinal
    with a relaxed atomic increment. Only an in-range ordinal is converted to a start index,
    so exhausted runners cannot wrap the cursor back into the range. A final partial chunk ends
    at `end`. The scope join publishes the results for both partitioners. S6 compares them on
    W2 and W4. S6 keeps the winner and removes the losing partitioner.
  - Worker count and steal timing determine how a physical run partitions the range. Callbacks
    that compute independent per-index values and write disjoint slots reproduce the serial
    output. Callback boundaries do not define stable reduction groups. The seeded adaptive loop
    uses a fixed four-piece split budget on its constructing thread. Grain, range and capacity can
    reduce the number of pieces. Given identical inputs and admission, the boundaries repeat even
    when a seed changes their visitation order. The shared cursor instead partitions by grain.
- **Zero workers.** `spawn` runs the work inline. `trySpawn` returns false without running it, so a
  client with its own explicit work stack (0072 Part D) keeps its native stack flat at zero workers
  as it does at a bound, instead of recursing once per spawned level. `Join` runs `a` then `b`;
  `ParallelFor` runs one `body(begin, end)` for a nonempty range. This applies to a configured
  zero, failure of every requested worker start, and the compiled-out configuration. Clients use
  `schedulingWidth()` to decide whether to submit work. Ordinary inline mode reports zero; seeded
  mode reports four even though `workerCount()` is zero. A seeded `trySpawn` succeeds until the
  calling thread reaches its live-record bound.
- **Coroutines.** `co_await scheduler.schedule()` enqueues the coroutine handle and suspends; a
  worker resumes it. With zero workers, or in seeded mode, `schedule()` is ready immediately and
  the coroutine continues inline on the calling thread, the same rule every other operation
  follows at zero workers. `co_await scope.join()` on an `AsyncTaskScope` suspends until the
  scope's counter reaches zero (or does not suspend if it already has), and the last finishing
  task enqueues the awaiting coroutine's resumption. `Task<T>` is lazily started and resumes its
  awaiter by symmetric transfer, so chains of awaits do not grow the native stack. A coroutine's
  promise calls `std::abort()` from `unhandled_exception`, which cannot be reached in a
  `-fno-exceptions` build.
- **Errors and cancellation.** Work returns `void`; results and errors are written to
  caller-owned slots, or returned as `Task<ParseResult<T>>`. `requestStop()` sets a flag that
  queued tasks check before running and long tasks poll; stopped tasks still complete their scope
  accounting, so `wait()` always returns.

### Configuration

Multithreading is on by default. Two controls change that, one at run time and one at build time.

- **Runtime option.** `TaskSchedulerOptions::workerCount` sets the worker count; 0 disables
  workers, and every client then runs serially on the calling thread with identical results (the
  zero-worker rules above). Donner entry points that run a parallel client take a
  `tasks::TaskScheduler*` in their options (`svg::RendererOptions::scheduler`,
  `editor::RenderWorkerOptions::scheduler`, below); null means `DefaultTaskScheduler()`. To turn
  threading off for a whole process at run time, an embedder calls
  `ConfigureDefaultTaskScheduler({.workerCount = 0})` before first use, and the editor's render
  worker then runs inline ([Renderer threading](#renderer-threading)). The default scheduler lives
  until `ShutdownDefaultTaskScheduler()` or exit, so serial library calls do not create and join
  threads per call. Its workers take the QoS class in `workerQos`, not the class of whichever
  thread happened to create it first. Tests always pass their own scheduler, so their worker counts
  are explicit, and never use the default.
- **Build setting.** One Donner-wide setting, `//donner/base:threading`, compiles threading out of
  the scheduler and the renderer together ([Renderer threading](#renderer-threading)). It follows
  the convention of the existing renderer settings (`renderer_backend`, `filters`, `text`): a
  public `bool_flag` whose default comes from the `donner_config` repository that the `donner`
  module extension writes, with a `config_setting`, `//donner/base:threading_disabled`, that
  build rules select on.
  - Values: `true` (the default, threading compiled in) and `false`.
  - What `false` does: the scheduler API stays source-compatible, and `TaskScheduler`, both scope
    types, `Join`, `ParallelFor`, `Task<T>` and `adopt()` compile to the inline implementation.
    `workerCount()`, `schedulingWidth()` and `DefaultWorkerCount()` are 0, a seed is ignored,
    `adopt()` returns an empty object, `schedule()` and an `AsyncTaskScope` join complete without
    suspending, every client takes its serial path, and the renderer changes as listed under
    [Renderer threading](#renderer-threading). Donner's own sources also compile with
    `-fno-threadsafe-statics`, so function-local statics take no guard calls.
  - How a consumer module sets it: on the command line,
    `--@donner//donner/base:threading=false`; or in its `MODULE.bazel`, through the existing
    extension, `donner.configure(threading = False)`, which only the root module's tag sets, as
    for the other attributes. Inside this repository it is `--//donner/base:threading=false`.
  - Relation to the runtime option: compiling out wins. The runtime option is accepted and
    ignored, and the scheduler reports zero workers.
  - Where it is implemented: `//donner/base:threading_config` defines `DONNER_THREADING_DISABLED`
    for every library that depends on it when the setting is false, and
    `donner/base/ThreadingConfig.h` turns that and the Emscripten rule below into
    `DONNER_THREADING_ENABLED`. The scheduler's public headers define the inline implementation
    when it is 0; the threaded sources compile to nothing, and the scheduler's dependency on its
    parker pool, the only one that parks a thread that is not a worker, is dropped.
  - Emscripten without pthreads: one macro, `DONNER_THREADING_ENABLED`, is false when the
    setting is `false` or when an Emscripten build lacks `__EMSCRIPTEN_PTHREADS__`. The scheduler,
    the Donner lock type and the once flag all key on it, so every existing downstream non-pthread
    Emscripten consumer keeps building with no change and no error, and gets the inline scheduler
    and no-op locks. Only `-fno-threadsafe-statics`, a compiler flag, needs the setting itself;
    such a consumer keeps Emscripten's guard calls, which are stubs without pthreads, unless it
    sets `threading = False`.
  - The shipped plain Wasm module sets the flag itself: `//donner/svg/renderer/wasm:donner_wasm`
    builds its binary through a target-level transition to `threading = false`, so it gets the
    full compiled-out form, including `-fno-threadsafe-statics`. The flag is not set in
    `.bazelrc`: the Wasm builds are configured by `common:wasm` flags, and `common:editor-wasm`
    inherits them through `--config=wasm-geode`, so `threading=false` there would also compile
    threading out of the threaded editor. The editor's Wasm module keeps the default.
  - Targets that cannot work with the flag off are marked incompatible with
    `//donner/base:threading_disabled` through `target_compatible_with`, so a broad build skips
    them instead of failing: native Geode (Metal and Vulkan call back on driver threads) and so
    the editor built with Geode. The editor built with tiny-skia stays buildable, with an inline
    render worker.
  - CMake: the Bazel-to-CMake generator, which today maps `DONNER_TEXT`, `DONNER_TEXT_FULL` and
    `DONNER_FILTERS` and has no thread handling, gains `option(DONNER_THREADING ... ON)` and links
    `Threads::Threads` only when it is on. The CMake mirror builds the libraries only, which is
    what the setting covers.
  - CI: the default build runs threaded. One test variant, a configuration transition in the
    single native Bazel invocation, builds and tests with threading compiled out; the native
    symbol check of S8 applies the same setting through its own transition. The setting is in `CARRIED_VARIANT_SETTINGS` in
    `build_defs/variant_settings.bzl`, the variant settings that the variant-neutral configuration
    keeps instead of resetting, because a define that reaches public headers cannot be reset at
    library compile edges without opting out every dependent library. Libraries still share
    their compiles across the other product variants, once for each value of the setting.
    `build_defs/check_variant_transitions.py` fails when a carried setting is also reset or no
    `variant_transition` writes it. The Wasm half does not run there: the plain module needs
    the `common:wasm` flags (`enable_wasm`, `renderer_backend=tiny_skia`, `text=false`), which only
    `--config=wasm` sets, so the existing Wasm CI job, which builds with `--config=wasm`, runs the
    symbol check on the module it ships. The W6 compiled-out benchmark binary is built through the
    native transition, so the peer benchmarks still build in one invocation.
- **Defaults per shipped target.**
  - Library: `DefaultWorkerCount()` workers in the default scheduler, created on first use.
  - `donner-cli`: the default scheduler, with a `--threads <n>` option from 0 to 64 (`0`
    serial); a count above 64, negative or not an integer is rejected.
  - Editor, native: `DefaultWorkerCount()` minus one, at least 1, because the UI thread also
    runs; the render worker is a dedicated thread, not counted, and adopts a slot for the style
    pass. An editor setting changes the count.
  - Editor, threaded Wasm: 2 workers (raising `PTHREAD_POOL_SIZE` from 2 to 4), dropping to the
    workers that started; see [WebAssembly](#webassembly).
  - Renderer Wasm without pthreads: `threading = false` through its own transition, 0 workers.

The scheduler's tests run in both modes: every scheduler test at 0, 1 and 4 workers and in
seeded mode in the default build. The tests of the public API (`scheduler_api_tests` and
`default_task_scheduler_tests`) run again in the compiled-out variant, where every mode runs at
zero workers and the tests assert `workerCount() == 0` whatever the options asked for, with the
same results. The tests that reach the threaded scheduler's internals (the sleep and wake
protocol, scopes on workers, adoption, worker stacks and policy, and the parker pool) use
`scheduler_test_utils`, which is incompatible with the compiled-out setting, so a broad build with
threading compiled out skips them, as it skips the style pass's `style_parallel_tests`; the cases
of `css_cascade_renderer_options_tests` that assert scheduled work skip themselves, so its
compiled-out variant builds and links it with every current case skipped. The deque, parker and
record-pool tests do not depend on the setting and run in both. The renderer's options tests
(`renderer_options_tests`) and the CLI's `--threads` tests (`donner_svg_tool_threads_tests`) also
run in the compiled-out variant, where every option renders serially with the same pixels.
`//donner/base:threading_default_test` fails when the shipped default (threading compiled in, in
Bazel and in the generated CMake build) changes without it. Each compiled-out variant also has a
macOS form, `ci_darwin_ci_no_threads_<test>`. Each client's differential tests compare serial and
threaded output in the default build and run serially in the compiled-out variant.

### Renderer Threading

The same build setting and the same runtime configuration govern the renderer. This section is
the recommended design; the decisions it leaves to the maintainer are under
[Open Questions](#open-questions). The maintainer has decided that the tiny-skia backend stays
single threaded inside and that the renderer's multithreading is focused on Geode.

**`svg::Renderer` stays synchronous.** It keeps its contract: one thread at a time, everything on
the calling thread. Its sole constructor takes `svg::RendererOptions` with no legacy overloads:
`verbose`, an optional `geodeDevice` (unset leases a headless
device, a null pointer gives a renderer that draws nothing), `tasks::TaskScheduler* scheduler`
(null means `DefaultTaskScheduler()`) and `RendererThreading threading`. `Serial` uses no scheduler
and does not create the default one; combining it with a scheduler fails a release assertion. A
separate value, rather than a sentinel pointer, keeps null meaning the default and lets a caller
ask for serial rendering without constructing a scheduler. With threading compiled out every
option is accepted and preparation is serial, without linking the scheduled style pass. The public
renderer defaults to the default scheduler; a backend constructed directly uses only the scheduler
it is given. `RendererTinySkia` has the same options constructor and prepares serially unless
handed a scheduler (`donner-cli` passes it the default scheduler); `RendererGeode` constructed
directly prepares serially. The threaded WebAssembly editor's foreground `RenderWorker` renderer
uses the editor's explicit scheduler (`EditorShell::taskScheduler_`), while native editor renderers
and offscreen thumbnail renderers pass `Serial` unless given a scheduler. Given workers, the Geode backend may spread CPU-only
prepare work inside one `draw` over the scheduler: the static, pure
`GeodePathEncoder::encode(const Path&, FillRule, double, Limits)`, `Path::strokeToFill` and clip
encodes. Tasks take `const` inputs captured before the fork and return values; the owning thread
joins them, then does every cache insertion, budget charge, slot allocation, buffer write, command
recording and submission in one ordered stream. That keeps the ordering invariant 0061 records as
"Do not parallelize Geode command encoding" (parameter buffers written ahead of the draws in one
submit, so the last write to a slot wins for every draw). The fan-out itself is Candidate client 1
below, and its design belongs with 0061. With zero workers or threading compiled out, the prepare
work runs inline in the same order. No public renderer API changes behavior.

**The editor's render worker stays a dedicated thread.** `editor::RenderWorker`
(`donner/editor/RenderWorker.{h,cc}`) is the editor's render pipeline, not
a wrapper around `svg::Renderer`: it owns the compositor, drag previews, overlay capture, tile
publication, a thumbnail lane, compositor warmup and GPU idle maintenance. It takes a
`RenderWorkerOptions`, which holds its start mode (`Immediate`, or `Deferred` until an explicit
`start()`, which the browser editor uses) and in this design also a `RenderThreadMode` and a
scheduler. It is not a scheduler task and not counted in `workerCount()`, because:

- it owns a GPU device used from one thread at a time, which in the browser is pinned to the
  thread that created it (`docs/gpu_runtime.md`); on Emscripten its worker loop builds its own
  `svg::Renderer` for that reason;
- it holds `DocumentWriteAccess` for a whole render, which tasks may never acquire;
- it blocks in browser GPU-owner dispatch and can suspend through Asyncify, which tasks may not;
- it runs for a whole frame, cancellable only at compositor safe points;
- its waits must never pick up another client's task while it holds the document guard;
- it keeps compositor and device state across frames.

It is a client of the scheduler from outside: it adopts a slot when it starts, so the passes it
forks (the style pass, the Geode prefetch) run their first task on it, and it spawns and waits as
a non-worker when no slot is available.

**Inline mode.** `RenderThreadMode` is `Dedicated` or `Inline`. Both run one iteration function,
extracted from today's worker loop. `Inline` is forced when threading is compiled out and is
selected when threading is disabled at run time by configuration, which `RenderWorker` reads from
its scheduler's `threadingDisabledByConfiguration()` at construction (an explicit
`RenderWorkerOptions::mode` overrides it). Zero workers for any other
reason (workers that failed to start, for example in the threaded editor Wasm build) leaves the
render worker `Dedicated`: it is still a thread and still works, and its forks run inline. In the
threaded editor Wasm build the render worker is always `Dedicated`, even when threading is
disabled at run time, until the open question on `Inline` there is settled. In `Inline` mode
`requestRender` runs the foreground iteration on the caller's thread before it returns and stages
the result for `pollResult`; `isBusy()` is false whenever control is with the caller; the
thumbnail and warmup lanes run in bounded slices from a new `runIdleWork(budget)`, which still
polls the cancellation token between slices; supersede and `cancelInFlight` have nothing to
act on, and `cancelledRenderCount()` stays 0. The document stays in
`ThreadingMode::SingleThreaded`, since the guard is taken and released on the caller's thread. The
cost of disabling threads is that the UI thread is blocked for a whole render. This changes
`RenderWorker`'s public behavior in that mode (requests complete synchronously), which is the one
asynchronous-by-contract renderer API in the tree; it is flagged as a decision under Open
Questions. No API in `donner/svg/renderer` is asynchronous by contract.

**Inventory, and what `threading = false` does.** Read from the tree at `origin/main`:

| Site | Today | With threading compiled out |
| ---- | ----- | --------------------------- |
| Scheduler | workers; mutexes on the default scheduler and the coroutine frame pool | inline implementation; the mutexes are the Donner lock type |
| `RenderWorker` `std::thread` | render worker | `RenderWorker` in `Inline`; no thread compiled |
| `EditorShell` `std::async` | detached style-source annotation parse | runs inline at the request point |
| `DocumentState` | `ConcurrentDom` reader and writer gate (two mutexes and a condition variable); the mutation-log mutex | the mutexes are the Donner lock type; the condition variable is removed; selecting `ConcurrentDom` fails a release assertion |
| `SystemFontProvider` | `std::call_once` (`pthread_once` on libstdc++) | `donner::CallOnce`, a plain flag |
| `PackagedResource`, `SubDocumentAdmission`, `CatalogEncodedFontStore` | mutexes on process-wide state | the Donner lock type, a no-op |
| `DocumentResourceFamilyBudget`, the style pass's worker registry in `StyleSystem` | mutexes on per-document and per-pass state | the Donner lock type, a no-op |
| Function-local statics | guard calls | none (`-fno-threadsafe-statics`) |
| Relaxed counters, `thread_local` roles, `CompositorController` cancel flag | atomics without wait | unchanged |
| Geode common: `RendererGeode` texture-pool registry, `HeadlessDevicePool`, `GeodeFilterEngine`, `GeodeHandleRetirement`, `GeodeDevice` (a mutex and a `timed_mutex`); `gpu/DeviceLost`, `gpu/TextureExport.h`, `gpu/shader/LinkedProjection.cc` | mutexes | incompatible: Geode always builds with threads |
| Browser GPU bridge: `BrowserGpuOwner` (futex wait and wake, `pthread_self`; partly under `__EMSCRIPTEN_PTHREADS__` today), `EmscriptenBrowserBridge` and `BrowserShareReleaseQueue` mutexes | GPU-owner dispatch | incompatible: Geode always builds with threads |
| `GeodeWgpuAdapterDevice` | condition variable for completion callbacks | native Geode: incompatible |
| Metal | completion handlers on a queue Metal creates | incompatible: the driver owns that thread |
| Vulkan: `VulkanDevice` (debug messenger "may invoke the callback from any thread", queue and execution mutexes), `VulkanResourceState`, `VulkanSwapchain`, `VulkanQueueProgress` | mutexes, driver callbacks | incompatible: the driver owns that thread |
| Editor Wasm: `PROXY_TO_PTHREAD`, GPU-owner pthread, proxy queues | browser architecture | no threadless editor Wasm build (not a goal now) |
| Wasm owner-wait and abort probes (`pthread_create`, `std::thread`) | test probes | not in compiled-out targets |
| `EditorShell` catalog font wake target | a mutex (`catalogFontWakeTarget_->mutex`) | unchanged; the editor is not in the symbol check |
| `NativeMenuMac.h` | `pendingMutex_` (native macOS editor) | unchanged; the editor is not in the symbol check |

The Donner lock type is `donner::Mutex` in `donner/base/Mutex.h`: `std::mutex` with threading
compiled in, and with it compiled out a lock that does nothing, constant-initialized and trivially
destructible, so a function-local static one needs no guard. The same header gives
`donner::OnceFlag` and `donner::CallOnce`, `std::call_once` or a plain flag.
`//donner/base:mutex_tests` runs in both builds and under ThreadSanitizer. A lock that does
nothing is correct only while no Donner code starts a thread: with threading compiled out,
`RenderWorker` runs in `Inline` mode and `EditorShell` runs its style-source annotation parse
inline, so the software editor builds and runs without starting threads while Geode targets stay
incompatible with `//donner/base:threading_disabled`.

With threading compiled out, the threading library dependency is gone from the scheduler, the
library's caches, `DocumentState` and the render worker. A symbol check verifies it, scoped to
Donner's own object files. `threading_symbol_check_test` (`build_defs/threading_symbol_check.bzl`)
builds its target with threading compiled out and unoptimized, through its own configuration
transition, so no call is inlined and each reference stays in the function that makes it. An aspect
over the target follows `deps` and `implementation_deps` and collects the static libraries of the
C++ libraries whose labels are in this repository's `//donner/...` packages (`donner_cc_library` and
the perf-sensitive libraries alike). Libraries of external repositories, of `//third_party` and of
the toolchain's standard and runtime libraries are not collected, so what they link is outside the
check; the full-text tier's HarfBuzz, for example, is built with thread support. The check lists
each collected object's undefined symbols, and the functions it defines that create a thread, with
the C++ toolchain's `nm`, attributes each forbidden one to the function that references it with the
toolchain's `objdump`, and fails with the library, object, function and symbol of each reference
outside the allow list. `//donner:threading_symbol_check_test` runs it on `@donner//:donner` in its
default configuration (tiny-skia, base text, filters) on Linux and macOS, and
`//donner/svg/renderer/wasm:threading_symbol_check_test` on the shipped plain Wasm module in the
Wasm CI job. No collected object may reference `pthread_create`, `pthread_once`, `pthread_cond_*`,
`pthread_mutex_*`, `std::thread`, `std::jthread`, `std::async` and its shared states,
`std::condition_variable`, `std::mutex` and the other standard mutex types, `std::call_once`,
`__cxa_guard_acquire`, `__cxa_guard_release` and `__cxa_guard_abort`, the standard libraries' atomic
wait and notify entry points, or `emscripten_futex_wait` and `emscripten_futex_wake`. A demangled
name that mentions one of the standard types anywhere matches, so a standard template instance such
as `std::lock_guard<std::mutex>` is forbidden too, and its references are reported at the Donner
function that uses it. A thread-creating template instance, such as a `std::async` instance, counts
even when the object references no undefined thread symbol of its own. Thread creation
(`pthread_create`, `std::thread`, `std::jthread`, `std::async`) is never allowed: the check rejects
an allow list that names one of those rules and reports every such reference. The allow list,
`donner/threading_symbol_allowlist.json`, is empty: `DocumentState`'s locks were converted with
`Inline` mode, and `//donner:threading_symbol_allowlist_test` fails if the list gains any entry.
The editor is not in the check: even built with tiny-skia it needs the
full text tier and links GLFW, both of which keep threads, and two of its own UI mutexes (listed
above) stay. With threading off it is checked by its tests, the render worker running `Inline`.
Milestone S8 lands this with the scheduler's first release. Geode (native and browser) always
builds with threads and is incompatible with `threading = false`.

### Internals

**Terms.** A *worker* is a thread the scheduler created. A worker is *awake* when its state word
(below) says awake; `awake` is the count of those. An *adopted thread* is a thread that is not a
worker and holds a slot from `adopt()`; it has a deque and a parker, no state word, and the word
awake does not apply to it. A *non-worker* is any other thread. A *task* is a spawned closure in a
task record, or a coroutine resumption; it is *queued* while it is on a deque or in the global
queue, and *started* once a thread begins running it.

- **Deques.** Each worker and each adoptable slot owns a Chase-Lev deque with signed 64-bit
  logical indices that are never wrapped or reset (the top only grows; the bottom grows on a push
  and shrinks on a take; the array slot is the index modulo the capacity), so watermarks stay
  comparable for the life of the scheduler: the owner pushes and pops
  at the bottom, thieves take from the top, and the last element is claimed by a compare-and-swap
  on the top index. The memory orders are the C11 ones of Le et al.'s Figure 1 (relaxed and
  release-acquire accesses, sequentially consistent fences in `take` and `steal`, sequentially
  consistent compare-and-swap), whose ARM counterpart they prove correct, not a port of the
  original pseudo-code; slots are relaxed atomics so a thief's read of a slot the owner is
  rewriting is not a data race. Each deque is a fixed ring of `dequeCapacity` entries (a power of
  two; 4,096 by default, 1,024 in the editor Wasm build), allocated once and never resized, as in
  Filament's `WorkStealingDequeue`. When a push of a task record would exceed it, `spawn` runs the
  task inline and `trySpawn` returns false. A push racing a steal can see the deque as full and
  fail early, because its fullness check reads a top index the thief is advancing; that is
  correct, since `spawn` then runs the task inline. A resumption that finds its deque full goes to
  the global queue instead, since it cannot run inline. There is no growth path and so no old array
  a thief could still be reading. The production form is the Le et al. one. Builds with
  ThreadSanitizer compile the deque with every index access sequentially consistent and no fences
  (Filament's deque uses sequentially consistent indices over a plain item array), because the
  repository's ThreadSanitizer does not model standalone fences: on the Le et al. form it reports a
  race on entry contents that the release fence publishes. So the sequentially consistent form is
  the one ThreadSanitizer checks, and the Le et al. form is checked by
  `//donner/base/tasks:deque_tests` in the native CI lanes (see
  [Testing and Validation](#testing-and-validation)).
- **Global queue.** One intrusive first-in, first-out list linked through the task records (and,
  for coroutine resumptions, through the awaiter in the suspended frame), protected by a mutex, so
  pushing needs no allocation and there is no ABA or reclamation question: an entry is owned by
  the queue from push to pop, and its record or frame cannot be freed while it is linked. Beside
  the list is `globalQueued`, a count changed under the mutex with sequentially consistent
  read-modify-writes, which the sleep and publish handshake reads without the mutex. The queue is
  off the fast path: it receives spawns from non-workers, coroutine resumptions enqueued by
  non-workers and adopted threads, resumptions that find a full deque, and drains. There are no
  per-scope queues: a queue that belongs to a scope would expose the scope's memory to idle workers
  looking for work while the scope's creator completes and destroys it.

  **Fairness.** The *outside sources* are the global queue and each adopted slot's deque, each
  counted separately: `N = 1 + adoptableThreads` sources in a fixed cyclic order. Each worker
  keeps one cursor into that order, used both by its periodic outside take and at the start of
  each of its steal rounds. Either one scans the sources cyclically from the cursor, takes from
  the first non-empty one (an adopted-deque steal that loses its compare-and-swap retries on that
  source before moving on), and then sets the cursor to the source after the one it served; a
  scan that finds every source empty leaves the cursor where it was. A worker with work on its own
  deque makes one periodic outside take after every 61 tasks it runs from its deque. The check is
  made only where a worker may already take outside work, in its idle loop and in rule 3 within
  its margin; it is not made while a worker runs rule-1 entries of a scope it waits on, nor past
  its margin, so it never adds stack depth past the margin or runs another client's task inside a
  wait where helping would not.

  The bound that follows: while a source stays non-empty, every scan from that worker stops at it
  or at a source before it in cyclic order from the cursor, and every scan that serves another
  source moves the cursor at least one step closer to it without passing it, so the source is
  served within `N` consecutive scans by that worker. A worker that keeps making its periodic
  checks therefore serves every outside source at least once every `61 * N` tasks it runs from
  its own deque (122 with the default single adoptable slot), whatever traffic the other sources
  carry, and its steal rounds serve every source within `N` consecutive rounds that find work. An
  entry waits only behind the entries that leave its source before it: the global entries ahead
  of it (first in, first out), or the entries older than it on its adopted deque (steals take the
  oldest first). So an entry of any outside source is taken within a bounded number of tasks while
  some worker keeps making its checks or its steal rounds. That is a bound in tasks, not in time.
  It covers outside sources only. Entries on a worker's own deque have no bound under sustained
  traffic: the owner pops newest first, thieves try every outside source before any worker
  deque, and a thief picks among worker deques from a random offset, so an old entry deep in a
  busy worker's deque leaves only when the owner reaches it or a thief happens to take it, as in
  every work-stealing scheduler.
- **Task storage and bounds.** A spawned closure is stored in a fixed-size task record, so small
  tasks never call `malloc`. A record occupies 128 bytes: the intrusive list link and work kind,
  allocating pool, scope metadata, call function, and 64 bytes of inline closure storage. The kind
  distinguishes an ordinary record from a coroutine resumption in the same queue. A closure that
  is larger or aligned beyond `max_align_t` moves into a heap block owned by its record. Records
  come from a pool per
  *creator*: each worker and adoptable slot has its own pool of at most `maxTasksPerCreator` live
  records, and every other thread shares one pool of at most `maxExternalTasks`, allocated and
  freed under the global queue's mutex, which each call takes as proof (a lock of another mutex, or
  none, fails a release assertion). A pool creates records only on demand, never more than its
  bound, and recycles them. The creator allocates, and frees the records it ran itself, with no
  atomic operation. A thief returns a record it ran to the creator's lock-free return stack
  (multi-producer, single-consumer): it links the record to the head it read and publishes it with
  a compare-and-swap. The owner takes the whole stack with one exchange when its free list runs
  empty and moves it to the free list. Because nothing pops single entries, a head that is taken,
  reused and returned again while another return still holds it cannot corrupt that return: its
  compare-and-swap succeeds only if the record is the head again, and it then links to the record as
  it stands. The owner counts live records with a plain counter it alone changes, so a returned
  record counts as live until the owner's next take. When a creator's free list and return stack
  are empty and `maxTasksPerCreator` records are live, allocation fails, and `spawn` runs inline and
  `trySpawn` returns false. While a record is free, everything after its link is poisoned in
  AddressSanitizer builds, so a thread that touches a record after returning it fails there.
  The bound is on records wherever they are queued, so a drain, which moves records to the global
  queue, does not let a creator exceed it. Live task records in the whole scheduler are therefore
  at most `(workerCount() + adoptableThreads) * maxTasksPerCreator + maxExternalTasks`, a number
  known at construction. Coroutine frames allocate through a per-scheduler frame pool via the
  promise's `operator new` and are returned the same way; the pool keeps at most a configured
  number of free bytes, so the bound limits retained memory, not live coroutines, which their
  clients bound.
- **Where spawned tasks go.** A spawn from a worker goes onto that worker's own deque, whether it
  comes from a scope's creator or from one of the scope's tasks (a flat spawn), so a tree traversal
  gets ordinary deque-to-deque work stealing. An adopted caller publishes to its own deque,
  except for a younger asynchronous scope submitted while a synchronous scope is live: that
  record goes to the global queue and still counts against the adopted slot's pool. An ordinary
  non-worker submits to the global queue. A worker queues a coroutine resumption on its own deque
  or in the global queue if the deque is full. Other finishers use the global queue, so an adopted
  deque never holds another client's resumption. A synchronous scope supplies the counter,
  creator's parker and stop flag.
  The taker checks the flag before calling the closure. An asynchronous scope supplies its counter
  and completion receiver. Each finisher copies the data it needs before returning the record to
  its pool. Clients submit through `TaskScope` or `AsyncTaskScope`; tests also reach the private
  submission functions through a peer. `trySpawn` leaves the closure with the caller when the
  spawning thread's record pool is at its bound or, on a worker, when its deque is full; the deque's
  owner-only `full()` decides that before the closure moves, since only the owner pushes and a thief
  only frees slots. Each sleep, publish and shutdown step calls an optional test seam,
  `SchedulerTestHooks`, given at construction, where tests hold or delay a thread; production
  schedulers pass none.
- **Scopes record their creator.** A `TaskScope` records, when it is constructed, its creating
  thread, that thread's parker (a worker's, an adopted slot's, or a `ParkerPool` slot) and, on a
  worker or adopted thread, the deque and its bottom index (the watermark). Its waits use exactly
  those. Because the record must stay true while the scope lives, `adopt()` and the release of an
  `AdoptedThread` assert that the thread has no live `TaskScope` (a thread-local count), and the
  scheduler's destructor asserts that no `AdoptedThread` is live. A creator must join its nested
  synchronous scopes in last-in, first-out order. An adopted creator must submit synchronous
  work to its innermost scope. A submission to an outer scope, synchronous or asynchronous,
  fails a release assertion before checking deque or record capacity, including on the inline
  fallback path. A younger asynchronous scope remains eligible. When submitting through an
  adopted slot, its record goes to the global queue and a full pool retains the inline fallback.
  The scope-order check follows the caller across schedulers, including ordinary, inline and
  seeded schedulers on which the caller holds no slot. Scopes created during adoption record a
  non-reused thread generation and creation ordinal; the check never dereferences a retired slot. An `AsyncTaskScope` has
  no watermark and no parker. Its creator can suspend and its completion queues a resumption.
- **Waiting.** A creator that waits on a `TaskScope` applies, in order:

  1. If its deque holds an entry above the scope's watermark, pop and run it.
  2. If the scope's counter, read with acquire ordering so the creator sees its tasks' results,
     is zero, return.
  3. Otherwise, on a worker, help: take a task from the global queue or steal one, while the stack
     has more than the margin left. When it is past the margin, or finds nothing, it tries to sleep
     with the protocol below, which keeps it awake if it is the last awake worker and work is
     queued; it then takes queued work even past the margin. An adopted thread or a non-worker
     does not help: it sleeps on the scope's parker.

  A worker never runs a deque entry below its innermost live watermark; those entries leave only
  by being stolen from the top or by the drain step before a sleep. An idle worker runs its own
  deque, then makes steal rounds (the global queue and adopted deques, then other workers, as
  below), for `idleSpinRounds` rounds before it tries to sleep.

  A steal round first scans every outside source from the worker's cursor (see Fairness above),
  so no outside source, however busy, can shadow another. If none has work, it then probes every
  other worker exactly once, starting at an offset chosen by a per-worker
  generator seeded from the worker index (a minimal-standard linear congruential or xorshift
  generator, never `std::random_device`, with a multiply-shift range reduction) and going round
  in index order. A round that finds nothing has looked at every queue once, so a worker woken
  for work it was meant to find cannot miss it by bad luck. The seeded offset also makes victim
  sequences reproducible per worker.
- **Sleeping.** Every worker sleeps on its own parker (below), whether it is idle or a waiting
  creator. Its state is awake, awake with a reserved search credit, asleep shallow (idle or within
  its help margin), or asleep deep (past its margin). Both awake states count toward `awake`.
  A mandatory waker uses a sequentially consistent compare-and-swap on the state. A failed swap
  still advances the parker so that a sleeper registering its waiting bit cannot lose a wake.
  An optional recruiter can claim only a shallow sleeper, and advances its parker only on success.
  An owner leaving sleep exchanges its own state to awake. Exactly the thread that changes an
  asleep state to an awake state increments `awake`. An owner that sees a reserved credit takes
  responsibility for that credit without a second increment of either count. *Queued work is visible*
  means `globalQueued > 0` or some adopted slot's deque has bottom greater than top, each read
  with a sequentially consistent load. To sleep, a worker:

  1. drains its own deque into the global queue, removing entries with the owner's Chase-Lev
     `take` (including its compare-and-swap on the last element), never by reading the array;
  2. sets the waiting bit in its parker word with a sequentially consistent `fetch_or`, which
     returns the old word `w`; the value it will wait on is `w | waitingBit`;
  3. stores asleep shallow or asleep deep in its state word with a sequentially consistent store
     and decrements `awake` with a sequentially consistent read-modify-write. No standalone fence
     is used: these and the publishers' and destructor's sequentially consistent operations below
     are the two halves of each store-load pairing (the form Filament's JobSystem uses), which
     ThreadSanitizer models as ordinary atomics;
  4. re-checks: every worker checks the stop flag (a sequentially consistent load), a waiting
     creator re-checks rules 1 and 2, and every worker checks whether queued work is visible. An
     idle worker that sees the stop flag wakes itself with the swap rule and exits. If its scope
     completed, or if queued work is visible and it is not past its margin, it wakes itself (the
     exchange on its own state word, incrementing `awake` only if it was asleep) and goes back to
     work. If queued work is visible, it is past its margin and it was the last awake worker (the
     decrement returned 1 or less, so that a transiently low count errs toward staying awake), it
     first hands the work off: it looks for a worker asleep shallow and wakes it with the swap rule.
     If the swap succeeds, the woken worker is counted awake and will take the work from its shallow
     stack; if it fails, the worker was already woken and counted by another thread. Either way an
     awake worker exists that will re-check before it next sleeps, and this worker continues to step
     5. Only when no worker is asleep shallow does it wake itself and run the work past its margin.
     A shallow worker that withdrew its search credit and would otherwise park first makes
     one more bounded round of actual steals from peer deques. It does this after marking itself
     asleep and decrementing `awake`. If a producer queued work while the worker was finishing
     its initial scan, the worker can claim it in this recheck. A successful claim wakes the
     worker before dispatch. An empty round parks without recruiting a replacement.
  5. otherwise waits on its parker for a change from `w | waitingBit`, with the wait's loads
     sequentially consistent (so acquire). Whenever that wait returns,
     for any reason (a change, a change that happened before the wait began, or a spurious
     return), the worker first exchanges its state to awake, incrementing
     `awake` only if it changed an asleep state. It then clears its waiting bit, as on every path
     out of steps 4 and 5. A waiting creator goes back to
     rules 1 to 3, an idle worker exits if the stop flag is set and otherwise looks for work, and
     either one that finds nothing sleeps again from step 1.

  The shallow peer recheck in step 4 can claim a record while its worker is counted asleep.
  It restores the awake state before dispatching the record. Every task body therefore runs
  on a worker counted awake or on a submitting or adopted thread. Without the self-wake on leaving
  step 5 that fails: a waker whose swap failed because the worker had not yet reached step 3 still
  changes the parker, the worker then stores asleep and decrements, its wait returns at once, and
  it would run on counted asleep and decrement again at its next sleep.

  `awake` is a signed count. The transitions that change either side of it are exactly these: a
  worker storing an asleep value in its own state word in step 3, followed by its one decrement;
  and a successful swap from asleep to awake on some worker's word, followed by one increment by
  the thread that won the swap. A failed swap changes neither side. Workers start awake with
  `awake` equal to the worker count. So `awake` equals the number of workers whose state word is
  awake, except for transitions in flight, each of which is one store or swap followed by its
  single matching decrement or increment. That clause allows a transiently negative count: a
  publisher can win the swap on a worker and be delayed before its increment while the worker,
  woken by another waker's parker change, fails its own swap, finds nothing and decrements again.
  So the equality is asserted only at quiescence: the destructor, after joining every worker,
  asserts it, and the scheduler tests assert it at their quiescent points.

  **Publishing.** Two kinds of push must publish: a push to the global queue (under its mutex,
  ending with the sequentially consistent increment of `globalQueued`), and a push by an adopted
  thread to its own deque (the Chase-Lev push with its bottom-index store made sequentially
  consistent). After either, the publisher reads `awake` with a sequentially consistent load. If
  no worker is awake, tested as `awake <= 0` so that a count driven below zero by a defect still
  leads to a wake rather than to silence, it picks an asleep worker, preferring one asleep shallow,
  switches its state to awake with a compare-and-swap, increments `awake` if its swap succeeded,
  and changes that worker's parker, notifying it if the waiting bit was set. The sleeper's step 3
  decrement and step 4 visibility reads, and the publisher's push and its read of `awake`, are all
  sequentially consistent, so they fall in one total order and at least one sees the other: either
  the sleeper sees the queued work in step 4, or the publisher sees `awake` at zero and wakes
  someone. The thread whose swap succeeds increments `awake` before it changes the woken worker's
  parker, so the count is never low while a woken worker is still starting, and never counts one
  wake twice. The hand-off keeps this: the deep worker's own decrement happened before it wakes
  the shallow worker, and the shallow worker is counted awake by the successful swap before the
  deep worker waits; in the window between the two, a concurrent publisher reads `awake` as zero
  and wakes another worker, which only adds parallelism. If the shallow worker was waking itself
  at the same moment, exactly one of the two swaps succeeds and only that one counts it.

  On native platforms a parker wait is `std::atomic::wait` on the parker word. In a threaded
  Emscripten build (`__EMSCRIPTEN_PTHREADS__`) it is not: that toolchain's `std::atomic::wait`
  polls with a timed backoff and its notify does nothing, so the parker's platform policy there
  calls `emscripten_futex_wait` and `emscripten_futex_wake` on its 32-bit word directly; words of
  other widths, which only tests use, keep the polling wait. The editor build wraps
  `emscripten_futex_wait` (`-Wl,--wrap=emscripten_futex_wait`) for the GPU-owning application
  pthread; the wrapper passes every other thread straight to the real futex wait, so scheduler
  workers sleep through `Atomics.wait`, which is permitted on workers. Milestone S5 tests that
  branch.
- **Local pushes and the parallelism wake.** The owner of a local deque remains responsible for
  running or draining what it pushes. A local closure or coroutine publication can also recruit
  a thief. If there are sleepers and the relaxed search count is zero, a producer tries to reserve
  the first search credit with a zero-to-one compare-and-swap. A recruiter transfers a counted
  credit only by changing a particular shallow sleeper to awake-with-credit. A deep waiter
  cannot help and is never a target of this hint. A mandatory or redundant wake of the same
  worker preserves its credit. Failure to recruit returns the provisional credit.
  - A worker enrolls only once across consecutive empty probes. When a search succeeds, the last
    searcher retains its credit while choosing its successor, or retires the credit if none can
    use it. Otherwise it decrements the shared count. A successful local push cannot start a
    second chain while the first credit is in flight. This bounds recruitment during a burst;
    disjoint bursts can recruit anew after the earlier chain retires.
  - Sleep entry and shutdown withdraw an enrollment once. An owner returning to its caller from
    a completed wait also retires any transferred credit. Every retiring shallow searcher scans
    peer deques once after publishing its sleep state: another counted credit can be in flight
    and disappear without a worker searching. A failed scan parks without waking a successor.
    These relaxed hints
    improve parallelism without supplying a correctness barrier for publishing the task.
  - `//donner/base/tasks:parallelism_wake_tests` holds the first recruit while a producer
    enqueues 64 children and requires exactly one producer wake, exercises a deep waiter
    alongside a local fork, and holds the last searcher across a local push. Owner-side
    enrollment and retirement calls explicitly check the counts 0, 1, 1, 0, 0 before shutdown.
- **The invariant.** *Whenever a task is queued, at least one worker is awake.*
  - On a worker's deque: only its owner pushes there, the owner is awake when it pushes, and it
    drains its deque before its state can say asleep.
  - In the global queue or on an adopted thread's deque: every such push publishes, and the
    publish pairing gives either a worker that sees the work before it sleeps or a publisher that
    wakes a worker. No assumption about the adopted thread is needed: it may block outside the
    scheduler, return to its caller or sleep, and its entries are still covered.
  - An awake worker always makes progress: it runs a task, pops one by rule 1, steals, or tries to
    sleep; it cannot sleep while it is the last awake worker and queued work is visible, and a
    steal round looks at every queue. So queued work always has a runner, and the margin decides
    only which worker runs it.
  - The parallelism wake is not part of this argument, so missing or skipping it cannot leave work
    without a runner.
- **Termination.** For a program with finitely many tasks, every task finishes. The unit of the
  argument is a *segment*: a spawned closure from its start to its return, or one stretch of a
  coroutine from a resumption (or its first start) to its next suspension or completion. Each
  segment has its own start time, the moment a thread begins running it; a coroutine resumed three
  times is four segments.

  First, every queued segment starts. By the invariant some worker is awake while anything is
  queued. Every awake worker is, at any moment, either running finite segment code between
  scheduler calls, or inside a scheduler loop (its idle loop, or a `TaskScope` wait applying rules
  1 to 3). In its idle loop it takes visible work or sleeps. In a wait it pops its own entries
  (rule 1), returns (rule 2), or helps within its margin (rule 3); past its margin it tries to
  sleep, and the last-awake rule keeps the last awake worker taking visible work even past its
  margin. An entry below a waiting worker's watermark is stolen, or drained to the global queue
  when that worker sleeps. With finitely many segments, each of these steps makes progress, so
  each queued segment is eventually started.

  Second, a running segment can be held up only by two kinds of edge, and both point to segments
  that started later. A wait inside a segment waits for tasks of its scope, which that segment or
  its scope's tasks spawned after it started. A segment stacked on top of a waiting segment, by
  rule 1 or by helping (including a resumption run by rule 1), started after the segment it is
  stacked on, because it started on that stack while the lower one was already waiting. An
  `AsyncTaskScope` join is not an edge: the coroutine has suspended, ending its segment, and its
  resumption is a new segment enqueued only after the scope's tasks finished. Suppose some started
  segment never finishes, and take the one with the latest start time. Every segment it depends on
  through either edge started later, so it finished; the scope's last finisher changed the recorded
  parker; so its waits return, the segments above it have returned, and its own code is finite. It
  finishes, a contradiction; and each resumption a finisher enqueues starts by the first part.
  Waits made by an adopted thread's or a non-worker's own code are not segments; each returns once
  its scope's segments have finished and the last of them has changed the recorded parker, which
  the argument above establishes.

  For an unbounded stream of work, such as the editor's, the first part holds only as far as the
  fairness rule reaches: an entry of an outside source (the global queue or any adopted deque) is
  taken within a bounded number of tasks after the entries ahead of it in that source, while some
  worker keeps making its periodic checks or steal rounds, however busy the other outside sources
  are. Entries on a worker's own deque have no such bound. No bound in time is claimed.
- **Parkers and scope lifetime.** A scope lives in its creator's frame and is destroyed as soon as
  its creator sees it complete, so no thread may touch the scope after the change that lets the
  creator return. Every worker and adoptable slot has a parker for the scheduler's lifetime; each
  non-worker that creates a `TaskScope` gets one from scheduler-owned stable storage. The rules:

  - A finishing task reads the recorded parker pointer from its task record, then decrements the
    scope's counter with acquire-release ordering. That decrement is its last access to the scope.
    If it reached zero, the finisher changes the parker (and, if the creator is an asleep worker,
    first swaps its state to awake, incrementing `awake` only if that swap succeeds), touching only
    the parker and the scheduler's own state, and notifies only if the value its change replaced
    had the waiting bit set, so a creator that is still running pays no system call. Filament's
    JobSystem keeps waiter bits beside its running count for the same reason. Whether
    `std::atomic::notify_one` elides the system call when nothing waits is implementation-defined,
    so the scheduler does not rely on it.
  - The parker is one atomic word, a waiting bit and an epoch. Its type, `NativeParkerWord`, is
    exactly the type the standard library's `std::atomic::wait` waits on natively, so a parker
    never goes through the library's shared contention table, whose entries unrelated addresses
    share and whose notify wakes every waiter on an entry: `std::int64_t` on Apple platforms and
    `std::int32_t` elsewhere. In libc++, at the ABI version these builds use, a wait goes to the
    platform on the word's own address only when the value type is exactly the library's
    contention type, `int32_t` on Linux and `int64_t` on Apple, so an unsigned word of the same
    width takes the table; libstdc++ waits on the futex for every 4-byte scalar. The waiting bit
    is bit 0 and the epoch the remaining bits, 31 on a 32-bit word and 63 on a 64-bit one; a
    change adds 2 and wraps, crossing the sign bit, without touching the bit. In Wasm the word is
    a signed 32-bit integer, the width of `emscripten_futex_wait`. A wake measurement
    (`//donner/base/tasks:parker_wait_bench`: a sleeper woken by a change after a settle long
    enough for it to enter its wait, one pair or several pairs on distinct words) counts a sample
    as waiting when the change found the waiting bit set, and every sample was. It puts the
    median wake within run-to-run noise for every word type: 6.3 to 7.8 us for one pair and 5.0
    to 8.5 us for eight pairs on Apple silicon, 9.8 to 10.4 us for one, eight and 32 pairs on a
    loaded Linux AArch64 host, and a flat 1.9 to 3.0 us for one and three pairs on x86-64 Linux
    with libstdc++, where every 32-bit type is native. Collisions in the contention table, and
    the spurious wakes they cause, were not measured. The native type costs nothing and keeps an
    unrelated waiter's notify from waking the parker. Calling the platform waits directly on one
    32-bit word everywhere would make the word one width on every platform, at the cost of
    per-platform code and, on Apple, either a private interface or `os_sync_wait_on_address`,
    which needs macOS 14.4 and later while these builds target macOS 13.3; the measurement shows
    the standard library's wait on its native type is enough, so the alias is used instead. Every
    change is a release read-modify-write that advances the epoch and returns the old word, and
    the sleeper's `fetch_or` in step 2 is a sequentially consistent read-modify-write on the same
    word, so both are in the word's single modification order. A change ordered before the
    `fetch_or` is read by it, with everything the waker wrote before the
    change, so the sleeper's step 4 re-check sees the completed scope or the queued work and it
    does not wait. A change ordered after it returns a word with the bit set, so the waker
    notifies. A notify is therefore never skipped for a thread that will wait. A sleeper could miss
    a change only if a multiple of 2^31 changes (2^63 on a 64-bit word) landed between its step 2
    and its wait, which is accepted. The lost-wakeup tests cover this and must be observed red
    with the bit check broken (notify skipped unconditionally).
  - The counter word is 64 bits, a 63-bit count and, for an `AsyncTaskScope`, the join flag in the
    top bit. A scope's count is at most the scheduler's live-record bound, which is known at
    construction, and the constructor asserts that bound is below 2^62. A test spawns into one
    scope until `trySpawn` returns false and asserts the scope is not seen complete until every
    task ran (Filament shipped a defect where a parent with its maximum child count read as
    finished).
  - `co_await scope.join()` writes its coroutine handle into the scope, loads the counter word
    with acquire ordering, then sets the join flag with a compare-and-swap loop whose success
    ordering is acquire-release and whose failure ordering is acquire. The release half publishes
    the handle with the flag. If the initial load or a failed compare-and-swap observes a count of
    zero, `await_suspend` returns false and the coroutine continues without suspending; because
    that observation is an acquire read of the value the last finisher's acquire-release decrement
    wrote, the coroutine then sees every result the scope's tasks wrote (the decrements form one
    release sequence). Otherwise the finisher whose decrement reaches zero sees the flag in the
    value it replaced, which also acquires the handle, and enqueues the resumption as described
    under where tasks go, rather than resuming inline, so a resumption never nests on the
    finisher's stack; the resumed coroutine sees the results through that finisher's acquire and
    the push's release. The scope is not destroyed in between, because its creator is that
    suspended coroutine. Milestone S3's ThreadSanitizer tests cover registration racing completion
    on both paths.
  - A creator about to sleep, worker or not, sets its parker's waiting bit, re-checks, and waits
    on `w | waitingBit`, as in the sleep steps. A notify without a change would let
    `std::atomic::wait` block again, so every wake is a change of the parker; a creator woken by an
    event for an outer scope re-checks its current scope and sleeps again, which is a spurious wake
    and nothing more.
  - Parker storage for non-workers lives in a `ParkerPool`, a separate object the scheduler
    creates and shares by `std::shared_ptr`: it holds the slots (stable addresses, allocated in
    fixed blocks) and a mutex-protected free list. Each such thread keeps a small thread-local map
    from a scheduler's unique generation number (not its address, which could be reused) to an
    entry holding a `std::shared_ptr` to that scheduler's pool and its slot index. The scheduler
    holds one more reference and, when it is destroyed, marks the pool closed after joining every
    worker. When a thread exits, its thread-local destructor returns each slot to the pool its
    entry references and drops the reference, so the pool outlives every thread that holds one of
    its slots, and a scheduler destroyed first (one local to `main()`, destroyed before the main
    thread's thread-local cleanup, for example) leaves nothing dangling. Whenever a thread
    registers with a scheduler (its first lookup for a new generation misses), it first sweeps its
    map and drops every entry whose pool is closed; a closed pool has no live scope, so none of its
    slots is in use. A thread therefore holds pools only for schedulers that were open at its last
    registration, plus the one it registers with. A finisher that read a parker pointer before the
    slot was reused can still change it; the slot's next owner then gets one spurious wake, which
    is harmless because slot storage is stable while any reference to the pool lives and every wake
    is followed by a re-check. Storage is bounded by the largest number of non-workers that hold
    the scheduler's scopes at the same time.

  The injected-delay tests cover a delay between a creator's re-check and its parker wait, between
  a publish and the publisher's read of `awake` (for the global queue and for an adopted push),
  between a sleeper's decrement and its re-check, and between the final decrement and the parker
  change with the creator returning and destroying the scope at once; that last test runs under
  AddressSanitizer and ThreadSanitizer and must be observed red with the wake word placed inside
  the scope before it counts.
- **Liveness tests.** Use 1, 2 and 4 workers for fork-join and whole-pool cases. Steal and
  hand-off tests require at least two workers. The nested-join publication interleavings use
  three distinct workers.

  - One worker recursing through nested synchronous scopes, the next child still on its own deque
    above the watermark: rule 1 runs the child; recursion depth is the program's own nesting.
  - Every worker past its margin with work queued: exactly one worker, the last awake, runs it,
    asserted by a counter of tasks run past the margin.
  - The last awake worker past its margin with work queued and another worker asleep shallow: the
    shallow worker runs the work and the counter of tasks run past the margin stays at zero.
  - A sleeper's self-wake racing a publisher's wake of the same worker: `awake` ends equal to the
    number of workers whose state is awake. The injected delay holds the sleeper between its step
    4 decision and its swap, and the test must be observed red with an unconditional increment.
  - A finisher's swap failing just before the creator's step 3: a worker waits on an inner scope
    inside an outer one, and the injected delay holds it between steps 2 and 3 while the outer
    scope's last task finishes. At quiescence `awake` must equal the number of workers whose state
    is awake, and a following schedule with every worker past its margin must complete. Must be
    observed red with the self-wake swap after the parker wait removed.
  - Shutdown racing an idle worker's sleep: the injected delay holds an idle worker between steps
    1 and 2 while the destructor sets the stop flag. The destructor's join must return. Must be
    observed red with the stop-flag re-check in step 4 removed.
  - A test peer places a worker scope's counted task in the global queue while its creator has an
    older entry below the watermark. The creator drains that entry before sleeping and takes the
    older global task first. A two-worker cross-hold cannot be constructed with synchronous scopes:
    each scope would have to exist before an entry for it could be placed below the other's
    creation watermark.
  - An adopted slot releases an `AsyncTaskScope` task into the global queue while all but one worker are
    past its margin and asleep: the last awake worker runs the task, the finisher enqueues the
    resumption, and the coroutine and every waiter blocked on it complete. `co_await join()` on a
    scope whose count is already zero does not suspend.
  - Adopted pushes: with every worker asleep, an adopted thread spawns one task and then blocks on
    a condition variable that only that task signals; the task runs and the thread wakes. Must be
    observed red with the adopted push's publish removed, and red with adopted deques left out of
    the step 4 visibility reads.
  - A coroutine running on an adopted thread creates an `AsyncTaskScope`, spawns, suspends on
    `join()`, and the thread returns to its caller: the task is stolen, the coroutine resumes on a
    worker and completes.
  - An adopted thread waiting on its scope never runs a task of another scope queued at the same
    time, asserted by per-scope run counters; slot exhaustion falls back to the non-worker path;
    releasing an `AdoptedThread` whose deque still holds `AsyncTaskScope` entries drains them to the
    global queue and they complete. Death tests: `adopt()` with a live `TaskScope`, and an
    `AdoptedThread` released or a scheduler destroyed with a live one, each fail their assertion.
  - The parallelism wake: with 4 workers asleep, a non-worker spawns one root that spawns 64
    children; the first child blocks, under a hang guard, until a child has started on a second
    worker. Must be observed red with the parallelism wake removed. At quiescence the `searching`
    count is 0.
  - Bounds: in `worker_scope_tests`, a worker fills its one-record pool. A test peer arranges
    an inner scope that forces a nonempty drain. After the worker wakes, its deque is empty
    and the drained record still counts. An extra spawn runs inline with the pool at its bound.
    `adopted_thread_tests` holds a worker while a one-record adopted pool fills, rejects an
    additional `trySpawn`, runs a fallback inline, and reuses the record after the wait.
    Ordinary non-worker spawns have the separate `maxExternalTasks` bound.
  - The global queue is first in, first out, and a worker with endless local work in its idle
    loop still takes a global entry within `61 * N` tasks. With a non-worker producer keeping the
    global queue non-empty the whole time and every worker kept busy with endless local work, an
    adopted thread spawns one task and blocks on a condition variable that only that task
    signals: the task runs and the thread wakes, under a hang guard and with no timing assertion.
    The same with two adopted slots, where the thread on slot 0 keeps its deque non-empty the
    whole time and the thread on slot 1 spawns one task and blocks the same way. Both must be
    observed red with the rotating cursor removed (outside sources always scanned from the global
    queue in fixed order, in both the periodic take and the steal round).
  - One non-worker creating, using and destroying 1,000 schedulers in turn: after each registration
    the number of live `ParkerPool` objects (a test-only counter) is at most 2, and after the last
    scheduler is destroyed and the thread registers with a fresh one it is 1. Must be observed red
    with the sweep removed.
  - A scheduler destroyed before a non-worker that used it exits, and a test binary whose `main()`
    creates a scheduler, waits on a scope from the main thread and destroys the scheduler before
    returning. Both run under AddressSanitizer with no use-after-free, and must be observed red
    with the thread-local entry holding a raw pointer to the scheduler's free list.
  - A stolen task that waits; `Join` stolen and not stolen, and `Join` from a non-worker; a spawn
    at each bound (`spawn` inline, `trySpawn` returning false); a non-worker scope with zero idle
    workers; zero workers at run time and compiled out (`trySpawn` false, `spawn` inline); seeded
    mode (`trySpawn` true until the calling thread's bound).
- **Blocking inside tasks.** A worker that blocks inside a task on anything other than the
  scheduler (a condition variable, an `std::atomic::wait` in client code, a lock held by a thread
  that waits on scheduler work) is counted awake while it holds queued work it cannot run, so the
  invariant does not give that work a runner. The rule is therefore that tasks may block only
  through the scheduler: `TaskScope::wait()`, the join and schedule awaitables, and `Join`. A short
  critical section under a mutex is allowed when no holder of that mutex ever waits on scheduler
  work while holding it. The rule is documented in the API, and debug builds check it where Donner
  itself blocks: the per-thread in-task flag that the document access coordinator already checks
  is also checked by Donner's own waiting helpers, which assert when called from a task. The rule
  is about tasks; an adopted thread's or non-worker's own code may block, because what it queued
  is covered by the publish protocol.
- **Worker stacks.** Workers are created with an explicit stack size (512 KiB by default, the
  default for a secondary thread on Apple platforms and below glibc's typical 8 MiB, an option)
  instead of the platform default, which differs between platforms and toolchains. The margin
  (`TaskSchedulerOptions::helpMarginBytes`, 128 KiB by default) is a heuristic that decides which
  worker helps; it is not part of correctness. Because the last awake worker runs queued work even
  past its margin, native stack depth is bounded by policy instead. Each client declares its tasks'
  native stack bound and whether its tasks wait (with the declaration below for a client whose tasks
  wait); a task that waits can, through rule 1 and helping, nest further tasks on the same stack,
  bounded by the program's own fork-join structure, as in other work-stealing runtimes. A hard limit
  turns exhaustion into a named failure: before running any task, a worker compares the stack
  pointer with its stack floor plus a reserve and fails with a release assertion naming the
  scheduler, instead of overflowing the stack. An adopted thread runs only rule 1, which nests only
  the program's own structure. The slot captures the owner's platform stack bounds at adoption
  and checks the reserve before calling a local task; `adopted_thread_tests` checks the captured
  bounds on Linux and macOS. The style traversal of 0072
  Part D declares one task frame and tasks that never wait (one flat scope, an explicit heap stack
  for the inline part of a subtree, `trySpawn` with the heap stack as the fallback), so each help by
  a style task adds one frame.

  A worker is created with `pthread_create` and a stack of `workerStackBytes`, rounded up to whole
  pages and at least the platform's minimum thread stack and twice the reserve, and records its
  bounds when it starts: `pthread_getattr_np` reports them on Linux, and `pthread_get_stackaddr_np`
  and `pthread_get_stacksize_np` on Apple platforms. A platform can hand a new thread more stack
  than it asked for (glibc reuses a cached stack up to four times the requested size), so a worker
  counts only the top `workerStackBytes` of its stack as its own, and the margin and the floor
  follow the configured size, not the platform's. The reserve is 32 KiB (`kStackReserveBytes`):
  enough for the failure path itself (the assertion's report, the crash handler and a sanitizer's
  report frames), not a bound on any task's frames. The stack left is measured from the frame
  address, which stays on the real stack in every build; the address of a local does not under
  AddressSanitizer, whose fake stack puts locals on the heap. Frames are larger under the sanitizers
  (AddressSanitizer's redzones most of all), so a client's declared stack bound holds for the native
  build. Worker stacks in the Emscripten build are Milestone S5's.

  The hand-off in the sleep steps keeps most past-margin work off deep stacks, but not all of it.
  When every other worker is asleep past its margin, the last awake worker runs queued work on
  its own deep stack, and if that work is a task that waits, it can run another queued task on top
  of it, and so on: depth is then bounded by how many waiting tasks are queued at the same time,
  not by any one program's nesting. If several clients whose tasks wait share one scheduler and
  every worker is past its margin, that depth can exceed a worker stack. The stack-floor check then
  stops the process with a named release assertion. That is a clean, diagnosable crash, not a
  recovery. Style alone cannot reach it, because style tasks never wait.

  The rule for clients whose tasks wait: each such client either declares the maximum number of
  its waiting tasks that can be queued or running at once together with their stack bound, or
  gets a scheduler of its own. Sharing a scheduler without one of the two is not allowed. For
  clients that declare, the scheduler's owner checks, before letting them share, that the worker
  stack size less the reserve exceeds the sum over those clients of maximum count times stack
  bound, plus the largest stack bound of any client whose tasks do not wait; that is a sum of
  products and computable. A declaration that is wrong is not caught by the check, and the
  stack-floor assertion is then still what stops the process.

  The parallel CSS cascade declares 64 KiB of client working space for non-waiting tasks in
  native release builds. Count it separately from the scheduler's 32 KiB reporting reserve.
  The client bounds recursive inputs and checks the executing stack before a range.
  See [Scheduler Stack Admission](0072-css_cascade.md#scheduler-stack-admission).

  **Worker startup and QoS.** The constructor holds the global-queue mutex while starting the
  requested threads. It assigns dense indices to successful starts and writes the initial awake
  count from the final roster before releasing the mutex. Each worker acquires that same mutex
  before scanning peers or entering the sleep protocol. This publishes both the completed roster
  and the initial count. A partial start uses the workers that started; zero successful starts
  uses inline execution.

  On Apple each worker requests `TaskSchedulerOptions::workerQos` from the OS with
  `pthread_set_qos_class_self_np` (user-interactive by default). A refusal increments the
  scheduler's `workerQosRefusals()` diagnostic and the thread continues at its existing class.
  Other platforms inherit the creator's scheduling policy, and an adopted thread keeps its class.
  `worker_policy_tests` checks Apple worker placement, injects an OS refusal, and verifies that
  the worker still completes work. `DefaultWorkerCount()` reserves one CPU for the caller and
  clamps the result to 1..32. On Linux it caps the calling thread's affinity count by the
  smallest CPU-bandwidth quota visible between its cgroup and the mount root, using `cpu.max`
  on cgroup v2 and `cpu.cfs_quota_us`/`cpu.cfs_period_us` on v1. A fractional CPU allowance
  rounds up before the caller reservation. Unlimited or unreadable controls leave the visible
  bounds in effect. A container cannot inspect ancestor limits hidden by its namespace or
  subtree mount. CPU weights are scheduling shares, not hard quotas. Hardware threads are
  counted individually.
- **Adopted threads and non-worker waits.** A non-worker (the render worker holding document
  access, before it adopts, for example) never runs tasks while workers exist: its spawns go to
  the global queue with the publish protocol, and when it waits it re-checks its scope's counter
  and sleeps on the scope's recorded parker, which the finisher of the scope's last task changes.
  It therefore never runs another client's task while it holds a guard. With zero workers, every
  spawn runs inline on the spawning thread.

  A thread may instead call `adopt()`, which claims one of `adoptableThreads` preallocated slots (a
  fixed deque, a record pool and a parker, claimed by a compare-and-swap on a slot mask, as
  Filament's `JobSystem::adopt` does) and releases it when the returned object is destroyed. An
  adopted thread is not a worker: it is not counted in `awake`, has no state word, never steals
  and never takes from the global queue. What changes is where its spawns go and what its waits
  run. Ordinary local submissions go to its deque with the adopted publish; submissions into a
  younger asynchronous scope while a synchronous scope is live go to the global queue. It can run
  its first local task without a wake on the critical path while idle workers steal the rest.
  When it waits on a `TaskScope` it applies rule 1 and rule 2, then sleeps on the scope's parker.
  Workers can steal the remaining published entries. Every
  eligible entry belongs to the innermost synchronous scope. Resumptions never go there. The
  creator therefore does not run another client's task while holding document access.
  `adopted_thread_tests` and `adopted_scheduling_tests` exercise this boundary. Releasing an
  `AdoptedThread` asserts that the thread has no live `TaskScope`, drains remaining entries into the
  global queue with the publish protocol, and only then frees the slot, so a slot never has two
  owners. `adopt()` returns an empty object, and the thread keeps the non-worker path, when no slot
  is free, with zero workers, in seeded mode, or with threading compiled out. An adopted thread
  that helps with any task, as a worker does, is not offered: its stack is not the scheduler's and
  the cross-client rule would be lost.

  What adoption costs and buys: each adopted push pays one sequentially consistent store and one
  sequentially consistent load more than a worker's push, and every sleeping worker's re-check
  reads one more deque per adoptable slot (1 by default). In return the first task of a fork runs
  at once on the forking thread, instead of after a worker's wake. If S6's W5 and W8 show that
  saving is too small to matter, adoption is removed and the creator's thread takes part only
  through the non-worker wait path, at the cost of one worker wake per fork; that is recorded
  under Open Questions.
- **Seeded mode.** Setting `TaskSchedulerOptions::seed`, including to zero, starts no workers.
  The constructing thread submits and runs the work. One PRNG chooses among ready records of the
  scope being joined. Inner waits only run their scope's records, so a backlog of sibling tasks
  does not become nested calls. All scopes share the caller's `maxTasksPerCreator` live-record
  bound, including running records. A declined `trySpawn` leaves the callable with its owner.
  A seeded loop uses four logical pieces regardless of the requested physical worker count.
  The same seed and submissions therefore replay the same range order. A seeded coroutine's
  `schedule()` is ready immediately. Its asynchronous join drains the eligible work on the caller
  and continues once the count is zero. Real-steal and synchronization tests use physical workers.
- **Shutdown.** The destructor asserts no scope and no `AdoptedThread` is live
  (`UTILS_RELEASE_ASSERT`), sets the stop flag with a sequentially consistent exchange, then wakes
  every worker with the same swap rule (the swap, then the parker change, whether or not the swap
  succeeded) and joins them. With no scope live, every worker is idle. A worker's step 3 store and
  its step 4 read of the stop flag are sequentially consistent, as are the destructor's exchange
  and its swap, so either the worker's re-check sees the flag and it exits, or the swap sees the
  worker asleep and succeeds; the parker change then follows the worker's step 2, and the wait in
  step 5 returns. A worker that has not reached step 3 sees the flag at its next re-check. A
  coroutine suspended on `schedule()` after destruction began is a programming error caught by
  the same assertion.
- **Nested parallelism.** Scopes nest freely; nested work goes to the current thread's deque, so a
  nested parallel loop inside a task adds parallelism without adding threads.
- **Locks.** A task must not hold a lock across `wait()` or `co_await`: helping could run a task
  that takes the same lock. Debug builds record, per thread, whether it is inside a task, and the
  document access coordinator asserts that no document guard is acquired inside one. That
  assertion fires only when a guard is acquired; reading shared state without a guard is prevented
  by the clients' own rules (0072 Part D gives workers a `const Registry&` and handles taken before
  the fork), not by the scheduler.
- **Waits on threads with obligations.** The editor's application pthread must keep servicing GPU
  dispatch while blocked. Such a thread never calls `wait()`; it either awaits an `AsyncTaskScope`
  from a coroutine or routes the wait through its existing owner-wait adapter, which the options
  accept as a wait hook. A brief lock of the global queue's mutex from that thread goes through
  the same wrapped futex wait. The style pass runs on the render worker, not on the application
  pthread.

#### Atomic Orderings

Every atomic operation the design specifies, with its ordering and what the ordering is for.
Plain per-thread state (the owner's live-record counter, the fairness counter and cursor, the
`searching` flag itself) is not listed. Everything else that crosses threads goes through a mutex
(the global queue and the external record pool, the `ParkerPool` free list, the default
scheduler's configuration and shutdown) and gets its happens-before edges from that mutex.

| Atomic | Operation | Ordering | Why |
| ------ | --------- | -------- | --- |
| Worker QoS refusal count | worker records a refused hint, caller reads the count | relaxed RMW and load | diagnostic only; neither operation publishes task data |
| Worker state word | sleeper stores asleep (step 3) | seq_cst store | half of the shutdown pairing with the stop flag |
| Worker state word | mandatory external wake from asleep to awake | CAS, seq_cst on success and on failure | a failed swap's read is half of the shutdown pairing; one total order with `awake` |
| Worker state word | read before a swap, and a publisher's scan for an asleep worker | seq_cst load | picks the swap's expected value and the worker to wake; the swap decides |
| Worker state word | optional scan and claim of a shallow sleeper | relaxed load, then seq_cst CAS to awake-with-credit | a successful claim binds the reserved credit to one worker; failure leaves deep sleepers parked |
| Worker state word | owner finishes sleep | seq_cst exchange to awake | obtains the prior state to distinguish its own wake from an existing wake or credit transfer |
| `awake` | sleeper's decrement (step 3) | seq_cst RMW | half of the publish pairing; its result decides the last-awake rule |
| `awake` | swap winner's increment | seq_cst RMW | same total order; made before the parker change |
| `awake` | publisher's read after a publish | seq_cst load | other half of the publish pairing |
| `awake`, `searching` | reads for the parallelism wake | relaxed load | hint only; a missed wake costs parallelism, not correctness |
| `searching` count | enroll, withdraw, or return unused credit | relaxed RMW | counts searches and reservations without publishing work data |
| `searching` count | start a recruitment chain, retire a non-last successful search | relaxed CAS | reserves from zero or releases one enrollment while preserving the last credit across hand-off |
| `pastMarginRuns_` | worker counts a task taken past its margin; test peer reads the total | relaxed RMW and load | diagnostic count; neither operation publishes task results |
| Stop flag | destructor sets it | seq_cst exchange | half of the shutdown pairing |
| Stop flag | worker reads it (step 4, idle loop) | seq_cst load | other half of the shutdown pairing |
| Parker word | waker's change (advance epoch, return old word) | release RMW | publishes what the waker wrote first (a zero count, queued work) to a sleeper that reads the change |
| Parker word | sleeper sets the waiting bit (step 2) | seq_cst `fetch_or` | acquires a change ordered before it; with the changes, one modification order decides notify; sequentially consistent, not acquire, so that a waker that loaded the word instead of changing it could not form an unfenced store-buffering pair |
| Parker word | loads inside the wait (step 5) | seq_cst | acquire on waking |
| Parker word | clearing the waiting bit after waking | relaxed `fetch_and` | an RMW keeps the epoch; a stale bit only causes a spurious notify |
| Deque slot | owner's store, any load | relaxed | its contents are published by the index orderings below |
| Deque bottom | owner reads `bottom()` to save or compare a scope watermark | relaxed load | only the owner writes bottom; the watermark read claims no entry |
| Deque bottom | worker's push | release fence, then relaxed store (Le et al.) | publishes the slot and the task record to thieves |
| Deque bottom | adopted thread's push | release fence, then seq_cst store in the Le et al. form | also publishes the slot and record; half of the adopted publish pairing |
| Deque bottom and top | owner's take | relaxed store of bottom, seq_cst fence, relaxed load of top; CAS on top seq_cst, failure relaxed (Le et al.) | the owner and a thief agree on the last entry; a failed CAS means a thief took it and carries no data to the owner |
| Deque top and bottom | thief's steal | acquire load of top, seq_cst fence, acquire load of bottom; CAS on top seq_cst, failure relaxed (Le et al.) | the acquire load of bottom acquires the pushed slot and record; a failed CAS takes nothing |
| Deque top and bottom | sleeper's visibility reads of adopted deques (step 4) | seq_cst loads | other half of the adopted publish pairing |
| Deque top | owner's push and `full()` (fullness check) | acquire load | a thief's read of the slot it claimed happens before the owner rewrites that slot |
| Deque indices, ThreadSanitizer form | push, take, steal and fullness checks | seq_cst, no fences | lets ThreadSanitizer check the deque, which it cannot on the fenced form because it does not model standalone fences |
| `globalQueued` | increment after linking, decrement after unlinking, both under the queue mutex | seq_cst RMW | the increment is half of the publish pairing; the entries themselves are published by the mutex |
| `globalQueued` | sleeper's read (step 4) | seq_cst load | other half of the publish pairing |
| `globalQueued` | worker's check before it locks the queue to take | relaxed load | a hint; the take itself is under the mutex |
| Scope counter | increment on spawn | relaxed RMW | ordered before the child's decrement by the push that publishes the child, and before the spawner's own decrement by coherence |
| Scope counter | finisher's decrement | acq_rel RMW | release publishes the task's results; acquire lets the last finisher read the join handle; all decrements form one release sequence |
| Async scope join marker | join registration | relaxed exchange | rejects a second join even when the count was already zero |
| Task promise owner state | await starts and consumes the result | relaxed CAS and store | diagnoses repeated awaits and premature owner destruction; owners serialize their own operations |
| Live coroutine promises | promise construction, destruction and shutdown check | relaxed RMW and load | shutdown assertion also covers compiler-elided frame allocations |
| Scope counter | creator's read in rule 2 | acquire load | on zero, sees every task's results |
| Scope counter | waiting creator's recheck after the awake decrement (step 4) | acquire load | on zero, acquires the tasks' results even before the finisher wakes the creator |
| Scope counter | `join()`'s initial load | acquire load | on zero, continues without suspending and sees every task's results |
| Scope counter | `join()`'s flag-setting CAS | acq_rel on success, acquire on failure | release publishes the handle; a failure that observes zero acquires the results |
| Record return stack | thief's push | CAS, release on success, relaxed on failure | the thief's last writes to the record happen before the owner reuses it |
| Record return stack | owner takes all | acquire exchange | pairs with the pushes |
| Record return stack | owner's check for returns before the take | relaxed load | a hint: a return it misses is taken by the next take, and the record counts as live until then |
| Adoptable slot mask | initial claim probe and shutdown check | relaxed load | the claim CAS decides ownership; shutdown requires all client guards to have been released |
| Adoptable slot mask | `adopt()` claims a slot | CAS, acq_rel on success, relaxed on failure | acquires the previous owner's release of the slot, after its drain |
| Adoptable slot mask | `AdoptedThread` releases a slot | release `fetch_and` | publishes the drained slot to its next owner |
| `ParkerPool` closed flag | scheduler destructor sets it | release store | after every worker is joined |
| `ParkerPool` closed flag | a thread's sweep reads it | acquire load | a pool seen closed has no slot in use |
| Generation counter | scheduler construction and the first adopted scope on a thread | relaxed `fetch_add` | only uniqueness matters |
| Live `TaskScope` count | a scope's construction and destruction; the scheduler destructor's check | relaxed RMW and load | an assertion; a correct program already orders a scope's destruction before its scheduler's |
| Live `ParkerPool` count (tests only) | pool construction and destruction; a test's read | relaxed RMW and load | read once the threads that hold pools are joined |
| Scope stop request (`TaskScope` and `AsyncTaskScope`) | `requestStop()` and task checks | relaxed store and load | advisory; no data is published through it, and stopped tasks still decrement |
| Shared-cursor `ParallelFor` cursor | claim the next chunk ordinal | relaxed `fetch_add` | gives each runner a distinct chunk. The scope join publishes the results. |
| Default scheduler pointer | install, and every `DefaultTaskScheduler()` load | release store under the default-scheduler mutex; acquire load | readers see a fully constructed scheduler; configure and shutdown take the same mutex |
| Default scheduler pointer | the re-check under the mutex, configure's check and shutdown's exchange | relaxed load and exchange under the default-scheduler mutex | every store happens under that mutex, which orders them |

The design has exactly two store-buffering pairs, and both are sequentially consistent on both
sides. The publish pairing: a publisher's `globalQueued` increment or adopted bottom store, then
its read of `awake`, against a sleeper's `awake` decrement, then its reads of `globalQueued` and
of each adopted deque's indices. The shutdown pairing: the destructor's stop-flag exchange, then
its swap on a worker's state word, against the worker's state-word store, then its read of the
stop flag. The parker handshake is not a store-buffering pair: both sides are read-modify-writes
on one word, ordered by that word's modification order.

### WebAssembly

- **Non-threaded builds** (the renderer's `wasm` configuration, and any downstream Emscripten
  build without pthreads): without `__EMSCRIPTEN_PTHREADS__` the scheduler, the Donner lock type
  and the once flag compile to their inline forms whatever `//donner/base:threading` says, so
  `workerCount()` is 0 and every client runs its serial path through the same calls. The shipped
  plain module also sets `threading = false` through its own target-level transition and so gets
  the full compiled-out form; a downstream consumer keeps Emscripten's guard calls unless it sets
  the flag ([Configuration](#configuration)). No `.bazelrc` change is made, so the threaded
  `editor-wasm` configuration, which inherits `wasm`, is unaffected.
- **Threaded editor build.** Starting a new Web Worker for `pthread_create` "requires returning the
  main event loop", and `PTHREAD_POOL_SIZE` "creates the Web Workers before main is called, so they
  can just be used when `pthread_create` is called"; `Atomics.wait` does not work on the browser
  main thread, and pthreads need the cross-origin isolation headers ([Emscripten
  pthreads](https://emscripten.org/docs/porting/pthreads.html)). With `PROXY_TO_PTHREAD` the
  application runs off the browser main thread, which only services proxied calls, so scheduler
  workers never run there and may block. The editor creates its
  scheduler, with `editor::wasm::EditorWasmTaskSchedulerOptions()`, at start-up from the application
  pthread and sets `PTHREAD_POOL_SIZE` to 4 (2 base threads plus 2 scheduler workers), so workers start without a round trip. A worker's sleep goes through the
  editor's futex-wait adapter, which passes every thread but the GPU owner straight to the real
  futex wait. The page is already cross-origin isolated; if a worker fails to start (isolation lost,
  pool exhausted) the scheduler starts with the workers it got, down to zero, and clients take their
  inline path.
- **Fixed memory.** The editor build's linear memory is fixed (`ALLOW_MEMORY_GROWTH=0` with
  `INITIAL_MEMORY` sized to a measured peak), and growth is a crash, not a slow path. Everything the
  scheduler allocates comes out of that heap: worker stacks (2 workers at 512 KiB), deques (1,024
  entries each, 4 KiB per worker or adoptable slot, and `maxExternalTasks` lowered to 4,096 in this
  build), task record pools and the frame pool's retained bytes. In a threaded module built like the
  editor's, the scheduler holds 531,792 bytes of heap per worker, mostly its stack, and 5,144 bytes
  besides, right after construction; record pools and retained coroutine frames grow from there as
  tasks run. The editor smoke test measures the peak heap with the scheduler running and keeps the
  build's headroom contract; if it does not fit, the worker count or the memory size changes
  together with a new measurement, never by enabling growth.
- **Asyncify.** The editor build enables `-sASYNCIFY` for Geode's synchronous WebGPU bridge with no
  `ASYNCIFY_ONLY`, `ASYNCIFY_REMOVE`, `ASYNCIFY_ADD` or `ASYNCIFY_IGNORE_INDIRECT` setting
  (`donner/editor/wasm/BUILD.bazel`). Asyncify's analysis cannot tell where an indirect call goes,
  so by default it treats one as a possible unwind and instruments it and its callers
  ([Emscripten Asyncify](https://emscripten.org/docs/porting/asyncify.html)). The scheduler calls
  task closures and coroutine resumptions indirectly, so its run loop, `wait()` and their callers
  will be instrumented and grow. Scheduler tasks must never reach a function that can suspend
  through Asyncify (the GPU bridge); a debug assertion in those entry points rejects calls from
  scheduler workers (`!tasks::TaskScheduler::IsCurrentThreadWorker()`). With the scheduler and
  scheduled style pass linked into the editor Wasm package, `editor-asyncify.wasm` measures
  10,193,666 B raw (limit 10,600,000 B), 3,317,676 B gzip (limit 3,490,000 B), and 39,725 B
  largest function body (limit 41,500 B), while `editor.wasm` (JSPI) measures 5,608,416 B raw
  (limit 5,850,000 B), 2,299,821 B gzip (limit 2,400,000 B), and 27,974 B largest body (limit
  29,500 B); all ceilings pass without an `ASYNCIFY_REMOVE` list.
- **Costs.** The scheduler adds code to the editor and renderer modules once a client in them
  uses it; the size tests measure it against the goals above. Each extra worker costs a Web Worker
  and about 520 KiB of heap, mostly its stack.

### Peer Benchmarks

The scheduler is measured against its peers, not only against its own targets.
`//donner/benchmarks/tasks:task_scheduler_peer_bench` (Google Benchmark, `-c opt`, perf lane
only, never a correctness test) runs every workload below on Donner and on each peer through a
thin adapter per library, in one Bazel build with one toolchain and one set of optimization flags.
Wall-clock goals are checked there, never in correctness tests. The acceptance thresholds apply to
the enabled mode (workers running); the disabled mode has its own threshold under W6.

**Peers.** Every peer is a benchmark-only dependency: a `dev_dependency` module or an
`http_archive` or `http_file` with an overlay build file, pinned to a release tag and
content-pinned by `sha256`, never a commit, and never linked into a shipped target (a dependency
audit test on the shipped targets enforces that). The repository's rules forbid exceptions,
including target-specific `-fexceptions`, with no exemption for benchmarks, so every peer is
built in tree in an exception-free configuration, using its own switch where it has one. The
last column records what was read in each peer's source at the pinned tag and whether it builds
that way under the repository's toolchains; `//donner/benchmarks/tasks:peer_smoke_tests` builds
each available peer and checks that it runs. A peer that cannot be built that way is not built in
tree; it is recorded in the results as unavailable, with the reason, and the
[Open Questions](#open-questions) record the maintainer's choice for it.

| Peer | Pin | License | How it is built | Exception-free build |
|------|-----|---------|-----------------|----------------------|
| oneTBB (`task_group`, `parallel_for`, `task_arena`) | `v2023.2.0` | Apache-2.0 | not built; unavailable | no: `detail/_config.h` sets `TBB_USE_EXCEPTIONS` to 0 for the public headers when the compiler has exceptions off, but the runtime library in `src/tbb` uses `try` and `catch` without a guard (the task dispatcher's exception loop, `src/tbb/task_dispatcher.h` lines 318 to 387, and sites in `arena.cpp`, `exception.cpp`, `task_group_context.cpp`, `threading_control.cpp`, `queuing_rw_mutex.cpp` and `concurrent_monitor.h`), so the registry module at that tag fails to compile with exceptions off; see [Open Questions](#open-questions) |
| Taskflow (`Executor`, `Subflow` or `Runtime`, `for_each_index`) | `v4.1.0` | MIT | header-only archive with an overlay `cc_library` defining `TF_DISABLE_EXCEPTION_HANDLING` | yes: that macro removes the executor's `try` and `catch` and makes `TF_THROW` print and terminate (`core/error.hpp`, `core/executor.hpp`) |
| enkiTS (`TaskScheduler`, `ITaskSet`) | `v1.12` | Zlib | archive with an overlay `cc_library` of `src/TaskScheduler.cpp`, which force-includes `stdlib.h` because that file calls `malloc` and `posix_memalign` without including it | yes: no `try`, `catch` or `throw` in `src/TaskScheduler.cpp`, `TaskScheduler.h` or `LockLessMultiReadPipe.h` |
| Filament JobSystem (`runAndWait`, child jobs, `jobs::parallel_for`) | `v1.81.0` | Apache-2.0 | the include closure of `libs/utils/src/JobSystem.cpp` on Linux and macOS (each source, its headers, and the source of each header, 40 files plus `LICENSE`, including the private `src/ostream_.h`) fetched as individual files at the tag, each with `sha256`, and an overlay `cc_library` with tracing compiled out | yes: `JobSystem.{h,cpp}`, `WorkStealingDequeue.h` and `Allocator.h` contain no `try`, `catch` or `throw`, and the two `throw` statements in the subset (`Panic.cpp`, `CallStack.cpp`) sit under `__EXCEPTIONS` and abort otherwise |
| libfork (coroutine fork-join) | `v3.8.0` | MPL-2.0 (benchmark binary only, unmodified, not distributed) | header-only archive; coroutine workloads only | yes: `core/macro.hpp` sets `LF_COMPILER_EXCEPTIONS` from `__cpp_exceptions`, and with it 0 `LF_THROW` terminates instead of throwing |
| `std::thread` pool baseline | in tree | Donner's | one mutex, one condition variable, one shared FIFO; and a plain serial loop | yes, Donner code |
| Rayon | none | MIT or Apache-2.0 | Rust, another toolchain; cited, not benchmarked | not applicable |

**Workloads.** Each runs on every peer that can express it. Where a peer's natural form differs
from Donner's, the results show the difference beside the number: enkiTS expresses W1's K tasks
and W4's task set as one task set, which it partitions into ranges rather than one task per item,
so its time per item is not like for like; Filament limits a parent to 16,383 children and its
pool to 16,384 live jobs, so W4's 100,000-item task set runs on Filament in consecutive waves of
4,096 children, and it runs at most 32 threads, so it has no row above 32 participating threads;
Taskflow's W2 at a fixed grain is a loop over grain-sized chunks that its guided partitioner may
group further; in W5's external wake the enkiTS and Filament callers spin without running tasks,
so one participating thread fewer can take the task, and Donner's case is its non-worker form;
in W8, Taskflow starts the pass from one of its workers and enkiTS waits on independent task
sets rather than ones with a dependency on their parent; the `std::thread` baseline's waiters do
not run tasks, so it expresses only the flat workloads (W1's spawns, W2, W4's loop and W5's
external wake). Donner's coroutines cannot have two child
coroutines in flight from one parent, so W3 has no Donner coroutine form; a hybrid that spawns the
first child as a closure into an `AsyncTaskScope` and awaits the second as a `Task<T>` is reported
on its own row, outside the comparison.

- **W1, empty spawn and join.** One creator spawns K empty tasks (K = 1, 64 and 4,096) into one
  scope, or the peer's equivalent (`task_group::run`, child jobs, a subflow, a task set of size
  K), and joins; reports time per task. Includes the shape of Filament's
  `BM_JobSystemAsChildren4k`, and an unstolen and a stolen `Join` of two empty closures.
- **W2, `ParallelFor` over tiny bodies.** 1,000,000 iterations of a body costing about 5, 25 and
  100 ns, at grains 1, 16, 256 and 4,096 and the peer's automatic grain.
- **W3, recursive fork-join.** `fib(30)` with a serial cutoff of 0 and 12, and a balanced and an
  unbalanced (geometric, UTS-style) tree walk; closure and coroutine forms where the peer has
  coroutines (Donner `Task<T>`, libfork).
- **W4, uneven work.** A loop and a task set whose item cost is heavy-tailed (99 percent at 50 ns,
  1 percent at 50 us, fixed seed), measuring steal effectiveness.
- **W5, wake latency from idle.** After the pool has been idle for 10 ms, a thread that is not a
  pool worker submits one task that records a timestamp; reports submit-to-start latency,
  repeated 10,000 times with idle gaps; and the same from a worker's local push to a sleeping
  thief. Each W5 process warms up with 100 untimed samples, about 1 s, in place of a warm-up
  iteration, which would take as long as the timed one.
- **W6, single-thread overhead.** The W2 and W3 bodies with zero workers at run time, with
  threading compiled out, and at 1 worker, against the corresponding serial computation.
  Fibonacci uses the requested cutoff in every mode. The serial reference calls both
  branches directly. The one-worker run submits the root from a waiting thread. Each
  case verifies its result and work count separately from timing.
- **W7, scaling.** W2 (25 ns body), W3 and W8 at 1, 2, 4 and 8 participating threads and at the
  machine's full count. On Apple silicon, counts above the number of performance cores are
  reported but not gated.
- **W8, a Donner-shaped style pass.** A synthetic tree with the element counts of the 0072
  baseline documents (622, 4,425 and 5,137 elements, and 200 and 1,000 for the threshold), a
  per-element busy body calibrated to 5 us and to 1 us, parents before children, subtrees below
  64 elements walked with an explicit heap stack and larger ones spawned with `trySpawn`, started
  by a thread that is not a pool worker. It needs no 0072 code: the tree and the body are
  synthetic. Donner runs it in two forms (plain non-worker waiter, adopted waiter), and each peer
  in its natural form (oneTBB `task_group` from an arena-attached thread, Filament from an adopted
  thread, Taskflow `corun`, enkiTS task sets with a dependency on the parent). Reports pass time
  against the serial walk.

**Metrics.** Nanoseconds per task (W1, W3); items per second (W2, W4); p50, p99 and maximum wake
latency (W5); speedup and scaling efficiency, speedup divided by thread count (W7, W8); overhead
relative to serial (W6); idle CPU, the process CPU time consumed during a 1 s idle window after a
burst, from `getrusage` (W5); peak resident memory per peer (W3 unbalanced).

**Method.** All available peers and Donner build in one invocation at `-c opt` with the same
compiler, standard library and flags, exceptions off for all of them, with each peer's own
no-exceptions switch recorded with the results. The W6 compiled-out binary is
`//donner/benchmarks/tasks:task_scheduler_peer_bench_no_threads`, built through the compiled-out
configuration transition, so it can be selected beside the ordinary binary in the same invocation.
Pass either binary to `run_peer_bench --bench`; the compiled-out rows use the
`donner_compiled_out` peer name and retain their own serial rows. Each repetition of each
case launches a fresh process for that peer, which creates its pool outside the timed region, warms
up, runs once and exits, so only one pool exists at a time and an idle peer's spinning workers
cannot interfere. Thread counts are *participating threads*: pool workers plus the calling thread
when the peer lets it run tasks (Donner with an adopted thread, Filament with an adopted thread,
oneTBB's thread in `task_group::wait`, enkiTS's main thread, Taskflow's `corun`). Every peer is
configured to the same participating count, and every threshold below applies at 8 participating
threads unless it names another count. Each case warms up for at least 1 s in every process, runs 15
repetitions and reports the median and median absolute deviation with the minimum and maximum;
repetitions are interleaved across peers (each peer's first process, then each peer's second) so
thermal drift affects all of them alike. A quiet-machine gate runs before and after: the run is
rejected when the 1-minute load average exceeds 0.5 per core, when another process used more than 5
percent of a core during the run, or when the median of a fixed calibration loop moved by more than
3 percent between the two gates. On Linux the CPU frequency governor is set to performance where
the host's owner permits it, before the run (the driver does not change it), and the setting is
recorded. macOS offers no way to pin a thread to a performance core:
workers of every peer run at the user-interactive QoS class, which is a placement hint, and the run
records the power source, the thermal state and the performance and efficiency core counts. The
sleep primitive each peer actually uses on each platform is recorded beside its results.

**Platforms.** Apple silicon macOS on a machine with at least 8 performance cores, and Linux
AArch64 and Linux x86-64 on machines with at least 8 cores, with the hardware model, kernel,
compiler and every peer's pin recorded beside the results. The editor's threaded Wasm build runs
W1, W2, W5 and W8 for Donner only through three manual targets in a cross-origin isolated headless
browser: `//donner/editor/wasm/tests:scheduler_wasm_perf_test` covers W1, W2 and W8, and
`//donner/editor/wasm/tests:scheduler_wasm_perf_w5_external_test` and
`//donner/editor/wasm/tests:scheduler_wasm_perf_w5_local_test` each cover one W5 wake origin. Run all
three to obtain the complete browser matrix. Each writes a phase-tagged JSON attachment to the perf
test outputs. Each W5 target reports the median, p99 and maximum across all 10,000 samples
and progress every 1,000 samples. The browser targets use the editor's requested two workers. A target
fails only for an invalid computation, missing or wrong workload phase, wrong worker configuration,
missing isolation, or a bounded hang; no duration or throughput is a correctness gate. The
standalone browser module takes 15 in-process samples of each W1, W2 and W8 cell and one
10,000-sample W5 run per W5 process. These informational samples do not substitute for the native
driver's fresh-process, interleaved, quiet-machine acceptance method.

**Acceptance.** Medians are compared per platform. The best peer is the best *available* peer,
chosen per metric and per workload among the peers that built and ran on that platform,
excluding the `std::thread` baseline: the lowest time per task, the highest throughput,
the lowest p50 and, separately, the lowest p99, the lowest idle CPU, and the highest scaling
efficiency. For W1's spawns the best peer is chosen among the peers that spawn one task per item:
enkiTS's partitioned task set is not like for like there, so W1 is judged without it, and W1
against every available peer, enkiTS included, is reported beside the judged comparison. A
comparison that misses its threshold by less than the larger of the two median absolute
deviations is rerun once with 15 more repetitions, and the medians of all 30 decide; a
miss larger than that is a miss.

- W1, W2 at grains 1 to 16, and W3 with cutoff 0 (the tiny-task workloads): Donner is faster than
  the best peer, or within 5 percent of it with the reason recorded here.
- W2 at larger grains (the peer's automatic grain included), W3 with cutoff 12, the tree walks,
  W4 and W7: Donner is within 10 percent of the best peer, and its scaling efficiency at 8
  threads (its own 1-thread time over its 8-thread time, divided by 8; for W8 the serial walk's
  time) is within 10 points of the best peer's.
- W5: Donner's p50 is within 10 percent and its p99 within 25 percent of the best peer's, and its
  idle CPU is no higher than the best peer's plus 1 percent of one core.
- W6, the disabled mode: with zero workers at run time and with threading compiled out, Donner is
  within 2 percent of the plain serial loop; at 1 worker, within 10 percent.
- W8: Donner with an adopted waiter is within 3 percent of the fastest peer's natural form, or
  faster; the non-worker form's result is recorded, both for 0072's threshold calibration and to
  decide whether adoption stays (see [Open Questions](#open-questions)).
- The absolute goals under [Goals](#goals) still hold.

**Unavailable peers.** The results list every peer that was not built or not run on a platform,
and why (for example, no exception-free build), next to the thresholds it would have taken part
in, so a result against fewer peers is never read as one against all of them.

**When a threshold is missed.** A miss is a finding, not a footnote. The design changes (a
protocol, a data structure or a default) until the threshold is met, or the miss is recorded under
[Open Questions](#open-questions) with the measured data, the suspected cause and what was tried.
Nothing is waived silently, and S6 is not done while a miss is in neither state. Peer numbers in
this document come only from these runs or from cited sources, labelled as the source's own
claim.

For short W1 operations, each sample measures 4,096 tasks in groups of the selected size
or 256 complete joins. Both W5 phases verify execution on a worker. The local-push case
also verifies that the second branch runs before the first is released. Each phase records
the browser version, the requested and actual worker count, and the complete case list.
Store the three JSON attachments together so that a partial result is visible.

## Security / Privacy

The scheduler runs only code the process supplies; its untrusted-input exposure comes from
clients that size work from documents.

- **Bounded queues.** Live task records are capped per creator, wherever they are queued:
  `maxTasksPerCreator` per worker and adoptable slot, and `maxExternalTasks` for all other threads
  together, so the scheduler holds at most `(workerCount() + adoptableThreads) *
  maxTasksPerCreator + maxExternalTasks` records, known at construction. Past a cap work runs
  inline (or `trySpawn` returns false), and draining work into the global queue does not reset a
  cap, so a client that spawns per document element cannot exhaust memory through the queues.
  Coroutine frames are bounded by their clients, and the frame pool bounds only retained memory.
- **Bounded recursion, or a named stop.** Helping past the margin is handed to a shallow worker
  when one exists; otherwise the last awake worker stacks queued work, which for waiting tasks is
  bounded by how many are queued at once, as described under worker stacks, and the stack-floor
  check turns exhaustion into a named release assertion instead of an overflow. Coroutine chains
  use symmetric transfer, and `ParallelFor` splits iteratively.
- **Memory pressure.** Task records come from the per-creator pools above and are reused; frame-pool
  growth is charged to the scheduler's own counters and bounded; an allocation failure aborts, as
  everywhere in Donner.
- **Isolation.** Tasks never take document guards, so a client bug cannot deadlock or reorder
  document access across threads.

## Testing and Validation

- **Deque stress** (`//donner/base/tasks:deque_tests`): one owner pushing and popping against
  several thieves; every item is taken exactly once. CI runs it in the native lanes of the main
  workflow whenever the affected-target selection includes it: trusted pull requests use the
  self-hosted Linux arm64 lane when it is enabled, which normally also runs its macOS variant
  through remote execution, and other runs, including trusted pull requests while it is disabled,
  use the hosted Linux x86-64 and macOS lanes. Its ThreadSanitizer variant,
  `//donner/base/tasks:ci_tsan_deque_tests`, runs in the same native lanes on Linux; it checks the
  sequentially consistent form, and the stress cases of the Le et al. form skip themselves there.
- **Deque orderings no available host distinguishes.** On Linux ARMv8, Apple silicon and x86-64
  Linux hardware, weakening each of these to relaxed leaves every deque test green, so they are not
  tested: in the Le et al. form, the acquire loads of top in `push` and in `steal` (in `steal` the
  fence that follows orders it), the release half of the compare-and-swap in `steal` (with the
  acquire in `push`, these guard against load buffering, which no host shows), and the sequentially
  consistent success ordering of the compare-and-swap in `take`. Removing the sequentially
  consistent fence in `steal` is also undetected: ARMv8 and x86-64 are multi-copy atomic, so there
  an acquire load of top followed by an acquire load of bottom already gives the ordering, which the
  C++ model and POWER need the fence for. A sequentially consistent fence weakened to release is
  indistinguishable on ARMv8, where both compile to the same barrier. The mutants that the tests
  catch, on at least one of those hosts or under ThreadSanitizer, are these. In the Le et al. form:
  the release fence in `push` removed or weakened to acquire, the fence in `take` removed or
  weakened to acquire, the acquire load of bottom in `steal` made relaxed, the compare-and-swap in
  `take` removed or replaced by a store, and the one in `steal` replaced by a store. In the
  sequentially consistent form: the bottom stores in `push` and `take` and the bottom load in
  `steal` made relaxed, the top load in `take` made acquire and the top load in `steal` made
  relaxed. Its top load in `push` was not mutated. On the x86-64 host, which reorders only a store
  with a later load, the tests catch removing the fence in `take` and the compare-and-swap removals
  and replacements, and the other ordering mutants survive. A compare-and-swap made relaxed compiles
  to the same code there, because every compare-and-swap on x86-64 is a locked, fully ordered
  instruction. The survivors not listed above as undistinguished are caught on ARMv8 hardware or
  under ThreadSanitizer.
- **Parker and record pools** (`//donner/base/tasks:parker_tests`,
  `//donner/base/tasks:task_record_tests`): single-thread model tests of every operation and
  boundary, including the epoch crossing the sign bit and its full wrap at both word widths, the
  record bound, reuse and closure storage; deterministic
  interleavings through test hooks; and stress with the real platform wait and again with delays
  injected into each race window. The parker's interleavings run against a model of the kernel wait
  queue in which only a notify wakes a blocked waiter: a wake before the waiting bit is set (the
  re-check sees it and nothing is notified), between the bit and the re-check, between the re-check
  and the wait (a notify, and the wait returns at once), after the sleeper blocked (only the notify
  wakes it), and a change while the condition is still false (a spurious wake). Its stress cases are
  a ping-pong synchronized by the parker words alone over plain payloads, a `parkUntil` ping-pong,
  and concurrent wakers whose changes must all survive the sleeper's own read-modify-writes. The
  return stack's interleavings are a return during the creator's take, a return not yet published
  when the creator reaches its bound, two racing returns, and a head taken, reused and returned again
  while another return holds it; its stress hands records to four threads that return them while
  the creator reaches its bound every round, and the external pool's bound is checked with the
  whole bound held while another thread allocates, which must get the inline fallback, and under
  contention, where the records out at once never exceed it. In AddressSanitizer builds a test
  checks that a free record is poisoned and that touching one fails. Both components use
  read-modify-writes and no standalone fence, so ThreadSanitizer checks them fully, in their
  `ci_tsan_` variants in the native CI lanes on Linux.
- **Parker in a threaded WebAssembly build** (`//donner/base/tasks/wasm:parker_futex_probe_test`):
  a module built in the editor's configuration wraps `emscripten_futex_wait` and
  `emscripten_futex_wake` and counts the calls on one parker's word. A partner thread parks, the
  main thread waits until the partner is inside the futex wait, then makes its condition true and
  unparks it, which must find the waiting bit and wake it through the futex, with exactly one wait
  and one wake on the word; a 500-round ping-pong between two parkers follows. The threads turn
  off cancellation, because Emscripten slices a cancelable thread's futex wait and re-compares
  the word, which would hide a lost wake as a slow poll. With the parker on `std::atomic::wait`
  the partner never reaches the futex wait and the probe fails at the hang guard; a wake that
  wakes nobody, or a wait that does not sleep, fails the exact counts.
- **The editor's scheduler in WebAssembly** (`//donner/editor/wasm:editor_scheduler_probe_test` and
  `editor_scheduler_failed_start_probe_test`):
  two threaded test modules built like the editor's, with `main()` on an application pthread that
  is the GPU owner and the editor's futex-wait adapter linked in, create the scheduler from
  `EditorWasmTaskSchedulerOptions()`. They wrap the GPU-owner query at link time and require every
  worker to have reached the adapter and been told it is not the owner, which is the adapter's
  pass-through branch, before running 64 tasks. The first gets both workers; the second refuses
  the second worker's thread start and must run with one. Each prints the heap the scheduler holds.
- **Parker and return-stack orderings.** Under ThreadSanitizer, on Linux ARMv8, Apple silicon and
  x86-64 Linux, the tests catch each of these weakened: the release of a parker change made
  relaxed, the waiting bit's `fetch_or` made relaxed or release, the wait's loads made relaxed, and
  the return stack's release compare-and-swap and acquire exchange made relaxed; each is a race on a
  payload or a record that only that ordering publishes. Natively those mutants survive on Apple
  silicon and x86-64; on Linux ARMv8 the relaxed `fetch_or` was caught in one run, as a lost wakeup
  in the `parkUntil` ping-pong, and survived another, so natively it is caught only by chance. The
  waiting bit's `fetch_or` made acquire survives everywhere: the handshake alone needs only its
  acquire half, because the sleeper and every waker change the one word with a read-modify-write
  and so meet in its modification order. It stays sequentially consistent in the code and in the
  orderings table, because that argument holds only while no waker loads the word to decide
  whether to change it: such a load against the `fetch_or` is a store-buffering pair that needs
  sequentially consistent operations on both sides, and keeping the stronger ordering costs
  nothing measurable on a path taken once per sleep. The protocol mutants
  are caught natively on all three: a notify skipped unconditionally (the blocked-sleeper
  interleaving), made unconditional (the no-waiter counter) or issued before the change (the
  interleaving that holds the waker between its change and its notify), the re-check after the waiting bit
  removed (the interleaving where the wake lands before the bit), the bit cleared by a load and a
  store (a lost change under concurrent wakers), a change that does not advance the epoch, the
  return published by a plain store (two racing returns) or taken by a load and a store (lost
  records in the stress), a missing take at the bound, an off-by-one bound, a reused record not
  cleared, the external pool's lock check removed, and the release assertions for a second sleeper
  on one parker and for the double returns a release build detects removed (their death tests).
  With AddressSanitizer, removing the poison of free records is caught.
- **Scheduler core** (`//donner/base/tasks:task_scheduler_tests`): the zero-worker inline mode;
  spawns from threads that are not workers and from workers, at 1 and 4 workers, each run exactly
  once; the global queue first in, first out; `trySpawn` declining at the external bound, the record
  bound and a full deque, with `spawn` then running inline; a worker with endless local work still
  taking a global entry within 61 tasks; an idle worker stealing a busy one's entry; and the steal
  order visiting every other worker once. Deterministic interleavings through `SchedulerTestHooks`
  cover both store-buffering pairs: a publish before the sleeper's decrement, seen by its re-check;
  a publish after the sleeper's re-check, which must wake it; a sleeper's self-wake racing a
  publisher's wake, counted once; and shutdown before and after the sleeper stores asleep. Stress
  submits one task at a time from a thread that is not a worker, so that every task is a publish
  racing a sleep, runs several submitters at once, and destroys schedulers while their workers go to
  sleep, each with no hooks and with delays injected at every step; a lost wakeup or a lost shutdown
  fails at the hang guard, and the destructor asserts that the awake count equals the workers whose
  state is awake. Every case passes pinned to one CPU. Each protocol step was observed red with it
  broken, deterministically and under injected delays: the sleeper's re-check of queued work or of
  the stop flag removed, the publisher's wake removed, a failed swap counted, the self-wake after
  the wait removed, the waker's parker change removed or made only on a successful swap, the
  periodic outside take, the steal from other workers, first-in first-out order, the deque fullness
  check and the idle loop's stop check. An idle worker sleeps only after its own take finds an empty deque.
  The worker-scope tests below cover a nonempty drain. Eight mutants that weaken one sequentially
  consistent operation of the two
  pairs survive these tests, natively on Linux ARMv8 and under ThreadSanitizer: the publisher's
  increment of the queued count made release; its read of the awake count made acquire; the
  sleeper's asleep store made release; its decrement of the awake count made release; its re-check
  of the queued count made acquire; the destructor's exchange of the stop flag made release; the
  sleeper's re-check of the stop flag made acquire; and the swap's compare-and-swap made
  acquire-release, acquire on failure. ThreadSanitizer does not model store buffering, so it never
  produces the forbidden outcome. On the base ARMv8 instruction set the build targets there, each
  weakened acquire load is the same load-acquire instruction as before, the weakened
  compare-and-swap keeps both its acquire and its release halves, and a weakened release store or
  read-modify-write is still a store-release that the architecture keeps in order with the
  load-acquire after it, so none of the eight can reorder the store before the load. On x86-64 every
  read-modify-write is a locked instruction whatever its ordering and an acquire load is the same
  plain load, so seven of the eight change no ordering there; the asleep store alone becomes a plain
  store instead of an exchange, but the locked decrement of the awake count right after it drains
  the store buffer before the stop flag is read. That mutant survived 4,000 iterations of the
  shutdown stress with injected delays, and 16,000 without, on x86-64. These survivals come from the
  instruction sequences the current code compiles to, not from the memory model: each of the eight
  operations is one half of a store-buffering pair, which the C++ memory model allows to reorder
  unless both halves are sequentially consistent, so all eight stay sequentially consistent by
  specification, and a surviving mutant is no licence to weaken one. In particular, the asleep store
  is equivalent to a release store on x86-64 only because the locked decrement of the awake count
  sits between it and the read of the stop flag; moving or removing that decrement would make a
  weakened store a real store-buffering bug.
- **Scopes from threads that are not workers** (`//donner/base/tasks:task_scope_tests`,
  `//donner/base/tasks:parker_pool_tests`, `//donner/base/tasks:scope_main_thread_exit_test`): zero
  workers (spawns run inline, `trySpawn` declines, `wait` returns at once, `Join` runs `a` then
  `b`); a non-worker's tasks each run once on a worker, at 1 and 4 workers, and so do flat spawns
  from the scope's tasks; closures that outlive the spawning statement have all run and been
  destroyed, and every record is back in its pool, when the wait returns; a spawn declined at the
  external bound or past a full deque runs inline and is not counted; a scope filled to the external
  bound is not complete until every task ran; and `Join` from a non-worker runs `a` on the caller
  and `b` on a worker. Deterministic interleavings through `SchedulerTestHooks` hold the creator
  before its waiting bit while the last task finishes, so its re-check must see zero; hold it after
  its re-check, so the finisher's change must end its wait; hold the finisher between its decrement
  and its parker change while the creator returns and destroys the scope; hold a publisher between
  its push and its read of `awake` while its task runs, so the count must already include the task;
  and pass a parker slot to a new thread while a finisher of the old thread's scope still holds it,
  which must be one spurious wake followed by another sleep. The `ParkerPool` cases cover distinct
  slots at stable addresses, one parker per thread and scheduler, slots returned at thread exit, the
  sweep, and, at 1, 2 and 4 workers, a scheduler destroyed before a thread holding its parker exits
  and one thread using 1,000 schedulers in turn (at most 2 live pools after each registration, 1 at
  the end); that last case is the slowest, under 3 s under either sanitizer. Stress runs one task
  per scope, and several creators at once with flat spawns, with no hooks and with delays injected
  at every step. Each step was observed red with it broken: the creator's re-check after its waiting
  bit removed (the interleaving, and every injected-delay stress case); the finisher's parker change
  removed; the change made before the decrement; the count taken after the publish (the scope's
  below-zero assertion fires); the record returned after the decrement; the wake word placed inside
  the scope (a heap use after free under AddressSanitizer); `Join` running `b` inline; the assertions against a wrong-thread wait
  and scheduler destruction with a live scope removed; and in the pool, the sweep, the close, the slot
  return at thread exit, the free-list removal and the per-thread lookup each removed, and the
  thread's entry holding a non-owning pointer (the pool's in-use assertion fires before any use
  after free). Under ThreadSanitizer, the finisher's decrement made relaxed, or either of the
  creator's loads of the count made relaxed, reports a race on a task's result. Two ordering mutants
  survive there: the decrement made release only, because the synchronous finisher only
  publishes the task's results and the asynchronous finisher handles join registration separately; and
  the closed flag made relaxed: a thread that sees a pool closed only returns its slot, under the pool's mutex, and drops its reference, so nothing is
  published through the flag today. The release and acquire in the table are kept by choice, at no
  measurable cost on a path taken once per registration; relaxing them requires re-checking that no
  reader of the flag depends on the workers' last writes. Natively on Linux ARMv8 every ordering
  mutant survives. Linux pull-request CI selects the package's `ci_tsan_` and `ci_asan_`
  variants through the same affected-target graph as the native tests.
- **Scopes on workers** (`//donner/base/tasks:worker_scope_tests`): nested scopes and joins at
  1, 2 and 4 workers, the saved deque bottom, stealing and helping, cooperative stop, and
  destruction of a skipped closure before completion. Tests that require a thief keep idle
  workers searching or hold them at a sleep hook until publication. The Linux ARMv8 native build measures 1008 bytes per nested synchronous
  scope and 880 bytes per help level. The test prints both measurements for each configuration.
  - A worker creator first pushes its synchronous scope's task locally or runs it inline. A thief must take every
    older entry before stealing that task, including entries below the creation watermark. Until
    the first steal, flat spawns into that scope are local too. Rule 1 handles remaining entries
    above the watermark. Thus ordinary waits do not produce a nonempty drain. Coroutine
    resumptions do not carry a synchronous scope's count. An adopted slot's drain on release
    concerns a different deque. The peer test exercises the worker's defensive drain.
  - Two nested stolen joins exercise both last-awake actions using ordinary submissions. The
    inner finisher completes before its creator stores asleep. The test holds that creator after
    its decrement, with a zero count still to recheck. An outside publish before the outer
    creator's decrement leaves a shallow sleeper for hand-off. A publish after the decrement
    wakes the shallow worker itself, so the outer creator can take the task past its margin.
  - The step-4 zero-count check acquires task results even when the finisher has not yet woken
    the creator. Relaxing that load produces a race in the TSan variant when the finisher is
    held after decrement. The asleep store and the awake decrement retain sequential consistency
    for the store-buffering pairing with a publisher even on machines where their weaker
    orderings are indistinguishable. The test peer also disables the last-awake rule to exhibit
    queued work left behind with the whole pool asleep.
- **Worker stacks** (`//donner/base/tasks:worker_stack_tests`): at 1 and 4 workers, a task's frame
  lies inside its worker's recorded bounds, which have the configured size and end at the top of the
  platform's stack, and a task starts near the top; a stack larger than any platform's default for a
  new thread is granted; the stack left falls by the frame size at each level of a recursion and is
  zero, never negative, at or below the floor; the main thread and threads that are not workers
  report no worker stack; a recursion that needs 384 KiB, stopped by the accessor rather than by an
  overflow, fits on a 1 MiB worker stack and not on a 256 KiB one; a task started with less than the
  reserve left fails the release assertion (a death test that reaches the worker's task path at
  depth through the test peer; `worker_scope_tests` reaches it by helping); and a stack below the
  minimum is rejected. Each was observed red with its step broken, natively and under both
  sanitizers: the floor check removed, the platform's whole stack counted, the size never passed to
  the platform, the accessor unclamped, a non-worker reporting a stack, the minimum not enforced,
  and the size not rounded to pages. The position taken from a local's address instead of the frame
  address is red only under AddressSanitizer, where it trips the floor check, and equivalent
  elsewhere. `worker_policy_tests` injects failed starts at the thread-creation boundary,
  checks that successful workers have contiguous indices, and checks inline behavior when every
  start fails. Its startup interleaving exercises publication of the final roster.
- **Default scheduler** (`//donner/base/tasks:default_task_scheduler_tests`): each case runs in
  a child process of its own, because the state is process-wide. First use creates one scheduler
  with the default options; the last configuration before first use wins, and configuration after
  creation or shutdown is refused. With zero workers every spawn runs on the caller. Shutdown
  joins the workers (on Linux both worker threads then exit; a parked worker never does), a later
  use fails a release assertion, and shutdown with a live scope fails the scheduler's assertion.
  Two first callers get one scheduler: a creation hook holds the first caller inside the creation
  lock and delays it until the second has started. A caller that learns of the scheduler only
  through a relaxed flag sees it constructed; with the fast path's acquire load relaxed,
  ThreadSanitizer reports a race on its state. A configuration that another thread's first use
  learns of only through a relaxed flag still reaches the scheduler; without the lock in the
  configure call, ThreadSanitizer reports a race on the stored options.
- **Coroutine tests** (`//donner/base/tasks:task_tests`,
  `//donner/base/tasks:async_task_scope_tests`): lazy single-consumer ownership, nested results,
  bounded native stack depth during symmetric transfer, over-aligned frame storage, cross-thread
  frame return and the retained-byte limit, schedule from a non-worker, asleep-worker wake and
  full-deque fallback, and joins at 0, 1 and 4 workers. The join hooks hold both sides of
  registration through relaxed flags that do not publish the payload or resume handle. They
  let a worker resume and destroy the scope and its scheduler before an external registrant
  returns from `await_suspend`. A foreign coroutine test observes an incomplete join before
  enqueue, then a completed join after resumption. An empty synthetic scope checks the
  destructor's completion requirement at zero count. At 1 and 4 workers the stop tests hold every
  worker at its first search, request a stop with the scope's tasks queued, and check that each
  closure is destroyed unrun and its record returned, both when the join suspends and the last
  skipped task resumes it and when every skip finishes before the join's first load; a running
  task polls a stop requested from another thread during the join; an inline spawn at zero
  workers still runs; and a seeded join discards only the stopped scope's tasks.
  A 64-link chain samples the same worker stack position at the leaf and in each resumed
  parent. On 64-bit Arm Linux the span is zero bytes with symmetric transfer and 25,600
  bytes when final suspension resumes the continuation inline, above the 256-byte test limit.

  Observed red with the outside wake, full-deque fallback, final enqueue or count decrement
  removed, suspension on zero workers or a zero count, eager Task start, a second await or join
  allowed, scope reopening allowed, flat spawns rejected during join, an ownership or shutdown
  assertion removed, and retention made unbounded or exact-size reuse removed.
  AddressSanitizer reports a use after free if an outside publisher touches its scheduler after
  the coroutine resumes. ThreadSanitizer reports races with the join CAS failure or initial
  zero-load ordering weakened to relaxed, the CAS success ordering weakened to acquire only,
  or the finisher decrement weakened to either acquire only or release only.
  A handle publication moved after the join flag survives native tests and is caught by
  ThreadSanitizer.

  Dispatch uses one work-kind branch so both queues can carry frame-backed resumptions without
  allocating separate task records. The size-only coroutine allocation interface requires
  deriving an alignment from the frame size. The pool charges the requested bytes, including
  the trailer and its padding. Any additional heap space needed by the allocator to honor the
  alignment is allocator-dependent and outside that budget.
- **Scheduler test matrix.** Exercise scopes, `Join`, loop coverage, cancellation, nested scopes,
  coroutine joins and applicable shutdown assertions at zero, one and four workers and in seeded
  mode. Seeded coverage includes admission, cancellation, replay, nested joins and coroutine
  joins. Real concurrency and parking interleavings require physical workers. Keep additional
  applicable combinations open until their named cases execute.
- **Parallel loops** (`//donner/base/tasks:parallel_for_tests`): the public entry point covers
  inline, queued, worker-origin and bounded-admission paths. Empty ranges make no calls, reversed
  bounds fail a release assertion, and zero grain uses one before applying the chunk cap.
  Guarded interleavings force repeated steals down to the grain floor, delay the root until the
  scope joins, and bring two shared-cursor workers to a claim together. Linux CI also runs the
  ASan and TSan variants. The scaling benchmark checks a million independent outputs against the
  inline result and reports the four-worker median for each partitioner from an idle pool.
  The `parallel_for_scaling_bench_build` target keeps the manual benchmark compiled in ordinary
  Linux and Darwin CI without executing its timed samples.
- **Seeded replay** (`//donner/base/tasks:seeded_scheduler_tests`): repeat the same submissions
  with the same seed, compare distinct seeds, fill the caller's record pool, and exercise nested
  synchronous and coroutine joins. A flat backlog with nested joins checks that independent
  sibling bodies run at depth one. `parallel_for_tests` compares the adaptive range trace
  across requested hardware counts and checks output coverage in both strategies.
- **Injected-delay race tests.** Test hooks delay a worker at chosen points (between the sleep
  decision and the sleep, between steal and run, before a scope's final decrement, between a
  creator's re-check and its parker wait, between a global-queue push and the publisher's read of
  `awake`, between an adopted push and its read of `awake`, between a sleeper's decrement and its
  re-check, between the final decrement and the parker change with the scope destroyed at once,
  and between a drain and the sleep). Each race test
  was observed red with the matching protocol step deliberately broken before it counts as
  coverage.
- **Fuzzer** (`//donner/base/tasks:task_scheduler_fuzzer`): decodes a random fork-join program
  of about 100 nodes at most and depth 6: `TaskScope` spawns, `Join`, `ParallelFor` over up to
  512 items with a decoded grain, and coroutines whose `AsyncTaskScope` spawns or awaits nested
  coroutines, each scope with an optional stop requested at a decoded point. Spawns go through
  `trySpawn` and run inline when it declines; the decoded options can shrink the deques to 2 to
  16 entries and the record pools to the same size or four times it, so that both fallbacks run
  with workers too. Every node writes
  its own plain output slot and counts its runs atomically. The program runs with zero workers,
  twice in seeded mode with the same seed, and with 1 to 4 real workers. The zero-worker run
  must equal sequential evaluation exactly, since every spawn runs inline. In the other runs a
  queued child of a scope that requested a stop is skipped in seeded mode and, with workers, when
  it was queued after the stop, and may be skipped when it was queued before; an inline spawn or
  an awaited coroutine always runs. A skipped node's whole subtree must be unwritten, and every
  other node must hold its sequential value, written exactly once. The two seeded runs must start
  the same nodes and loop subranges in the same order. The checked-in corpus replays on every pull request, and the Fuzz
  workflow soaks it under AddressSanitizer.
- **ThreadSanitizer variant** reachable from `//...` through a configuration transition, covering
  the scheduler tests, the deque tests on the sequentially consistent form, and the parallel and
  render-worker tests of the landed clients. The native CI package finalizer (`build_defs/rules.bzl`) reads
  `SANITIZER_VARIANT_PACKAGES` in `build_defs/sanitizer_variants.bzl`. Every eligible test in
  `//donner/base/tasks` receives `ci_tsan_` and `ci_asan_` variants. The style package opts in
  only `//donner/svg/components/style:ci_tsan_style_parallel_tests`, the benchmarks package
  only `//donner/benchmarks:ci_tsan_css_cascade_renderer_options_tests`, and the editor tests
  package only `//donner/editor/tests:ci_tsan_render_worker_tests`. The variants use the
  matching sanitizer flags through a configuration transition and enter the native CI invocation
  through ordinary Linux affected-target selection. `//build_defs:sanitizer_variants_tests` checks
  the configuration flags against `.bazelrc` and verifies each client's selection policy.
- **Both modes.** The default build runs threaded. The compiled-out variant
  ([Configuration](#configuration)) runs the scheduler tests, the renderer's tests and every
  client's tests with threading compiled out; the symbol check over Donner's object files of
  [Renderer threading](#renderer-threading) compiles threading out through its own transition. Client differential tests assert bit-identical
  output between their serial and threaded runs.
- **No deadlines.** Tests assert ordering and counts; generous hang guards turn a deadlock into a
  named failure.
- **Each invariant and the CI target that fails when it breaks.**
  - Queued work always has an awake worker, no lost wakeup, the waiting bit never skips a needed
    notify, `awake` and `searching` correct at quiescence, the record bounds, the fairness bound,
    and the scope and adoption lifetime assertions: `//donner/base/tasks:task_scheduler_tests`
    (the liveness, injected-delay, bound, fairness and death tests above, each observed red with
    its protocol step broken), and the same tests in the ThreadSanitizer variant of Milestone S4.
  - A parker change is never left unnotified for a sleeper that will wait, no change is lost, the
    record bounds hold, and every returned record comes back exactly once:
    `//donner/base/tasks:parker_tests` and `//donner/base/tasks:task_record_tests`, each race
    observed red with its step broken; under ThreadSanitizer, their `ci_tsan_` variants on Linux.
  - Every item is taken exactly once from a deque: `//donner/base/tasks:deque_tests`, on both deque
    forms in the native CI lanes, and on the sequentially consistent form under ThreadSanitizer, in
    `ci_tsan_deque_tests` on Linux.
  - Results equal sequential evaluation: `//donner/base/tasks:task_scheduler_fuzzer`.
  - The stack-floor check stops the process with a named failure: a death test in
    `//donner/base/tasks:worker_stack_tests`, and one in `//donner/base/tasks:worker_scope_tests`
    that reaches it through helping. It is a release assertion, so it is enforced in every build,
    not only in debug ones.
  - Peers are never linked into a shipped target:
    `//donner/benchmarks/tasks:peer_dependency_audit_test`, configured dependency audits of
    `//:donner`, `donner-cli` and the native editor.
  - No thread symbol in Donner's own objects when compiled out:
    `//donner:threading_symbol_check_test`, which compiles threading out through its own
    transition, in the native CI invocation, with `//donner:threading_symbol_allowlist_test`
    holding its allow list empty, and
    `//donner/svg/renderer/wasm:threading_symbol_check_test` in the Wasm CI job.
  - The plain Wasm module's transition is reviewed: `build_defs/check_variant_transitions.py`.
  - Identical output in `Dedicated` and `Inline`: the render-worker tests
    (`//donner/editor/tests:render_worker_tests`) and the editor's replay
    golden tests, in both modes.
  - Bit-identical client output at every worker count: each client's differential tests, the
    first being 0072's `//donner/svg/components/style:style_parallel_tests`.
  - The debug-only checks (the in-task flag that rejects document guards and blocking helpers
    inside tasks, and the Asyncify entry-point assertion) are diagnostic tooling, not guarantees:
    they run in the debug configurations of the targets above and in the sanitizer lanes.

## Candidate Clients

A survey of `origin/main` for places the scheduler applies, besides style, ranked below. The
maintainer has decided that tiny-skia's internals stay single threaded and that the renderer's
multithreading is focused on Geode, so the ranking covers Geode and the stages both renderers
share (parsing, style, shape computation, image decode, text). **Every benefit below is
unmeasured** unless it quotes a number the tree already records, and every size is the survey's
estimate in engineering days, including tests and review fixes. Each client keeps a correct serial
path and runs the same code inline at zero workers. Each one is designed in its own document;
none is in this document's estimate.

| Rank | Client | Unit of work | Shared state to handle | Days | Benefit |
| ---- | ------ | ------------ | ---------------------- | ---: | ------- |
| 0 | Style traversal (0072 Part D) | a subtree of about 64 elements | solved in 0072 | per 0072 | 0072 measures style at 3 to 159 ms per pass |
| 1 | Geode geometry prefetch | one draw whose path-cache lookup would miss | cache-component emplace, geometry budgets, encode counters, lazy caches on `ComputedPathComponent` | 1 to 2, then 8 to 12 | unmeasured; scales with cache misses (first frame, zoom bucket change, new shapes) |
| 2 | Shape-pass path-data parse on load | one `<path>` whose spline is stale | `ComputedPathComponent` emplace and listeners, geometry budget, warning order, `RcString` | 4 to 6 | unmeasured; the shape pass's own comment calls the parse its most expensive step |
| 3 | Image decode | one admitted `<image>` | fetch cache, budgets, `LoadedImageComponent` emplace | 3 to 5 | unmeasured; documents with several raster images |
| 4 | Glyph outline encode | one new unique glyph | FreeType face per font, glyph cache, text budget | 4 to 6 | unmeasured; likely small, residency already dedups |
| 5 | Web font decode at load | one `@font-face` source | font registry entities, lazy loading, font budgets | 4 to 6 | unmeasured; would decode faces never used |
| 6 | Style-source annotation parse | one detached parse | none new; needs a pollable completion | 1 to 2 | no speedup; removes the editor's `std::async` thread |
| 7 | Animated GIF export pipelining | quantize and encode frame N while N+1 renders | encoder frame order | 2 to 3 | unmeasured; niche export path |
| 8 | Thumbnail and font-preview prepare | one preview document | document owner-thread binding, one renderer and device | 5 to 8 | low: the lane is GPU and pipeline-compile bound |

**First clients after style**, in order:

1. **Geode geometry prefetch.** On a frame with path-cache misses, compute the missing fill and
   clip encodes and stroke outlines with their encodes on workers before the serial draw walk,
   which then consumes them instead of computing them inline. `GeodePathEncoder::encode` is static
   and reads only its arguments, and `Path` is documented immutable, so results are bit-identical
   whichever thread computes them; recording stays serial on the render thread. Tasks read through
   a `const Registry&` into a side table, the serial walk does every emplace and budget charge in
   order and drops results it refuses, the prefetch is bounded by the frame's remaining geometry
   allowance, and draws whose transform a pre-pass cannot know (pattern tiles, markers, masks)
   simply miss and encode inline. It starts with an encode-time counter and a cold-load and
   zoom-bucket benchmark, because no CPU timing of encode or stroke expansion exists in the tree;
   0061 records `pathEncodes == 0` on an unchanged frame, so the steady state gains nothing and
   the choice must rest on that measurement.
2. **Path-data parse on load.** Serial collection of each stale `<path>` with a view of its data,
   parallel parse into per-entity slots, serial commit in the existing storage order with the same
   budget calls and warnings, so listeners and warning order do not change.
3. **Image decode.** Fetch, header probe and budget admission stay serial in document order; the
   `stbi_load_from_memory` decodes run in parallel into slots; the emplace and the failure records
   are committed serially. Whether stb_image's failure-reason global is thread-local in this build
   is to be verified first.

**Unsafe, or not worth it:**

- **Geode command encoding, residency, uploads and pipeline creation**: unsafe. A device is used
  from one thread at a time, parameter writes ahead of the draws in one submit mean the last write
  wins for every draw (0061, "Do not parallelize Geode command encoding"), and
  `GeodeResidentSlab`, `GeodeBufferPool` and `GeodeGlyphCache` are documented not thread safe.
- **Compositor layer and tile raster**: unsafe for the raster, which is GPU work on one device
  with renderer state carried across composes; it is fed by client 1's prefetch over the union of
  the dirty layers instead.
- **Text shaping and glyph outline extraction**: an `FT_Face` is not safe for concurrent use, and
  HarfBuzz font entries are created lazily with a registry emplace; per-worker faces and a cache
  redesign are not worth it without a measurement.
- **Layout, paint-server, filter-graph and shadow-tree systems**: lazily memoized components,
  structural emplaces and small per-entity costs; not worth a parallel region.
- **XML and stylesheet parsing**: parsing creates entities as it goes, and sheets are small.
- **Hit testing and marquee selection**: a linear scan with early exit; a spatial index is the
  fix, not threads.
- **Tests and tools**: process-level parallelism (Bazel sharding, a forked child per suite case,
  libFuzzer jobs) is already the right tool.
- **Out of scope by maintainer decision**: tiny-skia internals, including 0061's CPU filter row
  bands (whose evidence is strong but benefits only the CPU backend), the prepare stage of 0060,
  and row-band rasterization, composite and mask passes. Listed so the reasoning is not lost.

Every client that touches the document's ECS registry inherits one rule from an evaluation done
for 0072 Part D: EnTT's registry is not safe for structural changes (entity creation, emplace or
remove, first use of a component type) from several threads, and making it safe would mean
forking EnTT at several times the per-lookup cost with nondeterministic iteration order. Clients
therefore do structural work before a parallel region, give tasks read-only registry access and
pre-existing slots or per-worker buffers to write, and commit serially. Phases that create
entities (shadow-tree instantiation, shapes) would need per-worker command buffers applied at a
sync point in an order derived from the tree; that is a separate future facility, not part of this
scheduler.

The style pass uses one flat `TaskScope::trySpawn` traversal: a task computes the parent's style
before submitting its child subtrees. Only the pass owner waits. At the 64-element grain a
registry lock on every task entry would serialize context lookup. The pass can bind a stable
scratch context to each executing thread once and cache the binding in thread-local storage,
keyed by a unique pass generation. Keep contexts alive through the join. On every task entry,
assert that the context is free, mark it in use, and clear it on exit. A declined spawn continues
on the current explicit stack with the existing context. The entry assertion catches a style task
that waits and runs nested work.

## Alternatives Considered

- **A renderer-owned pool as in 0061.** Correct for filters, but each feature would need its own
  or would reach into the renderer for it; a base facility gives every client one scheduler.
- **A third-party scheduler (oneTBB, Taskflow, libunifex).** Mature, but each would be a new
  dependency measured against the Wasm size ceilings, would have to build under
  `-fno-exceptions` and as an inline-only Wasm library, and would still need the seeded
  deterministic mode the tests rely on. None of those fits is established, while the core needed
  here (a deque, a sleep protocol, scopes and two awaitables) is small. They remain the yardstick:
  the [peer benchmarks](#peer-benchmarks) build them as benchmark-only dependencies, so the
  decision to build rather than adopt is held to measured thresholds.
- **Adopting Filament's JobSystem as is.** Fast and recently redesigned, but it has no coroutines,
  no submission from threads that are not adopted, no deterministic mode, unbounded helping and a
  null-on-exhaustion contract; see [Prior Art: Filament JobSystem](#prior-art-filament-jobsystem)
  for what is taken from it.
- **`std::execution`.** The C++26 sender model is the standard's direction, adopted into the C++26
  draft in 2024 ([trip report](https://herbsutter.com/2024/07/02/trip-report-summer-iso-c-standards-meeting-st-louis-mo-usa/)); the awaitable API here maps onto a sender scheduler, and `schedule()` can become
  a sender when the toolchains Donner builds with ship it.
- **A central shared queue for all work.** Simple, but every spawn and pop contends on one lock or
  atomic, which is what work stealing exists to avoid for small tasks; the global queue here only
  carries spawns from non-workers, drained work and outside coroutine resumptions.
- **Per-scope queues with drains into them.** Moving drained work into the queue of the scope it
  belongs to, so that scope's creator runs it, needs a way for idle workers to find those queues,
  which exposes a completing scope's memory, and leaves an `AsyncTaskScope`, whose creator is
  not running, without a runner. One global queue and the last-awake rule cover every scope the
  same way.

## Open Questions

- **W6 recursive overhead.** Does the single-worker scheduler need a lower-cost join when
  the tree consists of tiny tasks? The two cutoffs exercise 1,346,268 and 6,764 join sites.
  AArch64 diagnostics flag the zero-worker path at cutoff 0 and the one-worker path at
  both cutoffs for profiling. Measure the width checks and scope lifetimes against direct
  recursion. Confirm the ratios on a quiet host before changing the scheduler or its defaults.

- **A coroutine fork.** `AsyncTaskScope` spawns closures and a `Task<T>` has one awaiter, so a
  coroutine can await only one child coroutine at a time and W3 has no Donner coroutine form.
  Open for the maintainer: whether to add a primitive that starts a child coroutine as a task of
  an `AsyncTaskScope`, which a client would need for recursive asynchronous work, such as loading
  nested resources whose children are discovered while their parent loads, without blocking a
  worker or flattening the recursion into closures.
- **oneTBB in the peer benchmarks.** oneTBB's runtime library does not compile with exceptions
  off (see [Peer benchmarks](#peer-benchmarks)), and the repository's rules forbid
  target-specific `-fexceptions` with no exemption for benchmarks, so oneTBB is unavailable and
  the thresholds are taken against the other peers. Allowing exceptions for the oneTBB runtime
  library in the benchmark binary only was considered; the maintainer declined that exemption on
  2026-11-30, so oneTBB stays unavailable.
- **Ownership.** Recommendation: the application or renderer creates a scheduler and passes it by
  pointer, which keeps tests deterministic and Wasm pool sizing explicit; because threading is on
  by default, entry points given none use `DefaultTaskScheduler()`, the one process-wide instance,
  configurable before first use and kept until shutdown or exit. Tests never use it.
- **Editor worker count.** Recommendation: start with 2 scheduler workers in the editor Wasm
  build (raising `PTHREAD_POOL_SIZE` from 2 to 4); with the render worker, a dedicated thread that
  adopts a slot, that is 3 threads doing style. Revisit with W8 and Part D's measurements.
- **Relax adopted scope eligibility.** An alternative would let a waiting adopted thread run
  any work it submitted above its watermark, including work for an outer scope. Its assertion
  and test would then guarantee only that the thread never runs work it did not submit. This
  would weaken isolation across scopes held by the same caller and is not planned.
- **Keep adoption or cut it.** Adoption is specified in a deliberately simple form: adopted pushes
  publish like global-queue pushes, sleeping workers check adopted deques, and the adopted thread
  never helps. Its cost is one sequentially consistent store and load per adopted push and one
  more deque read per adoptable slot in each sleeper's re-check; it buys a fork whose first task
  runs at once on the forking thread. Recommendation: keep it if W8's adopted form beats the
  non-worker form by more than the run's noise; otherwise remove `adopt()` and let the creator's
  thread take part only through the non-worker wait path, which costs one worker wake (W5's
  latency) at the start of every fork. The rest of the design does not depend on it.
- **Defer the help margin.** Milestone S1 could ship the stack-floor assertion without
  `helpMarginBytes`, the shallow and deep sleep states and the hand-off: a waiting worker would
  help until the stack floor, as Filament, Rayon and oneTBB do without a margin, and the sleep
  protocol would have two states. That removes the hand-off, two liveness tests and the deep
  state, saving an estimated 1.5 days of S1. The cost is that clients whose tasks wait could no
  longer share a scheduler under the declaration rule of [Worker stacks](#internals) until the
  margin is reintroduced, and the reintroduction would revisit the sleep protocol and its proofs.
  No planned client waits inside tasks. Recommendation: keep the margin as designed, because the
  API allows waiting tasks from the first release; take the saving only if the maintainer prefers
  to restrict waiting tasks until a client needs them.
- **Merge `RenderWorker` into `svg::Renderer` (option A) or not.** Option A gives `Renderer` an
  asynchronous `submit` with a latest-wins slot, an inline mode and lazy construction of the
  backend on its owning thread, and deletes `RenderWorker`; the editor's pipeline stays editor
  code as the submitted job. Estimated 12 to 18 days. It puts a state-dependent threading contract
  ("call on one thread" until `submit`, then "only the render thread") on the library's most used
  object for one client, and does nothing for Geode's parallelism. Recommendation: the design in
  [Renderer threading](#renderer-threading) (a synchronous `Renderer` plus an editor
  `RenderWorker` with an inline mode), which keeps one contract per class; adopt option A only
  when a second client needs an asynchronous renderer, and then also run tiny-skia off the
  caller's thread for one uniform contract.
- **The switch's name, and other designs' thread flags.** Recommendation:
  `//donner/base:threading` as specified, in the lowest package every user of it depends on;
  `//donner:threads` was the other candidate. Either way it replaces the pool flags drafted in 0061
  (`--//donner/svg/renderer:render_worker_pool`) and 0060
  (`--//donner/svg/renderer:tiny_skia_prepare_threads`), and those drafts are updated to use it
  rather than land their own.
- **What runtime disable means.** The design takes a configured disable
  (`threadingDisabledByConfiguration()`) to mean both zero scheduler workers and an `Inline` render
  worker, so the runtime switch and the build switch produce the same behavior, with two
  exceptions: zero workers after failed starts keeps the render worker `Dedicated`, and the
  threaded editor Wasm build always keeps it `Dedicated` (next question). Undecided: whether the
  maintainer prefers that a configured disable set the worker count only and leave the render
  thread dedicated everywhere. Recommendation: keep the design as written.
- **Inline mode in the threaded editor Wasm build, and a threadless editor Wasm build.** In the
  threaded editor build, `Inline` would run on the application pthread, which owns the GPU device
  and must keep servicing dispatch; whether every GPU-owner call then takes the owner-local branch
  and no blocking readback waits on itself is not verified. Recommendation: do not allow `Inline`
  there until an editor Wasm smoke test asserts the owner-local branch; and do not make an editor
  Wasm build without threads a goal now (the editor depends on `PROXY_TO_PTHREAD`, and the browser
  main thread cannot `Atomics.wait`).
- **`RenderWorker` completing synchronously.** In `Inline` mode `requestRender` completes before
  it returns, `isBusy()` is false whenever the caller has control, and cancel and supersede do
  nothing; the blocking source-pane edit has no render in flight to wait behind. That is a change
  to public behavior (there are no compatibility guarantees before 1.0). Recommendation: accept it;
  the alternative of keeping requests asynchronous in `Inline` mode would need a second thread.
  Whether every `isBusy()` call site in `EditorShell.cc` (41 today) behaves correctly when busy is
  never true across a frame is to be verified in S8.
- **The new class names.** The maintainer has decided that the render worker is
  `editor::RenderWorker` with `RenderWorkerOptions`, with no alias kept. Recommendation:
  `svg::RendererOptions` replacing both `Renderer` constructors, with no aliases kept.
- **Where the Geode fan-out design lives.** Recommendation: in an amended 0061, which already owns
  the renderer pool and the "do not parallelize Geode command encoding" decision, starting with
  the encode-time counter of Candidate client 1; not in this document.
- **Geode with threading compiled out.** Resolved: Geode always builds with threads, so native
  Geode, the Geode editor and the Geode browser module are all incompatible with
  `threading = false`.
- **Single-threaded contract with threading compiled out.** S8 turns the library's locks into
  no-ops in that configuration, so an embedder that calls Donner from several threads must
  serialize those calls itself, and `ThreadingMode::ConcurrentDom` fails with a release
  assertion. Recommendation: accept both and document them with the setting; keeping real mutexes
  would keep a thread-runtime dependency and contradict the symbol check.
- **Third-party threading.** The full-text tier's HarfBuzz is built with thread support, so the
  symbol check covers Donner's own code and the default configuration, not every third-party
  library. Recommendation: leave third-party libraries out of the check and document which ones
  keep threads, rather than patch them.
- **A peer that cannot build without exceptions.** S6 expects every listed peer to build
  exception-free (see the peer table), but if one cannot, the repository rule against exceptions,
  including target-specific `-fexceptions`, leaves it unavailable. The maintainer may choose
  either of two ways to measure it anyway. (a) An explicit, written benchmark-only exception to
  that rule, confined to the peer's adapter targets, with the dependency audit test extended to
  prove those targets never reach a shipped one: about 0.25 day, and it keeps one invocation and
  one toolchain, but it is a precedent against a rule that has none. (b) An out-of-tree harness: a
  separate build outside the repository that compiles the peer with exceptions and Donner's
  scheduler from the same pinned revision, with the same compiler version and flags except
  exceptions, run on the same machines by the same gate and process model: about 2 days, it keeps
  the rule intact, and its results are comparable only as far as the two builds match.
  Recommendation: neither until a peer actually fails; if one does, (b), because the rule has no
  exemption today and the comparison does not need one.
- **Peer benchmark run time.** A fresh process per repetition adds start-up and page-fault
  effects that each process's warm-up should absorb, and it multiplies run time: 15 repetitions
  times warm-up, cases, peers and platforms. Recommendation: S6 records the wall-clock cost of a
  full run, and allows fewer repetitions on cases whose results are clearly separated (no overlap
  between the peers' minimum-to-maximum ranges), keeping 15 wherever a threshold is close.
- **0061.** Recommendation: update 0061 to use this scheduler, the shared switch and the Geode
  fan-out above when its work starts, rather than editing it in this change.
