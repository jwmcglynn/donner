#include "donner/editor/wasm/EditorTaskScheduler.h"

namespace donner::editor::wasm {

tasks::TaskSchedulerOptions EditorWasmTaskSchedulerOptions() {
  return tasks::TaskSchedulerOptions{
      .workerCount = kEditorWasmSchedulerWorkers,
      .dequeCapacity = 1024,
      .maxExternalTasks = 4096,
      .workerStackBytes = 512 * 1024,
  };
}

}  // namespace donner::editor::wasm
