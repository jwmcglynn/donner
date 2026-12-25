/// @file

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>

#include "donner/base/AsyncifySuspendProbe.h"
#include "donner/base/FatalAbort.h"
#include "donner/editor/FrameCallbackAdmission.h"
#include "donner/editor/WholeAppWorkerBridge.h"
#include "donner/editor/wasm/BrowserGpuOwnerWait.h"
#include "donner/gpu/browser/BrowserDevice.h"
#include "donner/gpu/browser/BrowserGpuOwner.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"

// The app pthread's JS context has no `window`, so the frame-scheduling flag,
// the frame-loop probe surface, and the pinch policy publication all route
// through the main-thread bridge instead of `EM_JS`. `callbacks` is counted
// locally and flushed with the next sample rather than proxied per rAF tick.
namespace {
int g_pendingFrameLoopCallbacks = 0;
}  // namespace

bool ConsumeBrowserEditorFrameRequest() {
  ++g_pendingFrameLoopCallbacks;
  return donner::editor::whole_app_worker::ConsumeFrameRequest();
}

void RecordWasmFrameLoopSample(int triggerBits, double frameMs) {
  donner::editor::whole_app_worker::RecordFrameSample(triggerBits, frameMs,
                                                      g_pendingFrameLoopCallbacks);
  g_pendingFrameLoopCallbacks = 0;
}

void PublishWasmPinchZoomPolicy(double wheelDeltaPerLnScale) {
  donner::editor::whole_app_worker::PublishPinchZoomPolicy(wheelDeltaPerLnScale);
}
#else
#include "donner/base/FailureSignalHandler.h"
#endif

#include "donner/base/PackagedResource.h"
#include "donner/editor/EditorBuildInfo.h"
#include "donner/editor/EditorShell.h"
#include "donner/editor/Notice.h"
#include "donner/editor/PinchZoomPolicy.h"
#include "donner/editor/TracyWrapper.h"
#include "donner/editor/gui/EditorWindow.h"

namespace {

constexpr int kInitialWindowWidth = 1600;
constexpr int kInitialWindowHeight = 900;
constexpr std::string_view kWelcomePlaceholderSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400"/>)";

std::string EmbeddedBytesToString(std::span<const unsigned char> bytes) {
  std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  if (!text.empty() && text.back() == '\0') {
    text.pop_back();
  }
  return text;
}

#ifndef __EMSCRIPTEN__
// Scoped per-user path for the ImGui settings (.ini) file that persists the
// editor's dock layout and window state across sessions. Returns an empty string
// if no writable config directory can be resolved, in which case the editor
// keeps its settings in-memory and always starts from the default layout.
std::string ScopedImguiIniPath() {
  std::error_code ec;
  std::filesystem::path configDir;
#if defined(__APPLE__)
  if (const char* home = std::getenv("HOME")) {
    configDir = std::filesystem::path(home) / "Library" / "Application Support" / "Donner";
  }
#else
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] != '\0') {
    configDir = std::filesystem::path(xdg) / "donner";
  } else if (const char* home = std::getenv("HOME")) {
    configDir = std::filesystem::path(home) / ".config" / "donner";
  }
#endif
  if (configDir.empty()) {
    return {};
  }
  std::filesystem::create_directories(configDir, ec);
  if (ec) {
    return {};
  }
  return (configDir / "editor_imgui.ini").string();
}
#endif

void RunEditorFrame(
    donner::editor::gui::EditorWindow& window, donner::editor::EditorShell& shell,
    donner::editor::EditorFrameKind frameKind = donner::editor::EditorFrameKind::Scheduled) {
#ifndef __EMSCRIPTEN__
  // Desktop frames block here until input or the shell's idle timer. The
  // browser build must NOT: its scheduler is the animation-frame tick that
  // called this function, and a blocking wait inside that tick deadlocks the
  // demand-driven loop the first time no DOM event is pending. The wake
  // sources the wait would sleep on (worker completion, idle timers) are
  // exactly the tick's trigger bits.
  {
    ZoneScopedN("waitEvents");
    std::optional<float> wakeSeconds = shell.nextIdleWakeSeconds();
    if (window.hasIdleGpuWork()) {
      constexpr float kGpuIdlePollSeconds = 0.1f;
      wakeSeconds = wakeSeconds.has_value() ? std::min(*wakeSeconds, kGpuIdlePollSeconds)
                                            : kGpuIdlePollSeconds;
    }
    if (wakeSeconds.has_value()) {
      window.waitEventsTimeout(*wakeSeconds);
    } else {
      window.waitEvents();
    }
  }
#endif
  window.pollIdleGpu();
  {
    ZoneScopedN("shell.prepareFrame");
    shell.prepareFrame();
  }
  {
    ZoneScopedN("beginFrame");
    window.beginFrame();
  }
  {
    ZoneScopedN("shell.runFrame");
    shell.setNextFrameKind(frameKind);
    shell.runFrame();
  }
  {
    ZoneScopedN("endFrame");
    window.endFrame();
  }
  FrameMark;
}

