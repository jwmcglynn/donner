/// @file
/// Reaches browser GPU owner abort sites on the application pthread of a threaded module, the way
/// the editor's module runs, and reports a thread role seen by a reused worker.

#include <emscripten/em_asm.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <thread>

#include "donner/base/FatalAbort.h"
#include "donner/gpu/browser/BrowserGpuOwner.h"

extern "C" void donner_browser_gpu_pulse();

namespace {

std::atomic<int> gWorker1Done{0};
std::atomic<int> gWorker2Done{0};
std::unique_ptr<std::thread> gWorker1;
std::unique_ptr<std::thread> gWorker2;

void PollWorker2(void*);

void LaunchWorker2(void*) {
  gWorker2 = std::make_unique<std::thread>([] {
    donner::gpu::browser::RunOnBrowserGpuOwner([] {});
    gWorker2Done.store(1, std::memory_order_release);
  });
  emscripten_set_timeout(&PollWorker2, 5.0, nullptr);
}

void PollWorker2(void*) {
  if (gWorker2Done.load(std::memory_order_acquire) == 0) {
    emscripten_set_timeout(&PollWorker2, 5.0, nullptr);
    return;
  }
  gWorker2->join();
  gWorker2.reset();
  // clang-format off
  EM_ASM({
    const s = globalThis['__donnerReadGpuOwnerWaitStats']();
    err('deferred-pulse-stats pulses=' + s.pulses +
        ' inlineDispatches=' + s.inlineDispatches +
        ' pulseDispatches=' + s.pulseDispatches);
  });
  // clang-format on
  donner::gpu::browser::StopBrowserGpuOwner();
  emscripten_force_exit(0);
}

void PollWorker1(void*) {
  if (gWorker1Done.load(std::memory_order_acquire) == 0) {
    emscripten_set_timeout(&PollWorker1, 5.0, nullptr);
    return;
  }
  gWorker1->join();
  gWorker1.reset();
  donner::gpu::browser::SetBrowserGpuOwnerCanvasFrameActive(true);
  donner_browser_gpu_pulse();
  // clang-format off
  EM_ASM({
    delete performance.now;
    globalThis['__donnerGpuPulsePort'] = globalThis.__savedPulsePort;
  });
  // clang-format on
  donner::gpu::browser::SetBrowserGpuOwnerCanvasFrameActive(false);
  emscripten_set_timeout(&LaunchWorker2, 15.0, nullptr);
}

}  // namespace

int main(int argc, char** argv) {
  // The mode is the last argument: under Node the runtime passes the script arguments through.
  const char* mode = argc > 1 ? argv[argc - 1] : "";
  if (std::strcmp(mode, "register-twice") == 0) {
    donner::gpu::browser::RegisterBrowserGpuOwner();
    donner::gpu::browser::RegisterBrowserGpuOwner();
  } else if (std::strcmp(mode, "dispatch-after-stop") == 0) {
    donner::gpu::browser::RegisterBrowserGpuOwner();
    donner::gpu::browser::StopBrowserGpuOwner();
    donner::gpu::browser::RunOnBrowserGpuOwner([] {});
  } else if (std::strcmp(mode, "role-after-thread-reuse") == 0) {
    // The second thread runs on the worker the first one returned to the runtime's pool.
    std::thread([] { donner::SetFatalAbortThreadRole("render-worker"); }).join();
    std::thread([] {
      // clang-format off
      EM_ASM({ err('role-after-thread-reuse=' + (globalThis['__donnerThreadRole'] || 'none')); });
      // clang-format on
    }).join();
    return 0;
  } else if (std::strcmp(mode, "deferred-pulse-across-canvas-frame") == 0) {
    donner::gpu::browser::RegisterBrowserGpuOwner();
    // clang-format off
    EM_ASM({
      globalThis.__savedPulsePort = globalThis['__donnerGpuPulsePort'];
      globalThis.__heldPulses = 0;
      globalThis['__donnerGpuPulsePort'] = {
        postMessage: () => { globalThis.__heldPulses += 1; }
      };
      // Stop the owner's clock so the inline budget ends on its call limit, not its time limit.
      const frozenMs = performance.now();
      performance.now = () => frozenMs;
    });
// clang-format on
gWorker1 = std::make_unique<std::thread>([] {
  for (int i = 0; i < 32; ++i) {
    donner::gpu::browser::RunOnBrowserGpuOwner([] {});
  }
  gWorker1Done.store(1, std::memory_order_release);
});
emscripten_set_timeout(&PollWorker1, 5.0, nullptr);
emscripten_exit_with_live_runtime();
return 0;
}
return 2;
}
