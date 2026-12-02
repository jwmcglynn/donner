# Multithreading {#Multithreading}

Donner's SVG DOM is backed by `DocumentState`, which owns the ECS registry,
mutation revision, mutation log, detached-node lifetime state, and the
reader/writer access coordinator.

`SVGDocument` defaults to `ThreadingMode::SingleThreaded`. That keeps the
existing low-overhead path for callers that touch a document from one thread. In
this mode, access guards assert that the calling thread is the original owner
thread but do not acquire locks.

`ThreadingMode::ConcurrentDom` enables guarded multi-threaded access. Public DOM
facade methods acquire the access they need. Code that touches raw ECS state
through `SVGDocument::registry()` or `SVGElement::entityHandle()` must hold an
explicit access guard:

```cpp
document.withReadAccess([](DocumentReadAccess& access) {
  const Registry& registry = access.registry();
  // Read ECS state here.
});

element.withWriteAccess([](DocumentWriteAccess& access, EntityHandle handle) {
  handle.get_or_emplace<components::DirtyFlagsComponent>().mark(
      components::DirtyFlagsComponent::RenderInstance);
  access.bumpMutationRevision();
});
```

Raw ECS access is intentionally noisy in concurrent mode. Use
`unsafeRegistry()` or `unsafeEntityHandle()` only when the caller has a stronger
external guarantee and needs to bypass the guard assertion.

## Mutation Revisions

Public DOM mutators use `DocumentMutationBatch`, which acquires write access and
commits one mutation revision on scope exit. Nested mutators coalesce into the
outer batch, so one logical DOM operation records one revision even when it calls
several setters internally.

Plain `DocumentWriteAccess` does not bump the mutation revision by itself. It is
for raw ECS work and internal cache/computed-component updates. Raw user
mutations made through a write guard must call
`DocumentWriteAccess::bumpMutationRevision()`.

## Rendering

Async rendering treats the document as concurrent at the render-request
boundary. The worker acquires one write guard around compositor work and
snapshot capture. Backend drawing replays the captured render snapshot, so DOM
mutations made after snapshot capture take effect on a later frame.

The public renderer defaults to the default scheduler; a backend constructed directly uses only
the scheduler it is given. `svg::Renderer` prepares frames on `tasks::DefaultTaskScheduler()`
unless its `svg::RendererOptions` name another scheduler or set
`.threading = svg::RendererThreading::Serial`, which uses no scheduler and does not create the
default one. `svg::RendererTinySkia` constructed directly prepares serially unless handed a
scheduler through `svg::RendererOptions`, and `svg::RendererGeode` constructed directly prepares
serially. A renderer stays synchronous and is used from one thread at a time. In the threaded
WebAssembly editor build, `EditorShell` creates an explicit `tasks::TaskScheduler` on the
application pthread from `editor::wasm::EditorWasmTaskSchedulerOptions()` and wires it into
`RenderCoordinator` and `RenderWorker`; `//donner/editor/wasm:wasm_geode_package_size_tests`
enforces `--require-task-scheduler`, verifying that the explicit scheduler and scheduled style
pass are linked without pulling in `DefaultTaskScheduler()`. Native editor renderers prepare
serially unless handed a scheduler, and `//donner/svg/renderer/wasm:wasm_size_tests` enforces
`--forbid-task-scheduler` on the standalone renderer WebAssembly module.
`donner-cli` hands its tiny-skia renderer the default scheduler;
`--threads <n>` sets that scheduler's worker count, and `--threads 0` renders serially.

## Task Scheduler

`donner/base/tasks` provides a work-stealing task scheduler for parallel work inside Donner.
Code that runs parallel work takes a `tasks::TaskScheduler`. `tasks::DefaultTaskScheduler()` is
the process-wide scheduler for entry points that are given none. That scheduler is created on first
use with `tasks::DefaultWorkerCount()` workers (the available CPUs minus one, from 1 to 32) and kept
until `tasks::ShutdownDefaultTaskScheduler()` or process exit. At exit it is left in place, with its
workers parked, rather than destroyed by a static destructor.

To choose the default scheduler's options, call `ConfigureDefaultTaskScheduler()` before anything
uses it. For example, to run every parallel client serially on its calling thread:

```cpp
#include "donner/base/tasks/DefaultTaskScheduler.h"

int main() {
  donner::tasks::ConfigureDefaultTaskScheduler({.workerCount = 0});
  // ...
  donner::tasks::ShutdownDefaultTaskScheduler();  // Optional: joins the workers before exit.
}
```

`ConfigureDefaultTaskScheduler()` returns false and changes nothing once the default scheduler
exists. After `ShutdownDefaultTaskScheduler()`, the default scheduler is not created again:
`DefaultTaskScheduler()` fails an assertion. Shut down only when no other thread is using it and
no scope of it is live. With zero workers, every client gets the same results as with workers.

Threading can also be compiled out with the `//donner/base:threading` build setting; see
\ref BuildingDonnerThreading. Then no worker starts whatever the configuration asks for,
Donner's internal locks become no-ops (callers sharing a process across threads must serialize
Donner access externally), selecting `ThreadingMode::ConcurrentDom` fails a release assertion,
and `editor::RenderWorker` runs synchronously in `RenderThreadMode::Inline` (with
`runIdleWork(budget)` servicing low-priority warmup and thumbnail slices on the caller's thread).
Geode always builds with threads and is incompatible with `--//donner/base:threading=false` (and
with `donner.configure(renderer = "geode", threading = False)`).

## Validation

Focused checks:

```sh
bazel test --config=tsan //donner/svg/tests:svg_document_concurrency_tests
bazel test --config=tsan //donner/svg/renderer/tests:renderer_snapshot_tests
bazel test //donner/editor/tests:render_worker_tests
```