#ifdef __EMSCRIPTEN__
struct WasmEditorLoopState {
  ~WasmEditorLoopState();
  using RenderFrameCallback = void (*)(donner::editor::gui::EditorWindow&,
                                       donner::editor::EditorShell&,
                                       donner::editor::EditorFrameKind);

  std::unique_ptr<donner::editor::gui::EditorWindow> window;
  std::unique_ptr<donner::editor::EditorShell> shell;
  std::optional<double> nextIdleWakeAtMs;
  // Reentrancy guard for RunWasmEditorFrame; see the drop-nested-callback
  // comment there.
  bool frameActive = false;
  // This must remain an indirect call. Binaryen otherwise folds the entire editor render path into
  // the requestAnimationFrame callback, which Safari tier-compiles even while the editor is idle.
  RenderFrameCallback renderFrame = &RunEditorFrame;
};

bool CanRunWasmEditorFrame(void* userdata) {
  const auto* state = static_cast<WasmEditorLoopState*>(userdata);
  return !state->frameActive && !donner::gpu::browser::IsBrowserGpuOwnerDispatchActive();
}

/// Protect an active editor callback from nested UI work, including during GPU idle waits.
class WasmFrameScope {
public:
  explicit WasmFrameScope(WasmEditorLoopState& state) : state_(state) { state_.frameActive = true; }

  ~WasmFrameScope() {
    state_.frameActive = false;
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    donner::editor::whole_app_worker::NotifyFrameFinished();
#endif
  }

  WasmFrameScope(const WasmFrameScope&) = delete;
  WasmFrameScope& operator=(const WasmFrameScope&) = delete;

private:
  WasmEditorLoopState& state_;
};

WasmEditorLoopState* gOwnerWaitProbeState = nullptr;

WasmEditorLoopState::~WasmEditorLoopState() {
  if (gOwnerWaitProbeState == this) {
    gOwnerWaitProbeState = nullptr;
    donner::editor::wasm::ClearGpuOwnerCompletionProgressProbeForTesting();
    EM_ASM({
      delete globalThis['__donnerExerciseGpuOwnerWait'];
      delete globalThis['__donnerGpuOwnerWaitProbeResult'];
      delete globalThis['__donnerExerciseGpuOwnerDispatches'];
      delete globalThis['__donnerReadGpuOwnerDispatchProbe'];
      delete globalThis['__donnerExerciseGpuOwnerCompletionProgress'];
      delete globalThis['__donnerPollGpuOwnerCompletionProgressProbe'];
      delete globalThis['__donnerClearGpuOwnerCompletionProgressProbe'];
      delete globalThis['__donnerGpuOwnerCompletionProgressSlotIdle'];
      delete globalThis['__donnerReadGpuOwnerCompletionProgressProbe'];
    });
  }
}

/// Starts the owner dispatch probe from the GPU owner. @param count Round trips to make.
/// @return 1 when the producer started.
extern "C" EMSCRIPTEN_KEEPALIVE int donner_test_gpu_owner_dispatches(uint32_t count) {
  auto* state = gOwnerWaitProbeState;
  if (!state || !CanRunWasmEditorFrame(state) || state->window->shouldClose() ||
      !donner::gpu::browser::IsBrowserGpuOwnerThread()) {
    return 0;
  }
  WasmFrameScope callbackScope(*state);
  const auto device = state->window->geodeDevice();
  if (!device) {
    return 0;
  }
  return donner::editor::wasm::StartGpuOwnerDispatchProbeForTesting(
             std::shared_ptr<donner::gpu::browser::BrowserDevice>(
                 device,
                 &static_cast<donner::gpu::browser::BrowserDevice&>(device->runtimeDevice())),
             count)
             ? 1
             : 0;
}

