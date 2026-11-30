#pragma once
/// @file
/// The task scheduler configuration of the editor's threaded WebAssembly build.

#include <cstddef>

#include "donner/base/tasks/TaskScheduler.h"

namespace donner::editor::wasm {

/// Scheduler workers the editor's threaded WebAssembly build requests. Each worker is a pthread,
/// so a Web Worker from the module's pre-created pool (`PTHREAD_POOL_SIZE`): the pool must hold
/// them beside the module's other pthreads, or the scheduler starts with the workers it got.
inline constexpr std::size_t kEditorWasmSchedulerWorkers = 2;

/**
 * Options for the editor's scheduler in its threaded WebAssembly build, whose linear memory is
 * fixed: \ref kEditorWasmSchedulerWorkers workers with 512 KiB stacks, 1,024-entry deques and a
 * 4,096-record bound for submitters that are neither workers nor adopted. Everything the scheduler
 * allocates, worker stacks included, comes out of the fixed heap. Create the scheduler on the
 * application pthread, never on the browser's main thread, which cannot block.
 *
 * @return The options to construct the editor's \ref tasks::TaskScheduler with.
 */
tasks::TaskSchedulerOptions EditorWasmTaskSchedulerOptions();

}  // namespace donner::editor::wasm