/// @return Round trips the dispatch probe finished.
extern "C" EMSCRIPTEN_KEEPALIVE uint32_t donner_test_gpu_owner_dispatches_completed() {
  return donner::editor::wasm::ReadGpuOwnerDispatchProbeForTesting().completed;
}

/// @return 1 while the dispatch probe's producer still holds the device.
extern "C" EMSCRIPTEN_KEEPALIVE int donner_test_gpu_owner_dispatches_running() {
  return donner::editor::wasm::ReadGpuOwnerDispatchProbeForTesting().running ? 1 : 0;
}

/// Starts a client pthread that polls completion as production does; see
/// \ref donner::editor::wasm::StartGpuOwnerCompletionProgressProbeForTesting.
extern "C" EMSCRIPTEN_KEEPALIVE int donner_test_gpu_owner_completion_progress(int submitWork) {
  auto* state = gOwnerWaitProbeState;
  if (!state || !CanRunWasmEditorFrame(state) || state->window->shouldClose() ||
      !donner::gpu::browser::IsBrowserGpuOwnerThread()) {
    return 0;
  }
  const auto device = state->window->geodeDevice();
  if (!device) {
    return 0;
  }
  return donner::editor::wasm::StartGpuOwnerCompletionProgressProbeForTesting(
             std::shared_ptr<donner::gpu::browser::BrowserDevice>(
                 device,
                 &static_cast<donner::gpu::browser::BrowserDevice&>(device->runtimeDevice())),
             submitWork != 0)
             ? 1
             : 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE int donner_test_gpu_owner_completion_progress_poll() {
  return donner::editor::wasm::PollGpuOwnerCompletionProgressProbeForTesting() ? 1 : 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE void donner_test_gpu_owner_completion_progress_clear() {
  donner::editor::wasm::ClearGpuOwnerCompletionProgressProbeForTesting();
}

extern "C" EMSCRIPTEN_KEEPALIVE int donner_test_gpu_owner_completion_progress_slot_idle() {
  return donner::gpu::browser::BrowserGpuOwnerCompletionProgressPendingForTesting() ? 0 : 1;
}

extern "C" EMSCRIPTEN_KEEPALIVE double donner_test_gpu_owner_completion_progress_value(int field) {
  const auto result = donner::editor::wasm::ReadGpuOwnerCompletionProgressProbeForTesting();
  switch (field) {
    case 0: return result.running;
    case 1: return result.clientReturned;
    case 2: return static_cast<double>(result.deviceId);
    case 3: return static_cast<double>(result.submitted);
    case 4: return static_cast<double>(result.completed);
    case 5: return static_cast<double>(result.pendingBefore);
    case 6: return static_cast<double>(result.pendingAfter);
    case 7: return static_cast<double>(result.pendingForSubmission);
    case 8: return static_cast<double>(result.synchronousDispatches);
    case 9: return static_cast<double>(result.progressRequests);
    case 10: return result.logicalDevice;
    default: return 0;
  }
}

extern "C" EMSCRIPTEN_KEEPALIVE int donner_test_gpu_owner_libc_wait() {
  auto* state = gOwnerWaitProbeState;
  if (!state || !CanRunWasmEditorFrame(state) || state->window->shouldClose()) {
    return 0;
  }
  const bool gpuOwner = donner::gpu::browser::IsBrowserGpuOwnerThread();
  const bool applicationPthread = !emscripten_is_main_runtime_thread();
  if (!gpuOwner || !applicationPthread) {
    return 0;
  }
  WasmFrameScope callbackScope(*state);
  const auto device = state->window->geodeDevice();
  if (!device) {
    return 0;
  }
  // Every runtime device of the browser editor is a browser device: its Geode root opens only
  // browser devices.
  const auto result = donner::editor::wasm::ExerciseGpuOwnerLibcWaitForTesting(
      std::shared_ptr<donner::gpu::browser::BrowserDevice>(
          device, &static_cast<donner::gpu::browser::BrowserDevice&>(device->runtimeDevice())));
  // clang-format off
  EM_ASM({
    globalThis['__donnerGpuOwnerWaitProbeResult'] = ({
      'completedSerial': $0,
      'realWaitSliceMs': $1,
      'isGpuOwner': Boolean($2),
      'isApplicationPthread': Boolean($3),
      'producerIsGpuOwner': Boolean($4),
      'joinElapsedMs': $5,
    });
  }, static_cast<double>(result.completedSerial), result.realWaitSliceMs, gpuOwner,
     applicationPthread, result.producerIsGpuOwner, result.joinElapsedMs);
  // clang-format on
  return 1;
}

void InstallGpuOwnerWaitProbeForTesting(WasmEditorLoopState& state) {
  // clang-format off
  const bool enabled = MAIN_THREAD_EM_ASM_INT({
    return new URLSearchParams(window.location.search).get('gpuOwnerWaitProbe') === '1';
  });
  // clang-format on
  if (!enabled) {
    return;
  }
  gOwnerWaitProbeState = &state;
  // clang-format off
  EM_ASM({
    globalThis['__donnerExerciseGpuOwnerWait'] = () => _donner_test_gpu_owner_libc_wait();
    globalThis['__donnerExerciseGpuOwnerDispatches'] =
        (count) => Boolean(_donner_test_gpu_owner_dispatches(count >>> 0));
    globalThis['__donnerReadGpuOwnerDispatchProbe'] = () => ({
      'completed': _donner_test_gpu_owner_dispatches_completed() >>> 0,
      'running': Boolean(_donner_test_gpu_owner_dispatches_running()),
    });
    globalThis['__donnerExerciseGpuOwnerCompletionProgress'] =
        (submitWork) => Boolean(_donner_test_gpu_owner_completion_progress(submitWork ? 1 : 0));
    globalThis['__donnerPollGpuOwnerCompletionProgressProbe'] =
        () => Boolean(_donner_test_gpu_owner_completion_progress_poll());
    globalThis['__donnerClearGpuOwnerCompletionProgressProbe'] =
        () => _donner_test_gpu_owner_completion_progress_clear();
    globalThis['__donnerGpuOwnerCompletionProgressSlotIdle'] =
        () => Boolean(_donner_test_gpu_owner_completion_progress_slot_idle());
    globalThis['__donnerReadGpuOwnerCompletionProgressProbe'] = () => ({
      'running': Boolean(_donner_test_gpu_owner_completion_progress_value(0)),
      'clientReturned': Boolean(_donner_test_gpu_owner_completion_progress_value(1)),
      'deviceId': _donner_test_gpu_owner_completion_progress_value(2),
      'submitted': _donner_test_gpu_owner_completion_progress_value(3),
      'completed': _donner_test_gpu_owner_completion_progress_value(4),
      'pendingBefore': _donner_test_gpu_owner_completion_progress_value(5),
      'pendingAfter': _donner_test_gpu_owner_completion_progress_value(6),
      'pendingForSubmission': _donner_test_gpu_owner_completion_progress_value(7),
      'synchronousDispatches': _donner_test_gpu_owner_completion_progress_value(8),
      'progressRequests': _donner_test_gpu_owner_completion_progress_value(9),
      'logicalDevice': _donner_test_gpu_owner_completion_progress_value(10),
    });
  });
  // clang-format on
}

bool PollWasmPresentationProgress(void* userdata) {
  if (!CanRunWasmEditorFrame(userdata)) {
    return true;
  }
  auto* state = static_cast<WasmEditorLoopState*>(userdata);
  WasmFrameScope callbackScope(*state);
  const auto progress = state->window->pollDeferredPresentation();
  switch (progress) {
    case donner::editor::gui::EditorWindow::PresentationProgress::Pending: return true;
    case donner::editor::gui::EditorWindow::PresentationProgress::Ready:
    case donner::editor::gui::EditorWindow::PresentationProgress::Deadline:
    case donner::editor::gui::EditorWindow::PresentationProgress::Failed:
      donner::editor::whole_app_worker::RequestFrame();
      return false;
    case donner::editor::gui::EditorWindow::PresentationProgress::Idle: return false;
  }
  donner::FatalAbort("editor.presentation-progress",
                     {{"progress", static_cast<std::int64_t>(progress)}});
}

void RunWasmEditorFrame(void* userdata, bool forceFrame) {
  auto* state = static_cast<WasmEditorLoopState*>(userdata);
  // Synchronous browser calls proxied from the pthread can let WebKit service
  // another requestAnimationFrame callback before the suspended frame resumes.
  // A nested frame would call ImGui::NewFrame() twice without an intervening
  // Render() and recurse until the JS stack overflows. Drop that callback; the
  // active frame will finish and the browser will schedule the next one.
  if (!donner::editor::whole_app_worker::RecordFrameAdmission(
          forceFrame, state->frameActive,
          donner::gpu::browser::IsBrowserGpuOwnerDispatchActive())) {
    return;
  }
  if (state->window->shouldClose()) {
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    donner::editor::whole_app_worker::StopFrameDriver();
#else
    emscripten_cancel_main_loop();
#endif
    delete state;
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    donner::gpu::browser::StopBrowserGpuOwner();
#endif
    return;
  }

  WasmFrameScope frameScope(*state);
  donner::gpu::browser::ProcessBrowserGpuOwnerBeforeFrame();
  if (forceFrame) {
    state->window->wakeEventLoop();
  }
  const double nowMs = emscripten_get_now();
  const bool editorRequested = state->window->consumeWasmFrameRequest();
  // Input that has arrived but not been presented is its own wake source.
  //
  // A DOM event raises the browser frame request on the page's main thread the
  // moment it fires, while the event itself reaches this thread through the
  // proxying queue. An animation-frame tick already in flight can therefore
  // spend the request and render before the event is applied; the event then
  // lands with nothing left to ask for a frame, and this loop declines every
  // subsequent tick with the input un-presented. Measured on Gecko: a pointer
  // move mid-drag sat applied-but-unpresented through ~520 consecutive declined
  // ticks (~8s) until an unrelated DOM event happened to raise the flag again,
  // and a press taken the same way left the click buffered and the shape
  // unselected. Consuming the request first keeps the request-clearing
  // unconditional.
  const bool browserRequested =
      ConsumeBrowserEditorFrameRequest() || state->window->hasQueuedInputEvents();
  const bool timerDue = state->nextIdleWakeAtMs.has_value() && nowMs >= *state->nextIdleWakeAtMs;
  if (!editorRequested && !browserRequested && !timerDue) {
    // Idle completion confirmation can yield to the browser and deliver another scheduler callback.
    donner::editor::whole_app_worker::RecordFrameOutcome(forceFrame, false);
    state->window->pollIdleGpu();
    return;
  }
  const int triggerBits =
      (editorRequested ? 1 : 0) | (browserRequested ? 2 : 0) | (timerDue ? 4 : 0);

  const double frameStartMs = emscripten_get_now();
  // Every frame is a full frame. The document and the UI are composited by Geode into the same
  // canvas in the same pass, so there is no frame whose only work lives elsewhere: skipping the
  // UI pass would also skip the document. The presentation-only frame the browser build used to
  // run existed purely because the document had its own canvas.
  state->renderFrame(*state->window, *state->shell,
                     forceFrame ? donner::editor::EditorFrameKind::Event
                                : donner::editor::EditorFrameKind::Scheduled);
  donner::editor::whole_app_worker::RecordFrameOutcome(forceFrame, true);
  RecordWasmFrameLoopSample(triggerBits, emscripten_get_now() - frameStartMs);
  std::optional<double> nextDeadlineMs;
  if (const std::optional<float> wakeSeconds = state->shell->nextIdleWakeSeconds()) {
    nextDeadlineMs = emscripten_get_now() + std::max(0.0f, *wakeSeconds) * 1000.0;
  }
  state->nextIdleWakeAtMs = donner::editor::NextScheduledFrameDeadline(state->nextIdleWakeAtMs,
                                                                       nextDeadlineMs, forceFrame);
}
#endif

#ifndef __EMSCRIPTEN__
bool ParseNativeEditorArguments(int argc, char** argv, std::optional<std::string>& svgPath,
                                std::optional<std::string>& reproOutputPath) {
  constexpr std::string_view kUsage =
      "Usage: donner-editor [--experimental] [--save-repro <path>] [filename]\n";
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--experimental") {
      // Developer CLI contract: keep accepting this flag even when it is a
      // no-op. Old repro scripts and launch aliases pass it, and removing it
      // breaks callers.
      continue;
    }

    if (arg == "--save-repro") {
      if (i + 1 >= argc) {
        std::cerr << "--save-repro requires a filename argument\n" << kUsage;
        return false;
      }
      reproOutputPath = std::string(argv[++i]);
      continue;
    }

    if (arg.starts_with("--")) {
      std::cerr << "Unknown option " << arg << "\n" << kUsage;
      return false;
    }

    if (svgPath.has_value()) {
      std::cerr << kUsage;
      return false;
    }

    svgPath = std::string(arg);
  }

  return true;
}
#endif

}  // namespace

int main(int argc, char** argv) {
#ifdef __EMSCRIPTEN__
  donner::SetFatalAbortThreadRole("editor-main");
#else
  struct ResourceLifetime {
    ResourceLifetime() {
      donner::SetPackagedResourceSession(std::make_shared<donner::PackagedResourceSession>());
    }
    ~ResourceLifetime() { donner::SetPackagedResourceSession(nullptr); }
  } resources;
#endif
  std::string resourceError;
  if (!donner::PreparePackagedResources(&resourceError)) {
    std::cerr << "Cannot start Donner: " << resourceError << "\n";
    return 1;
  }

#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
  // Install browser globals before editor code can touch window. main() runs on a pthread,
  // while the resource barrier above only inspects already-installed C++ bytes.
  donner::editor::whole_app_worker::InstallWorkerGlobalShim();
  donner::editor::whole_app_worker::Install();
  donner::gpu::browser::RegisterBrowserGpuOwner();
#endif
#ifndef __EMSCRIPTEN__
  donner::InstallFailureSignalHandler();
#endif

  if (const char* bwd = std::getenv("BUILD_WORKING_DIRECTORY")) {
    std::filesystem::current_path(bwd);
  }

  std::optional<std::string> svgPath;
  std::optional<std::string> initialSource;
  std::optional<std::string> initialPath;
  bool showWelcome = false;
#ifdef __EMSCRIPTEN__
  initialSource = kWelcomePlaceholderSvg;
  showWelcome = true;
#else
  std::optional<std::string> reproOutputPath;
  if (!ParseNativeEditorArguments(argc, argv, svgPath, reproOutputPath)) {
    return 1;
  }

  if (!svgPath.has_value()) {
    initialSource = kWelcomePlaceholderSvg;
    showWelcome = true;
  }
#endif

  std::string imguiIniPath;
#ifndef __EMSCRIPTEN__
  imguiIniPath = ScopedImguiIniPath();
#endif
  auto window = std::make_unique<donner::editor::gui::EditorWindow>(
      donner::editor::gui::EditorWindowOptions{.title = "Donner SVG Editor",
                                               .initialWidth = kInitialWindowWidth,
                                               .initialHeight = kInitialWindowHeight,
                                               .imguiIniPath = imguiIniPath});
  if (!window->valid()) {
    std::cerr << "Failed to initialize editor window\n";
    return 1;
  }

  auto shell = std::make_unique<donner::editor::EditorShell>(
      *window,
      donner::editor::EditorShellOptions{
          .svgPath = svgPath.value_or(""),
          .initialSource = initialSource,
          .initialPath = initialPath,
          .showWelcome = showWelcome,
          .editorNoticeText = EmbeddedBytesToString(donner::embedded::kEditorNoticeText),
          .prepareFilterPrograms = true,
          .editorBuildInfo = EmbeddedBytesToString(donner::embedded::kEditorBuildInfo),
          .fontPreviewCachePath =
              imguiIniPath.empty()
                  ? std::string()
                  : (std::filesystem::path(imguiIniPath).parent_path() / "font-previews").string(),
#ifndef __EMSCRIPTEN__
          .reproOutputPath = reproOutputPath,
#endif
      });
  if (!shell->valid()) {
    if (svgPath.has_value()) {
      std::cerr << "Could not open file " << *svgPath << "\n";
    } else {
      std::cerr << "Could not initialize editor content\n";
    }
    return 1;
  }

#ifdef __EMSCRIPTEN__
  auto* loopState = new WasmEditorLoopState{std::move(window), std::move(shell), std::nullopt};
  InstallGpuOwnerWaitProbeForTesting(*loopState);
  PublishWasmPinchZoomPolicy(donner::editor::PinchWheelDeltaPerLnScale());
  // The browser presents the WebGPU canvas when the requestAnimationFrame callback returns.
  // `main()` runs on a worker here. Emscripten's rAF scheduler silently
  // degrades to a setTimeout emulation when the worker global has no
  // `requestAnimationFrame`, which is not vsync-aligned, so the driver probes
  // for it and installs a proxied main-thread rAF pump where it is missing.
  donner::BeginSuspendFrame();
  donner::editor::whole_app_worker::InstallFrameDriver(
      &RunWasmEditorFrame, loopState, &CanRunWasmEditorFrame, &PollWasmPresentationProgress);
#else
  while (!window->shouldClose()) {
    RunEditorFrame(*window, *shell);
  }
#endif

  return 0;
}
