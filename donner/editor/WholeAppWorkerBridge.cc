#include "donner/editor/WholeAppWorkerBridge.h"

#ifdef DONNER_EDITOR_WHOLE_APP_WORKER

#include <emscripten.h>
#include <emscripten/em_asm.h>
#include <emscripten/heap.h>
#include <emscripten/html5.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "donner/base/AsyncifySuspendProbe.h"
#include "donner/base/FatalAbort.h"
#include "donner/base/HeapSizeHistogram.h"
#include "donner/base/MemoryAttribution.h"
#include "donner/editor/FrameCallbackAdmission.h"
#include "donner/svg/resources/CatalogEncodedFontStore.h"

namespace donner::editor::whole_app_worker {

namespace {

struct CatalogSessions {
  std::mutex mutex;
  uint32_t nextId = 1;
  std::unordered_map<uint32_t, std::weak_ptr<svg::CatalogEncodedFontStore>> stores;
};

CatalogSessions& FontSessions() {
  static CatalogSessions sessions;
  return sessions;
}

/// Shared-memory mirror of main-thread-only browser state.
///
/// The field offsets are a contract with the JS installed by \ref Install: that
/// JS indexes `HEAP32` and `HEAPF64` directly off this object's address. Keep
/// the layout, the `alignas(8)`, and the JS index arithmetic in sync.
struct alignas(8) BrowserMirror {
  std::int32_t cssWidth;             // +0
  std::int32_t cssHeight;            // +4
  std::int32_t frameRequested;       // +8
  std::int32_t zoomModifierHeld;     // +12
  double devicePixelRatio;           // +16
  double mouseDownEpochMs;           // +24
  std::int32_t mouseDownSeq;         // +32
  std::int32_t readbackRequestId;    // +36 (page writes, worker reads)
  std::int32_t readbackCompletedId;  // +40 (worker writes)
  std::int32_t readbackEnabled;      // +44 (page writes once at install)
};
static_assert(sizeof(BrowserMirror) == 48,
              "BrowserMirror layout is a contract with Install()'s JS");

BrowserMirror& Mirror() {
  // Boot before the first main-thread publish should look like a 1x1 viewport
  // at scale 1 with a frame already requested, so the editor draws once and
  // then resizes, rather than dividing by zero.
  static BrowserMirror mirror{
      .cssWidth = 1,
      .cssHeight = 1,
      .frameRequested = 1,
      .zoomModifierHeld = 0,
      .devicePixelRatio = 1.0,
      .mouseDownEpochMs = 0.0,
      .mouseDownSeq = 0,
      .readbackRequestId = 0,
      .readbackCompletedId = 0,
      .readbackEnabled = 0,
  };
  return mirror;
}

[[nodiscard]] std::int32_t LoadRelaxed(std::int32_t& field) {
  return std::atomic_ref<std::int32_t>(field).load(std::memory_order_relaxed);
}

// The worker's `performance` has its own time origin, so a worker-side
// `performance.now()` is not comparable with a page-side one. Both contexts do
// agree on `timeOrigin + now()`, which is Unix-epoch milliseconds.
// clang-format off: EM_JS and EM_ASM bodies are JavaScript, which clang-format rewrites
// as C++ - it has already split a `===` into `== =` elsewhere in the editor, a SyntaxError
// the browser reports only once that arm is built.
EM_JS(double, WorkerEpochNowMs, (), { return performance.timeOrigin + performance.now(); });
// clang-format on

/// Sequence number of the most recent main-thread mousedown this thread has
/// already turned into a latency sample.
std::int32_t g_lastObservedMouseDownSeq = 0;

/// App-thread receipt of a proxied mousedown. Registered on the app thread with
/// `EM_CALLBACK_THREAD_CONTEXT_CALLING_THREAD`, so Emscripten registers the DOM
/// listener on the main thread and dispatches the event here. The delta against
/// the main thread's capture-phase timestamp is the full event round trip.
bool OnAppThreadMouseDown(int /*eventType*/, const EmscriptenMouseEvent* /*event*/,
                          void* /*userData*/) {
  BrowserMirror& mirror = Mirror();
  const std::int32_t seqBefore = LoadRelaxed(mirror.mouseDownSeq);
  const double dispatchedAtMs = mirror.mouseDownEpochMs;
  const std::int32_t seqAfter = LoadRelaxed(mirror.mouseDownSeq);
  if (seqBefore == 0 || seqBefore != seqAfter || seqBefore == g_lastObservedMouseDownSeq) {
    return false;
  }
  g_lastObservedMouseDownSeq = seqBefore;

  const double latencyMs = WorkerEpochNowMs() - dispatchedAtMs;
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const samples = window['__donnerInputLatencyMsSamples'];
        if (samples && samples.length < 4096) {
          samples.push($0);
        }
      },
      latencyMs);
  // clang-format on
  return false;
}

}  // namespace

// See InstallWorkerGlobalShim's contract in the header. Written as EM_JS (not
// EM_ASM) so the body's top-level commas survive the preprocessor.
// clang-format off
EM_JS(void, InstallWorkerGlobalShimImpl, (), {
  if (typeof window != 'undefined') {
    return;  // Running on the main thread; the real globals are present.
  }

  globalThis['__donnerApplicationWorker'] = true;
  const noop = function() {};
  const emptyRect = function() {
    return {x : 0, y : 0, left : 0, top : 0, right : 0, bottom : 0, width : 0, height : 0};
  };
  // Enough of CSSStyleDeclaration for the editor's layout writers. Values are
  // stored and dropped: CSS on the page is main-thread state, and a write from
  // this thread cannot reach it. A writer whose effect the user sees has to
  // target the main thread directly instead, the way the editor's cursors do
  // (see header).
  const makeStyle = function() {
    const properties = {};
    const priorities = {};
    return {
      setProperty : function(name, value, priority) {
        properties[name] = value;
        priorities[name] = priority || "";
      },
      removeProperty : function(name) {
        const previous = properties[name] || "";
        delete properties[name];
        delete priorities[name];
        return previous;
      },
      getPropertyValue : function(name) { return properties[name] || ""; },
      getPropertyPriority : function(name) { return priorities[name] || ""; },
      item : function(index) { return Object.keys(properties)[index] || ""; },
      get length() { return Object.keys(properties).length; },
      cssText : "",
    };
  };
  const elements = {};
  const makeElement = function(id) {
    return {
      id : id,
      style : makeStyle(),
      dataset : {},
      hidden : false,
      classList : {add : noop, remove : noop, contains : function() { return false; }},
      setAttribute : noop,
      removeAttribute : noop,
      getAttribute : function() { return null; },
      addEventListener : noop,
      removeEventListener : noop,
      dispatchEvent : function() { return true; },
      focus : noop,
      blur : noop,
      getBoundingClientRect : emptyRect,
    };
  };
  const getElementById = function(id) {
    if (!elements[id]) {
      elements[id] = makeElement(id);
    }
    return elements[id];
  };

  globalThis.document = {
    activeElement : null,
    body : null,
    documentElement : makeElement('html'),
    title : "",
    fullscreenElement : null,
    pointerLockElement : null,
    hidden : false,
    visibilityState : 'visible',
    getElementById : getElementById,
    querySelector : function() { return null; },
    createElement : function(tag) { return makeElement(tag); },
    addEventListener : noop,
    removeEventListener : noop,
  };

  globalThis.window = {
    // Diagnostics land here rather than on the page; see the header.
    document : globalThis.document,
    location : {search : "", href : "", hash : ""},
    devicePixelRatio : 1,
    innerWidth : 1,
    innerHeight : 1,
    isSecureContext : true,
    performance : performance,
    addEventListener : noop,
    removeEventListener : noop,
    dispatchEvent : function() { return true; },
    matchMedia : function() {
      return {matches : false, addEventListener : noop, removeEventListener : noop};
    },
    getSelection : function() { return null; },
    getComputedStyle : function() { return makeStyle(); },
    open : function() { return null; },
    requestAnimationFrame : function(callback) { return setTimeout(callback, 0); },
    cancelAnimationFrame : function(handle) { clearTimeout(handle); },
  };

  // The transferred canvas is an OffscreenCanvas, which has no `style`,
  // `dataset`, or `focus`. Editor code that decorates the UI canvas expects an
  // HTMLCanvasElement, so give it the inert equivalents.
  const canvas = Module['canvas'];
  if (canvas && !canvas.style) {
    canvas.style = makeStyle();
    canvas.dataset = {};
    canvas.setAttribute = noop;
    canvas.getAttribute = function() { return null; };
    canvas.addEventListener = noop;
    canvas.removeEventListener = noop;
    canvas.focus = noop;
    canvas.getBoundingClientRect = emptyRect;
  }
});
// clang-format on

void InstallWorkerGlobalShim() {
  InstallWorkerGlobalShimImpl();
}

void Install() {
  BrowserMirror& mirror = Mirror();
  // clang-format off
  MAIN_THREAD_EM_ASM(
      {
        const base = $0;
        const i32 = base >> 2;
        const f64 = base >> 3;

        const publishViewport = function() {
          HEAP32[i32 + 0] = Math.max(1, Math.floor(window.innerWidth));
          HEAP32[i32 + 1] = Math.max(1, Math.floor(window.innerHeight));
          HEAPF64[f64 + 2] = window.devicePixelRatio || 1.0;
          HEAP32[i32 + 2] = 1;
        };
        publishViewport();
        window.addEventListener('resize', publishViewport, {passive : true});

        const requestFrame = function() {
          HEAP32[i32 + 2] = 1;
        };
        // Capture at window scope: worker canvases and transient DOM overlays
        // can be the event target even though GLFW routes the interaction to
        // the editor canvas.
        for (const eventName of([
               'mousedown',
               'mouseup',
               'mousemove',
               'pointerdown',
               'pointerup',
               'pointermove',
               'pointercancel',
               'pointerenter',
               'pointerleave',
               'wheel',
               'contextmenu',
               'keydown',
               'keyup',
               'compositionstart',
               'compositionupdate',
               'compositionend',
               'beforeinput',
               'input',
               'paste',
               'resize',
               'focus',
               'blur'
             ])) {
          window.addEventListener(eventName, requestFrame, {capture : true, passive : true});
        }
        document.addEventListener('visibilitychange', requestFrame,
                                  {capture : true, passive : true});

        // The page and the browser suites still poke `__donnerEditorFrameRequested`
        // to force a frame. The app thread cannot see that property, so pump it
        // into the mirror from the main thread's own animation frame.
        window['__donnerEditorFrameRequested'] = true;
        const pump = function() {
          if (window['__donnerEditorFrameRequested']) {
            window['__donnerEditorFrameRequested'] = false;
            HEAP32[i32 + 2] = 1;
          }
          requestAnimationFrame(pump);
        };
        requestAnimationFrame(pump);

        // Wheel zoom-modifier shadow. macOS drops the keyup when Cmd is held
        // across a focus change, so clear on blur and on tab hide.
        const canvas = document.getElementById('canvas');
        const setModifier = function(event) {
          HEAP32[i32 + 3] = (event.ctrlKey || event.metaKey) ? 1 : 0;
        };
        const clearModifier = function() {
          HEAP32[i32 + 3] = 0;
        };
        if (canvas) {
          canvas.addEventListener('wheel', setModifier, {capture : true, passive : true});
          // preventDefault mirror. The app consumes every wheel over the
          // canvas (pan and zoom), and a ctrl+wheel left to the browser
          // triggers page zoom. The real consumer runs on the app pthread and
          // cannot veto the default in time, so the page mirrors the decision
          // the app always makes for canvas wheels. Non-passive on purpose.
          canvas.addEventListener('wheel', function(event) { event.preventDefault(); },
                                  {passive : false});
        }
        window.addEventListener('blur', clearModifier);
        document.addEventListener('visibilitychange', clearModifier);

        // Event round-trip probe: capture phase, so this runs before any
        // Emscripten proxying of the same event.
        window.addEventListener('mousedown',
                                function() {
                                  HEAPF64[f64 + 3] = performance.timeOrigin + performance.now();
                                  HEAP32[i32 + 8] = (HEAP32[i32 + 8] | 0) + 1;
                                },
                                {capture : true, passive : true});

        // The ordinary diagnostic flag seeds one capture. The failure-only
        // test flag configures readback support but requests no GPU work until
        // the already-scored screenshot has been retained.
        const readbackParams = new URLSearchParams(window.location.search);
        const seededReadback = readbackParams.has('wgpuReadbackStats');
        const readbackEnabled =
            seededReadback || readbackParams.has('wgpuReadbackOnFailure');
        const initialReadbackRequest = seededReadback ? 1 : 0;
        HEAP32[i32 + 11] = readbackEnabled ? 1 : 0;
        if (readbackEnabled) {
          window['__donnerWgpuReadbackRequested'] = initialReadbackRequest;
          window['__donnerWgpuReadbackCompleted'] = 0;
          window['__donnerWgpuReadbackCaptureStarts'] = 0;
          window['__donnerWgpuReadbackCaptureCompletions'] = 0;
          window['__donnerWgpuReadbackCaptureFailures'] = 0;
          HEAP32[i32 + 9] = initialReadbackRequest;
          window['__donnerRequestWgpuReadback'] = function() {
            const request = Number(window['__donnerWgpuReadbackRequested'] || 0) + 1;
            window['__donnerWgpuReadbackRequested'] = request;
            HEAP32[i32 + 9] = request;
            HEAP32[i32 + 2] = 1;
            window['__donnerEditorFrameRequested'] = true;
            return request;
          };
        }

        window['__donnerMainLoopRenderedFrames'] = 0;
        if (!window['__donnerFrameLoopStats']) {
          window['__donnerFrameLoopStats'] = ({
            'callbacks' : 0,
            'renderedFrames' : 0,
            'inputTriggeredFrames' : 0,
            'workerTriggeredFrames' : 0,
            'timerTriggeredFrames' : 0,
            'workerOnlyFrames' : 0,
            'uiFrameMsSamples' : [],
          });
        }
      },
      &mirror);
  // clang-format on

  emscripten_set_mousedown_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_WINDOW, /*userData=*/nullptr,
                                              /*useCapture=*/EM_TRUE, &OnAppThreadMouseDown,
                                              EM_CALLBACK_THREAD_CONTEXT_CALLING_THREAD);
}

void StoreRelaxed(std::int32_t& field, std::int32_t value) {
  std::atomic_ref<std::int32_t>(field).store(value, std::memory_order_relaxed);
}

bool ReadbackStatsEnabled() {
  return LoadRelaxed(Mirror().readbackEnabled) != 0;
}

int PeekReadbackRequest() {
  BrowserMirror& mirror = Mirror();
  const std::int32_t request = LoadRelaxed(mirror.readbackRequestId);
  const std::int32_t completed = LoadRelaxed(mirror.readbackCompletedId);
  return request > completed ? request : 0;
}

void WakeForPendingReadback() {
  BrowserMirror& mirror = Mirror();
  if (LoadRelaxed(mirror.readbackRequestId) > LoadRelaxed(mirror.readbackCompletedId)) {
    StoreRelaxed(mirror.frameRequested, 1);
  }
}

void MarkReadbackCaptureStarted(int requestId) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerWgpuReadbackCaptureStarts'] =
            Number(window['__donnerWgpuReadbackCaptureStarts'] || 0) + 1;
        window['__donnerWgpuReadbackLastStartedRequest'] = $0;
      },
      requestId);
  // clang-format on
}

void PublishReadbackFailure(int requestId) {
  if (requestId <= 0) {
    return;
  }
  BrowserMirror& mirror = Mirror();
  if (requestId > LoadRelaxed(mirror.readbackCompletedId)) {
    StoreRelaxed(mirror.readbackCompletedId, requestId);
  }
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerWgpuReadbackCompleted'] =
            Math.max(Number(window['__donnerWgpuReadbackCompleted'] || 0), $0);
        window['__donnerWgpuReadbackCaptureFailures'] =
            Number(window['__donnerWgpuReadbackCaptureFailures'] || 0) + 1;
        window['__donnerWgpuReadbackLastFailedRequest'] = $0;
      },
      requestId);
  // clang-format on
}

void PublishReadbackStats(int renderSamples, int renderColored, int renderNonBlack,
                          int renderMaxChannel, int layerSamples, int layerColored,
                          int layerNonBlack, int layerMaxChannel, int selectionChromePixels,
                          int requestId, const int* thumbnailValues, int thumbnailCount) {
  BrowserMirror& mirror = Mirror();
  if (requestId > 0 && requestId > LoadRelaxed(mirror.readbackCompletedId)) {
    StoreRelaxed(mirror.readbackCompletedId, requestId);
  }
  // The async proxy reads the thumbnails after this function returns, so each publication gets its
  // own heap copy, which the main-thread body frees once it has decoded it. A later publication can
  // therefore never overwrite one that is still queued.
  constexpr int kThumbnailStride = 7;
  constexpr int kMaxThumbnails = 64;
  int thumbnails = std::clamp(thumbnailCount, 0, kMaxThumbnails);
  const std::size_t thumbnailValueCount = static_cast<std::size_t>(thumbnails) * kThumbnailStride;
  int* thumbnailBuffer =
      static_cast<int*>(std::malloc(std::max<std::size_t>(1, thumbnailValueCount) * sizeof(int)));
  if (thumbnailBuffer == nullptr) {
    thumbnails = 0;  // Still publish the readback; only its thumbnails are lost.
  } else {
    std::copy(thumbnailValues, thumbnailValues + thumbnailValueCount, thumbnailBuffer);
  }
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        if ($9 > 0) {
          window['__donnerWgpuReadbackCompleted'] =
              Math.max(Number(window['__donnerWgpuReadbackCompleted'] || 0), $9);
          window['__donnerWgpuReadbackCaptureCompletions'] =
              Number(window['__donnerWgpuReadbackCaptureCompletions'] || 0) + 1;
        }
        const base = $10 >> 2;
        const carouselThumbnails = Array.from({ length : $11 }, (unused, index) => {
          const offset = base + index * 7;
          return ({
            'samples' : HEAP32[offset + 0],
            'coloredPixels' : HEAP32[offset + 1],
            'nonBlackPixels' : HEAP32[offset + 2],
            'maxChannel' : HEAP32[offset + 3],
            'fingerprint' : HEAP32[offset + 4] >>> 0,
            'backgroundPixels' : HEAP32[offset + 5],
            'glyphPixels' : HEAP32[offset + 6],
          });
        });
        _free($10);
        const previous = window['__donnerWgpuReadbackStats'];
        window['__donnerWgpuReadbackStats'] = ({
          'frame' : previous ? previous['frame'] + 1 : 1,
          'request' : $9 > 0 ? $9 : (previous ? previous['request'] || 0 : 0),
          'renderPane' : ({
            'samples' : $0,
            'coloredPixels' : $1,
            'nonBlackPixels' : $2,
            'maxChannel' : $3,
          }),
          'layerPreview' : ({
            'samples' : $4,
            'coloredPixels' : $5,
            'nonBlackPixels' : $6,
            'maxChannel' : $7,
          }),
          'selectionChromePixels' : $8,
          'carouselThumbnails' : carouselThumbnails,
        });
      },
      renderSamples, renderColored, renderNonBlack, renderMaxChannel, layerSamples, layerColored,
      layerNonBlack, layerMaxChannel, selectionChromePixels, requestId, thumbnailBuffer,
      thumbnails);
  // clang-format on
}

int CssWidth() {
  return LoadRelaxed(Mirror().cssWidth);
}

int CssHeight() {
  return LoadRelaxed(Mirror().cssHeight);
}

double DevicePixelRatio() {
  const double ratio = Mirror().devicePixelRatio;
  return ratio > 0.0 ? ratio : 1.0;
}

namespace {

/// Last size this thread pushed to the transferred canvas. Resizing an
/// `OffscreenCanvas` clears its backing store and forces a WebGPU surface
/// reconfigure, so only push on an actual change.
int g_appliedBackingWidth = 0;
int g_appliedBackingHeight = 0;

void SyncCanvasBackingSize() {
  const double ratio = DevicePixelRatio();
  const int width = std::max(1, static_cast<int>(CssWidth() * ratio));
  const int height = std::max(1, static_cast<int>(CssHeight() * ratio));
  if (width == g_appliedBackingWidth && height == g_appliedBackingHeight) {
    return;
  }
  g_appliedBackingWidth = width;
  g_appliedBackingHeight = height;
  emscripten_set_canvas_element_size("#canvas", width, height);
}

}  // namespace

int CanvasBackingWidth() {
  SyncCanvasBackingSize();
  return g_appliedBackingWidth;
}

int CanvasBackingHeight() {
  SyncCanvasBackingSize();
  return g_appliedBackingHeight;
}

bool ConsumeFrameRequest() {
  return std::atomic_ref<std::int32_t>(Mirror().frameRequested).exchange(0) != 0;
}

bool ZoomModifierHeld() {
  return LoadRelaxed(Mirror().zoomModifierHeld) != 0;
}

namespace {

/// Ring of recent inter-tick intervals. Bounded so a long session cannot grow
/// unboundedly; percentiles are computed over the window, which is what a
/// storm-length measurement wants anyway.
constexpr std::size_t kTickSampleCapacity = 2048;

struct FrameDriverState {
  void (*frameFn)(void*, bool) = nullptr;
  bool (*canRunFrame)(void*) = nullptr;
  bool (*pollPresentation)(void*) = nullptr;
  void* userData = nullptr;
  pthread_t appThread{};
  em_proxying_queue* proxyQueue = nullptr;
  FrameDriver driver = FrameDriver::SetTimeoutFallback;
  FrameCallbackAdmission admission;
  EventFrameWake eventWake;
  FrameCallbackAdmission progressAdmission;
  double progressDeadlineMs = 0;
  bool eventDeferred = false;
  FrameAttemptStats frameAttempts;
  uint64_t eventDeferrals = 0;
  std::atomic<std::uint32_t> pendingFrames{0};
  std::atomic<std::uint32_t> peakPendingFrames{0};

  double lastTickMs = 0.0;
  std::uint64_t ticks = 0;
  std::array<double, kTickSampleCapacity> intervalsMs{};
  std::size_t intervalCount = 0;
  std::size_t intervalCursor = 0;
  double maxIntervalMs = 0.0;
};

FrameDriverState& Driver() {
  static FrameDriverState state;
  return state;
}

/// Fold one tick into the interval window. Called on the app thread only.
void RecordTick() {
  FrameDriverState& state = Driver();
  const double nowMs = emscripten_get_now();
  if (state.lastTickMs > 0.0) {
    const double intervalMs = nowMs - state.lastTickMs;
    state.intervalsMs[state.intervalCursor] = intervalMs;
    state.intervalCursor = (state.intervalCursor + 1) % kTickSampleCapacity;
    state.intervalCount = std::min(state.intervalCount + 1, kTickSampleCapacity);
    state.maxIntervalMs = std::max(state.maxIntervalMs, intervalMs);
  }
  state.lastTickMs = nowMs;
  ++state.ticks;
}

void RunPresentationProgress(void* token) {
  FrameDriverState& state = Driver();
  const auto generation = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(token));
  if (!state.progressAdmission.isCurrent(generation)) {
    state.progressAdmission.complete(generation);
    return;
  }
  if (emscripten_get_now() >= state.progressDeadlineMs) {
    state.progressAdmission.complete(generation);
    RequestFrame();
    return;
  }
  if (state.pollPresentation(state.userData) && state.progressAdmission.isCurrent(generation)) {
    emscripten_async_call(&RunPresentationProgress, token, 8);
  } else {
    state.progressAdmission.complete(generation);
  }
}

#ifdef DONNER_EDITOR_JSPI
enum class BrowserManagedFrame : std::uint32_t { Driven, Event, Proxied };

// clang-format off
EM_JS(void, ScheduleBrowserManagedFrame, (unsigned int generation, unsigned int kind), {
  setTimeout(() => {
    Promise.resolve(_donner_browser_managed_frame(generation, kind)).catch(function(err) {
      abort("frame-driver.managed-frame: " + (err && err.stack ? err.stack : err));
    });
  }, 0);
});

EM_JS(void, StartBrowserManagedFrameDriver, (unsigned int generation, int useRaf), {
  const schedule = useRaf
    ? (tick) => requestAnimationFrame(tick)
    : (tick) => setTimeout(tick, 16);
  const tick = () => {
    // The next tick cannot enter the editor before the current Wasm promise settles.
    Promise.resolve(_donner_browser_managed_frame(generation, 0)).then((active) => {
      if (active) schedule(tick);
    }).catch(function(err) {
      abort("frame-driver.managed-frame: " + (err && err.stack ? err.stack : err));
    });
  };
  schedule(tick);
});
// clang-format on
#endif

void PostEventFrame(std::uint32_t generation);

void RunEventFrame(void* token) {
  FrameDriverState& state = Driver();
  const auto generation = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(token));
  if (!state.eventWake.isCurrent(generation)) {
    state.eventWake.cancel(generation);
    return;
  }
  if (!state.canRunFrame(state.userData)) {
    ++state.eventDeferrals;
    state.eventDeferred = true;
    return;
  }
  const std::uint32_t servedSerial = state.eventWake.begin();
  state.frameFn(state.userData, true);
  if (state.eventWake.finish(generation, servedSerial)) {
    PostEventFrame(generation);
  }
}

void ScheduleEventFrame(void* token) {
  FrameDriverState& state = Driver();
  const auto generation = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(token));
  if (state.eventWake.isCurrent(generation)) {
#ifdef DONNER_EDITOR_JSPI
    ScheduleBrowserManagedFrame(generation, static_cast<unsigned>(BrowserManagedFrame::Event));
#else
    emscripten_async_call(&RunEventFrame, token, 0);
#endif
  } else {
    state.eventWake.cancel(generation);
  }
}

/// Post the event frame that `EventFrameWake` admitted, or release that admission on failure.
void PostEventFrame(std::uint32_t generation) {
  FrameDriverState& state = Driver();
  void* token = reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation));
  if (!state.proxyQueue ||
      !emscripten_proxy_async(state.proxyQueue, state.appThread, &ScheduleEventFrame, token)) {
    state.eventWake.cancel(generation);
  }
}

/// Every scheduled callback carries a generation, never the lifetime-limited editor pointer.
void RunDrivenFrame(void* token) {
  FrameDriverState& state = Driver();
  const auto generation = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(token));
  if (state.admission.isCurrent(generation)) {
    RecordTick();
    state.frameFn(state.userData, false);
    NotifyFrameFinished();
  }
}

void CompleteProxiedFrame(std::uint32_t generation) {
  FrameDriverState& state = Driver();
  // Release: a reader that sees the count drop has also seen this frame finish.
  if (state.pendingFrames.fetch_sub(1, std::memory_order_release) == 0) {
    FatalAbort("frame-driver.pending-underflow",
               {{"generation", generation}, {"current", state.admission.generation()}});
  }
  state.admission.complete(generation);
}

void RunProxiedFrame(void* token) {
  RunDrivenFrame(token);
  CompleteProxiedFrame(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(token)));
}

void ScheduleProxiedFrame(void* token) {
  FrameDriverState& state = Driver();
  const auto generation = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(token));
  if (state.admission.isCurrent(generation)) {
    // Rendering inside the SDK's unbounded queue drain can starve GPU notifications.
#ifdef DONNER_EDITOR_JSPI
    ScheduleBrowserManagedFrame(generation, static_cast<unsigned>(BrowserManagedFrame::Proxied));
#else
    emscripten_async_call(&RunProxiedFrame, token, 0);
#endif
  } else {
    CompleteProxiedFrame(generation);
  }
}

}  // namespace

#ifdef DONNER_EDITOR_JSPI
extern "C" EMSCRIPTEN_KEEPALIVE bool donner_browser_managed_frame(std::uint32_t generation,
                                                                  std::uint32_t kind) {
  if (!pthread_equal(Driver().appThread, pthread_self())) {
    return false;
  }
  void* token = reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation));
  switch (static_cast<BrowserManagedFrame>(kind)) {
    case BrowserManagedFrame::Driven: RunDrivenFrame(token); break;
    case BrowserManagedFrame::Event: RunEventFrame(token); break;
    case BrowserManagedFrame::Proxied:
      if (Driver().pendingFrames.load(std::memory_order_acquire) == 0) {
        return false;
      }
      RunProxiedFrame(token);
      break;
    default: return false;
  }
  return Driver().admission.isCurrent(generation);
}
#endif

/// Browser main-thread tick. Returns false to retire an obsolete main-thread rAF loop.
extern "C" EMSCRIPTEN_KEEPALIVE bool donner_whole_app_vsync_tick(std::uint32_t generation) {
  FrameDriverState& state = Driver();
  if (!generation) {
    generation = state.admission.generation();
  }
  if (!state.admission.isCurrent(generation)) {
    return false;
  }
  if (state.proxyQueue && state.admission.acquire(generation)) {
    const std::uint32_t pending = state.pendingFrames.fetch_add(1, std::memory_order_relaxed) + 1;
    std::uint32_t peak = state.peakPendingFrames.load(std::memory_order_relaxed);
    while (peak < pending && !state.peakPendingFrames.compare_exchange_weak(
                                 peak, pending, std::memory_order_relaxed)) {}

    void* token = reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation));
    if (!emscripten_proxy_async(state.proxyQueue, state.appThread, &ScheduleProxiedFrame, token)) {
      CompleteProxiedFrame(generation);
    }
  }
  return true;
}

extern "C" EMSCRIPTEN_KEEPALIVE std::uint32_t donner_whole_app_vsync_peak_pending() {
  return Driver().peakPendingFrames.load(std::memory_order_relaxed);
}

/// Main-thread ticks admitted but not yet finished on the app thread. Once a test stops calling
/// `donner_whole_app_vsync_tick`, zero means no driven frame is queued or running.
extern "C" EMSCRIPTEN_KEEPALIVE std::uint32_t donner_whole_app_vsync_pending() {
  return Driver().pendingFrames.load(std::memory_order_acquire);
}

// clang-format off
EM_JS(bool, WorkerRequestAnimationFrameAvailableImpl, (),
      { return typeof globalThis.requestAnimationFrame == 'function'; });
// clang-format on

bool WorkerRequestAnimationFrameAvailable() {
  return WorkerRequestAnimationFrameAvailableImpl();
}

FrameDriver InstallFrameDriver(void (*frameFn)(void*, bool), void* userData,
                               bool (*canRunFrame)(void*), bool (*pollPresentation)(void*)) {
  FrameDriverState& state = Driver();
  state.frameFn = frameFn;
  state.canRunFrame = canRunFrame;
  state.pollPresentation = pollPresentation;
  state.userData = userData;
  state.appThread = pthread_self();
  if (!state.proxyQueue) {
    state.proxyQueue = em_proxying_queue_create();
  }
  if (state.proxyQueue) {
    if (!emscripten_proxy_async(state.proxyQueue, state.appThread, [](void*) {}, nullptr)) {
      FatalAbort("frame-driver.proxy-prewarm");
    }
    emscripten_proxy_execute_queue(state.proxyQueue);
  }

  // clang-format off
  const bool forceProxiedFrames = MAIN_THREAD_EM_ASM_INT({
    return new URLSearchParams(window.location.search).get('frameDriver') === 'proxied-main-raf';
  });
  // clang-format on
  const std::uint32_t generation = state.admission.start();
  (void)state.eventWake.start();
  (void)state.progressAdmission.start();
  state.eventDeferred = false;
#ifndef DONNER_EDITOR_JSPI
  void* token = reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation));
#endif
  if (!forceProxiedFrames && WorkerRequestAnimationFrameAvailable()) {
    // Emscripten's `fps == 0` path selects EM_TIMING_RAF, whose scheduler calls
    // `globalThis.requestAnimationFrame` when it exists. Nothing else to do.
    state.driver = FrameDriver::WorkerRequestAnimationFrame;
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM({ window['__donnerFrameDriver'] = 'worker-raf'; });
    // clang-format on
#ifdef DONNER_EDITOR_JSPI
    StartBrowserManagedFrameDriver(generation, /*useRaf=*/true);
    emscripten_exit_with_live_runtime();
#else
    emscripten_set_main_loop_arg(&RunDrivenFrame, token, /*fps=*/0,
                                 /*simulateInfiniteLoop=*/true);
#endif
    return state.driver;
  }

  // No worker rAF on this engine: Emscripten would fall back to a setTimeout
  // emulation that is not vsync-aligned and is subject to the nested-timer
  // clamp. Drive from the browser main thread's rAF instead and pay one
  // postMessage per frame (measured at ~40 microseconds).
  if (state.proxyQueue == nullptr) {
    state.driver = FrameDriver::SetTimeoutFallback;
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM({ window['__donnerFrameDriver'] = 'set-timeout'; });
    // clang-format on
#ifdef DONNER_EDITOR_JSPI
    StartBrowserManagedFrameDriver(generation, /*useRaf=*/false);
    emscripten_exit_with_live_runtime();
#else
    emscripten_set_main_loop_arg(&RunDrivenFrame, token, /*fps=*/0,
                                 /*simulateInfiniteLoop=*/true);
#endif
    return state.driver;
  }

  state.driver = FrameDriver::ProxiedMainThreadRequestAnimationFrame;
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM({
    window['__donnerFrameDriver'] = 'proxied-main-raf';
    const generation = $0;
    const tick = function() {
      if (_donner_whole_app_vsync_tick(generation)) requestAnimationFrame(tick);
    };
    requestAnimationFrame(tick);
  }, generation);
  // clang-format on
  // The app thread must keep returning to its event loop so the proxying queue
  // drains; `emscripten_exit_with_live_runtime` does exactly that without
  // installing a second scheduler that would double-drive the frame.
  emscripten_exit_with_live_runtime();
  return state.driver;
}

void RequestFrame() {
  FrameDriverState& state = Driver();
  const std::uint32_t generation = state.eventWake.generation();
  if (generation && state.eventWake.request(generation)) {
    PostEventFrame(generation);
  }
}

void RequestPresentationProgress() {
  FrameDriverState& state = Driver();
  const std::uint32_t generation = state.progressAdmission.generation();
  if (!generation) {
    return;
  }
  if (!pthread_equal(state.appThread, pthread_self())) {
    FatalAbort("frame-driver.progress-off-app-thread", {{"generation", generation}});
  }
  if (state.progressAdmission.acquire(generation)) {
    // The original submission age remains authoritative; a busy UI cannot grow this timer forever.
    state.progressDeadlineMs = emscripten_get_now() + 5500.0;
    void* token = reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation));
    emscripten_async_call(&RunPresentationProgress, token, 8);
  }
}

void NotifyFrameFinished() {
  FrameDriverState& state = Driver();
  const std::uint32_t generation = state.eventWake.generation();
  if (state.eventDeferred && generation && state.canRunFrame(state.userData)) {
    state.eventDeferred = false;
#ifdef DONNER_EDITOR_JSPI
    ScheduleBrowserManagedFrame(generation, static_cast<unsigned>(BrowserManagedFrame::Event));
#else
    void* token = reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation));
    emscripten_async_call(&RunEventFrame, token, 0);
#endif
  }
}

void StopFrameDriver() {
  FrameDriverState& state = Driver();
  state.admission.stop();
  state.eventWake.stop();
  state.progressAdmission.stop();
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM({
    window['__donnerClosePackagedResources']?.();
  });
  // clang-format on
  state.pollPresentation = nullptr;
  state.eventDeferred = false;
  state.canRunFrame = nullptr;
  state.frameFn = nullptr;
  state.userData = nullptr;
  emscripten_cancel_main_loop();
}

bool RecordFrameAdmission(bool eventFrame, bool frameActive, bool gpuActive) {
  return Driver().frameAttempts.admit(eventFrame, frameActive, gpuActive);
}

void RecordFrameOutcome(bool eventFrame, bool didRender) {
  Driver().frameAttempts.finish(eventFrame, didRender);
}

FrameTickStats TickStats() {
  const FrameDriverState& state = Driver();
  FrameTickStats stats;
  stats.ticks = state.ticks;
  stats.maxMs = state.maxIntervalMs;
  if (state.intervalCount == 0) {
    return stats;
  }
  std::vector<double> sorted(
      state.intervalsMs.begin(),
      state.intervalsMs.begin() + static_cast<std::ptrdiff_t>(state.intervalCount));
  std::sort(sorted.begin(), sorted.end());
  const auto percentile = [&sorted](double fraction) {
    const std::size_t index = std::min(
        sorted.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(sorted.size())));
    return sorted[index];
  };
  stats.p50Ms = percentile(0.50);
  stats.p99Ms = percentile(0.99);
  return stats;
}

namespace {

/// Publish this frame's ASYNCIFY suspend attribution and the frame driver's
/// tick jitter. Both are per-frame tail statistics, so the page keeps sample
/// arrays rather than running averages.
void PublishSuspendAndTickStats() {
  const FrameSuspendTotals suspend = EndSuspendFrame();
  const FrameTickStats ticks = TickStats();
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        let stats = window['__donnerAsyncifySuspendStats'];
        if (!stats) {
          stats = window['__donnerAsyncifySuspendStats'] = ({
            'frames' : 0,
            'suspends' : 0,
            'totalMs' : 0,
            'frameMsSamples' : [],
            'frameCountSamples' : [],
            'longestMs' : 0,
            'tileYieldMs' : 0,
            'gpuReadbackMs' : 0,
            'deviceWaitMs' : 0,
            'startupMs' : 0,
          });
        }
        stats['frames'] = (stats['frames'] | 0) + 1;
        stats['suspends'] = (stats['suspends'] | 0) + $0;
        stats['totalMs'] += $1;
        stats['longestMs'] = Math.max(stats['longestMs'], $2);
        stats['tileYieldMs'] += $3;
        stats['gpuReadbackMs'] += $4;
        stats['deviceWaitMs'] += $5;
        stats['startupMs'] += $6;
        const kMaxSamples = 4096;
        if (stats['frameMsSamples'].length < kMaxSamples) {
          stats['frameMsSamples'].push($1);
          stats['frameCountSamples'].push($0);
        }

        window['__donnerFrameTickStats'] = ({
          'driver' : window['__donnerFrameDriver'] || 'unknown',
          'ticks' : $7,
          'p50Ms' : $8,
          'p99Ms' : $9,
          'maxMs' : $10,
        });
      },
      static_cast<int>(suspend.count), suspend.totalMs, suspend.longestMs,
      suspend.msByKind[static_cast<std::size_t>(SuspendKind::TileYield)],
      suspend.msByKind[static_cast<std::size_t>(SuspendKind::GpuReadback)],
      suspend.msByKind[static_cast<std::size_t>(SuspendKind::DeviceWait)],
      suspend.msByKind[static_cast<std::size_t>(SuspendKind::Startup)],
      static_cast<double>(ticks.ticks), ticks.p50Ms, ticks.p99Ms, ticks.maxMs);
  // clang-format on
  // Open the next frame's attribution window immediately: the interval between
  // this publish and the next frame body is the browser's, not ours, but any
  // suspend that happens in it is still frame cost the next sample should own.
  BeginSuspendFrame();
}

/// Doubles per category in the published memory buffer: retained, retained high
/// water, transient this frame, transient high water, entry count.
constexpr std::size_t kMemoryFieldsPerCategory = 5;
/// Doubles per stage: net this frame, cumulative net, max net, entry count.
constexpr std::size_t kMemoryFieldsPerStage = 4;
/// Doubles per allocation-size bucket: live bytes, live blocks, peak bytes.
constexpr std::size_t kMemoryFieldsPerBucket = 3;
/// Doubles per live large block: usable bytes, then the `AllocTag` that
/// allocated it.
constexpr std::size_t kMemoryFieldsPerLiveLarge = 2;
/// Doubles per allocation tag: live bytes, live blocks, peak bytes, total
/// allocations.
constexpr std::size_t kMemoryFieldsPerAllocTag = 4;

/// Offsets of the layout descriptor, which is the first thing in the buffer.
///
/// The block bases and strides used to be `EM_ASM` arguments. That ran out:
/// `EM_ASM` substitutes `$0` upward and stops before `$16`, so adding the
/// allocation-tag block silently published `$16 is not defined` on every frame
/// instead of a sample. They travel in the buffer now, which has no such limit
/// and keeps one description of the layout for both sides to read.
enum MemoryLayoutField : std::size_t {
  kLayoutHeaderBase = 0,
  kLayoutCategoryBase = 1,
  kLayoutFieldsPerCategory = 2,
  kLayoutCategoryCount = 3,
  kLayoutStageBase = 4,
  kLayoutFieldsPerStage = 5,
  kLayoutStageCount = 6,
  kLayoutBucketBase = 7,
  kLayoutFieldsPerBucket = 8,
  kLayoutBucketCount = 9,
  kLayoutRecentLargeBase = 10,
  kLayoutRecentLargeCount = 11,
  kLayoutLiveLargeBase = 12,
  kLayoutFieldsPerLiveLarge = 13,
  kLayoutLiveLargeCount = 14,
  kLayoutAllocTagBase = 15,
  kLayoutFieldsPerAllocTag = 16,
  kLayoutAllocTagCount = 17,
  kMemoryLayoutFields = 18,
};

/// Doubles in the process-wide block: the six platform totals, the retained sum
/// and its high water, and the large-block table overflow count.
constexpr std::size_t kMemoryHeaderFields = 9;
constexpr std::size_t kMemoryHeaderBase = kMemoryLayoutFields;
constexpr std::size_t kMemoryCategoryBase = kMemoryHeaderBase + kMemoryHeaderFields;
constexpr std::size_t kMemoryStageBase =
    kMemoryCategoryBase + kMemoryCategoryCount * kMemoryFieldsPerCategory;
constexpr std::size_t kMemoryBucketBase =
    kMemoryStageBase + kMemoryStageCount * kMemoryFieldsPerStage;
constexpr std::size_t kMemoryLargeBase =
    kMemoryBucketBase + kHeapSizeBucketCount * kMemoryFieldsPerBucket;
constexpr std::size_t kMemoryLiveLargeBase = kMemoryLargeBase + kRecentLargeAllocationCount;
constexpr std::size_t kMemoryAllocTagBase =
    kMemoryLiveLargeBase + kLiveLargeBlockCount * kMemoryFieldsPerLiveLarge;
constexpr std::size_t kMemoryBufferDoubles =
    kMemoryAllocTagBase + kAllocTagCount * kMemoryFieldsPerAllocTag;

/// `MAIN_THREAD_ASYNC_EM_ASM` posts a task and returns, so the buffer it points
/// at has to outlive the post. A ring means a frame's sample is only clobbered
/// once the app thread has published this many more frames, which on a stalled
/// main thread costs a stale sample rather than a torn one.
constexpr std::size_t kMemoryBufferSlots = 8;

/// Publish the frame's byte attribution onto `window.__donnerMemoryStats`.
///
/// The buffer is a flat `double` array rather than an argument list because
/// there are five numbers per category and `EM_ASM` argument slots do not
/// stretch that far.
///
/// The category names are a JS literal rather than strings read out of linear
/// memory: an `EM_ASM` body is minified by closure along with the rest of the
/// glue, and the string helpers (`UTF8ToString` and friends) are module-local
/// bindings that closure is free to rename, so reaching for one from inside a
/// body throws `TypeError: a is not a function` and kills the app thread. The
/// literal is kept honest two ways: `MemoryCategoryNamesMatch` (below) asserts
/// it against the C++ enum in a native test, and the body publishes a mismatch
/// flag if the two lengths ever disagree at runtime.
void PublishMemoryAttribution() {
  static double buffers[kMemoryBufferSlots][kMemoryBufferDoubles];
  static std::size_t nextSlot = 0;

  const MemoryAttributionSample sample = SampleMemoryAttribution();
  double* buffer = buffers[nextSlot];
  nextSlot = (nextSlot + 1) % kMemoryBufferSlots;

  buffer[kLayoutHeaderBase] = static_cast<double>(kMemoryHeaderBase);
  buffer[kLayoutCategoryBase] = static_cast<double>(kMemoryCategoryBase);
  buffer[kLayoutFieldsPerCategory] = static_cast<double>(kMemoryFieldsPerCategory);
  buffer[kLayoutCategoryCount] = static_cast<double>(kMemoryCategoryCount);
  buffer[kLayoutStageBase] = static_cast<double>(kMemoryStageBase);
  buffer[kLayoutFieldsPerStage] = static_cast<double>(kMemoryFieldsPerStage);
  buffer[kLayoutStageCount] = static_cast<double>(kMemoryStageCount);
  buffer[kLayoutBucketBase] = static_cast<double>(kMemoryBucketBase);
  buffer[kLayoutFieldsPerBucket] = static_cast<double>(kMemoryFieldsPerBucket);
  buffer[kLayoutBucketCount] = static_cast<double>(kHeapSizeBucketCount);
  buffer[kLayoutRecentLargeBase] = static_cast<double>(kMemoryLargeBase);
  buffer[kLayoutRecentLargeCount] = static_cast<double>(kRecentLargeAllocationCount);
  buffer[kLayoutLiveLargeBase] = static_cast<double>(kMemoryLiveLargeBase);
  buffer[kLayoutFieldsPerLiveLarge] = static_cast<double>(kMemoryFieldsPerLiveLarge);
  buffer[kLayoutLiveLargeCount] = static_cast<double>(kLiveLargeBlockCount);
  buffer[kLayoutAllocTagBase] = static_cast<double>(kMemoryAllocTagBase);
  buffer[kLayoutFieldsPerAllocTag] = static_cast<double>(kMemoryFieldsPerAllocTag);
  buffer[kLayoutAllocTagCount] = static_cast<double>(kAllocTagCount);

  double* header = buffer + kMemoryHeaderBase;
  header[0] = static_cast<double>(sample.wasmHeapBytes);
  header[1] = static_cast<double>(sample.wasmHeapHighWaterBytes);
  header[2] = static_cast<double>(sample.mallocLiveBytes);
  header[3] = static_cast<double>(sample.mallocLiveHighWaterBytes);
  header[4] = static_cast<double>(sample.mallocFreeBytes);
  header[5] = static_cast<double>(sample.mallocArenaBytes);
  header[6] = static_cast<double>(sample.totalRetainedBytes);
  header[7] = static_cast<double>(sample.totalRetainedHighWaterBytes);
  // Filled after the histogram is read, below.
  header[8] = 0.0;
  for (std::size_t index = 0; index < kMemoryCategoryCount; ++index) {
    double* slot = buffer + kMemoryCategoryBase + index * kMemoryFieldsPerCategory;
    slot[0] = static_cast<double>(sample.retainedBytes[index]);
    slot[1] = static_cast<double>(sample.retainedHighWaterBytes[index]);
    slot[2] = static_cast<double>(sample.transientBytes[index]);
    slot[3] = static_cast<double>(sample.transientHighWaterBytes[index]);
    slot[4] = static_cast<double>(sample.entryCounts[index]);
  }

  const MemoryStageSample stages = SampleMemoryStages();
  for (std::size_t index = 0; index < kMemoryStageCount; ++index) {
    double* slot = buffer + kMemoryStageBase + index * kMemoryFieldsPerStage;
    slot[0] = static_cast<double>(stages.netBytes[index]);
    slot[1] = static_cast<double>(stages.cumulativeNetBytes[index]);
    slot[2] = static_cast<double>(stages.maxNetBytes[index]);
    slot[3] = static_cast<double>(stages.entries[index]);
  }

  const HeapSizeHistogram histogram = SampleHeapSizeHistogram();
  header[8] = static_cast<double>(histogram.tableOverflows);
  for (std::size_t index = 0; index < kHeapSizeBucketCount; ++index) {
    double* slot = buffer + kMemoryBucketBase + index * kMemoryFieldsPerBucket;
    slot[0] = static_cast<double>(histogram.liveBytes[index]);
    slot[1] = static_cast<double>(histogram.liveBlocks[index]);
    slot[2] = static_cast<double>(histogram.peakLiveBytes[index]);
  }

  for (std::size_t index = 0; index < kRecentLargeAllocationCount; ++index) {
    buffer[kMemoryLargeBase + index] = static_cast<double>(histogram.recentLargeBytes[index]);
  }
  for (std::size_t index = 0; index < kLiveLargeBlockCount; ++index) {
    double* slot = buffer + kMemoryLiveLargeBase + index * kMemoryFieldsPerLiveLarge;
    slot[0] = static_cast<double>(histogram.liveLargeBytes[index]);
    slot[1] = static_cast<double>(histogram.liveLargeTags[index]);
  }

  const AllocTagTotals tagTotals = SampleAllocTagTotals();
  for (std::size_t index = 0; index < kAllocTagCount; ++index) {
    double* slot = buffer + kMemoryAllocTagBase + index * kMemoryFieldsPerAllocTag;
    slot[0] = static_cast<double>(tagTotals.liveBytes[index]);
    slot[1] = static_cast<double>(tagTotals.liveBlocks[index]);
    slot[2] = static_cast<double>(tagTotals.peakLiveBytes[index]);
    slot[3] = static_cast<double>(tagTotals.totalAllocations[index]);
  }

  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const buffer = $0 >> 3;
        const heap = HEAPF64;
        // The buffer starts with its own layout descriptor; see
        // `MemoryLayoutField`. Reading the bases from the data instead of from
        // `EM_ASM` arguments keeps the block count unbounded and keeps one
        // description of the layout rather than two that can disagree.
        const headerBase = buffer + heap[buffer + 0];
        const categoryBase = buffer + heap[buffer + 1];
        const fieldsPerCategory = heap[buffer + 2];
        const categoryCount = heap[buffer + 3];
        const stageBase = buffer + heap[buffer + 4];
        const fieldsPerStage = heap[buffer + 5];
        const stageCount = heap[buffer + 6];
        const bucketBase = buffer + heap[buffer + 7];
        const fieldsPerBucket = heap[buffer + 8];
        const bucketCount = heap[buffer + 9];
        const recentLargeBase = buffer + heap[buffer + 10];
        const recentLargeCount = heap[buffer + 11];
        const liveLargeBase = buffer + heap[buffer + 12];
        const fieldsPerLiveLarge = heap[buffer + 13];
        const liveLargeCount = heap[buffer + 14];
        const allocTagBase = buffer + heap[buffer + 15];
        const fieldsPerAllocTag = heap[buffer + 16];
        const allocTagCount = heap[buffer + 17];
        // Mirror of `donner::MemoryCategory`, in enum order. Parenthesized
        // because the preprocessor splits `EM_ASM` macro arguments on top-level
        // commas and brackets do not protect them.
        const names = ([
          'compositorSegmentBitmaps', 'compositorSegmentTextures', 'compositorLayerBitmaps',
          'compositorLayerTextures', 'renderResultTiles', 'workerFrameSnapshot',
          'presentationTiles', 'presentationOverviewTiles', 'presentationRetired', 'layerThumbnails'
        ]);
        window['__donnerMemoryCategoryMismatch'] = names.length !== categoryCount;
        const categories = {};
        for (let index = 0; index < names.length; ++index) {
          const slot = categoryBase + index * fieldsPerCategory;
          categories[names[index]] = ({
            'retainedBytes' : heap[slot],
            'retainedHighWaterBytes' : heap[slot + 1],
            'transientBytes' : heap[slot + 2],
            'transientHighWaterBytes' : heap[slot + 3],
            'entries' : heap[slot + 4],
          });
        }
        // Mirror of `donner::MemoryStage`, in enum order.
        const stageNames = ([
          'workerRenderFrame', 'workerBuildPreview', 'workerFinalSnapshot', 'workerOther',
          'appPollResult', 'appUiFrame', 'appHostFrame', 'appInput'
        ]);
        window['__donnerMemoryStageMismatch'] = stageNames.length !== stageCount;
        const stages = {};
        for (let index = 0; index < stageNames.length; ++index) {
          const slot = stageBase + index * fieldsPerStage;
          stages[stageNames[index]] = ({
            'netBytes' : heap[slot],
            'cumulativeNetBytes' : heap[slot + 1],
            'maxNetBytes' : heap[slot + 2],
            'entries' : heap[slot + 3],
          });
        }
        // Live heap by block size; bucket k covers [2^k, 2^(k+1)) bytes. Only
        // non-empty buckets are published so the object stays readable.
        const sizeBuckets = {};
        for (let index = 0; index < bucketCount; ++index) {
          const slot = bucketBase + index * fieldsPerBucket;
          if (heap[slot + 2] === 0) {
            continue;
          }
          sizeBuckets[index] = ({
            'liveBytes' : heap[slot],
            'liveBlocks' : heap[slot + 1],
            'peakLiveBytes' : heap[slot + 2],
          });
        }
        const recentLarge = [];
        for (let index = 0; index < recentLargeCount; ++index) {
          const value = heap[recentLargeBase + index];
          if (value > 0) {
            recentLarge.push(value);
          }
        }
        // Mirror of `donner::AllocTag`, in enum order. Indexed by the tag value
        // stored beside each live large block.
        const tagNames = ([
          'untagged', 'workerRenderFrame', 'workerBuildPreview', 'workerFinalSnapshot',
          'workerOther', 'appPollResult', 'appUiFrame', 'appHostFrame', 'appInput',
          'renderTileRaster', 'gpuReadbackStaging', 'compositorBitmap', 'presentationUpload',
          'imguiDrawLists'
        ]);
        window['__donnerAllocTagMismatch'] = tagNames.length !== allocTagCount;
        const liveLarge = [];
        for (let index = 0; index < liveLargeCount; ++index) {
          const slot = liveLargeBase + index * fieldsPerLiveLarge;
          const value = heap[slot];
          if (value > 0) {
            liveLarge.push(([ value, tagNames[heap[slot + 1]] || 'unknown' ]));
          }
        }
        const allocTags = {};
        for (let index = 0; index < allocTagCount; ++index) {
          const slot = allocTagBase + index * fieldsPerAllocTag;
          if (heap[slot + 3] === 0) {
            continue;
          }
          allocTags[tagNames[index]] = ({
            'liveBytes' : heap[slot],
            'liveBlocks' : heap[slot + 1],
            'peakLiveBytes' : heap[slot + 2],
            'totalAllocations' : heap[slot + 3],
          });
        }
        const stats = ({
          'frames' : ((window['__donnerMemoryStats'] && window['__donnerMemoryStats']['frames']) ||
                      0) +
              1,
          'wasmHeapBytes' : heap[headerBase],
          'wasmHeapHighWaterBytes' : heap[headerBase + 1],
          'mallocLiveBytes' : heap[headerBase + 2],
          'mallocLiveHighWaterBytes' : heap[headerBase + 3],
          'mallocFreeBytes' : heap[headerBase + 4],
          'mallocArenaBytes' : heap[headerBase + 5],
          'totalRetainedBytes' : heap[headerBase + 6],
          'totalRetainedHighWaterBytes' : heap[headerBase + 7],
          'largeBlockTableOverflows' : heap[headerBase + 8],
          'categories' : categories,
          'stages' : stages,
          'sizeBuckets' : sizeBuckets,
          'recentLargeBytes' : recentLarge,
          'liveLargeBytes' : liveLarge,
          'allocTags' : allocTags,
        });
        window['__donnerMemoryStats'] = stats;
        const series = window['__donnerMemorySeries'] || (window['__donnerMemorySeries'] = []);
        const kMaxSamples = 4096;
        if (series.length < kMaxSamples) {
          series.push(([ heap[headerBase], heap[headerBase + 2], heap[headerBase + 6] ]));
        }
      },
      buffer);
  // clang-format on
}

}  // namespace

void RecordFrameSample(int triggerBits, double frameMs, int callbacks) {
  const double completedAtEpochMs = WorkerEpochNowMs();
  const FrameAttemptStats& attempts = Driver().frameAttempts;
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const stats = window['__donnerFrameLoopStats'];
        if (!stats) {
          return;
        }
        window['__donnerFrameAdmissionStats'] = ({
          'scheduledAttempts': $5, 'eventAttempts': $6,
          'scheduledIdle': $7, 'eventIdle': $8,
          'scheduledRendered': $9, 'eventRendered': $10,
          'blockedByFrame': $11, 'blockedByGpu': $12, 'eventDeferrals': $13,
        });
        stats['callbacks'] = (stats['callbacks'] | 0) + $2;
        stats['renderedFrames'] = (stats['renderedFrames'] | 0) + 1;
        if ($0 & 1) {
          stats['workerTriggeredFrames'] = (stats['workerTriggeredFrames'] | 0) + 1;
        }
        if ($0 & 2) {
          stats['inputTriggeredFrames'] = (stats['inputTriggeredFrames'] | 0) + 1;
        }
        if ($0 & 4) {
          stats['timerTriggeredFrames'] = (stats['timerTriggeredFrames'] | 0) + 1;
        }
        if ($0 == 1) {
          stats['workerOnlyFrames'] = (stats['workerOnlyFrames'] | 0) + 1;
        }
        const kMaxSamples = 4096;
        if (stats['uiFrameMsSamples'].length < kMaxSamples) {
          stats['uiFrameMsSamples'].push($1);
        }
        // Transfer the producer clock so queued diagnostics do not inflate frame latency.
        stats['lastFrameAtMs'] = $4 - performance.timeOrigin;
        stats['lastFramePublicationDelayMs'] =
            Math.max(0, performance.now() - stats['lastFrameAtMs']);
        const workerStats = window['__donnerWorkerStats'];
        if (workerStats && workerStats['publishReason'] === 'render-result' &&
            workerStats['acceptedForPresentation'] &&
            window['__donnerHostFrameTiming']?.['lastSurfacePresented'] &&
            Object.is(workerStats['presentedAtMs'], undefined)) {
          workerStats['presentedAtMs'] = stats['lastFrameAtMs'];
          workerStats['presentationPublicationDelayMs'] = stats['lastFramePublicationDelayMs'];
          workerStats['presentingFrame'] = $14 ? 'event' : 'scheduled';
        }
        window['__donnerMainLoopRenderedFrames'] =
            Number(window['__donnerMainLoopRenderedFrames'] || 0) + 1;
        window['__donnerHeapBytes'] = $3;
        window['__donnerHeapBytesHighWater'] =
            Math.max(Number(window['__donnerHeapBytesHighWater'] || 0), $3);
      },
      triggerBits, frameMs, callbacks, static_cast<double>(emscripten_get_heap_size()),
      completedAtEpochMs,
      static_cast<double>(attempts.attempts[0]), static_cast<double>(attempts.attempts[1]),
      static_cast<double>(attempts.idle[0]), static_cast<double>(attempts.idle[1]),
      static_cast<double>(attempts.rendered[0]), static_cast<double>(attempts.rendered[1]),
      static_cast<double>(attempts.blockedByFrame), static_cast<double>(attempts.blockedByGpu),
      static_cast<double>(Driver().eventDeferrals),
      attempts.lastRenderedEventFrame.value_or(false) ? 1 : 0);
  // clang-format on

  PublishSuspendAndTickStats();
  PublishMemoryAttribution();
}

void PublishImGuiDrawStats(int vertexCount, int indexCount, int commandListCount) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const previous = window['__donnerImGuiDrawStats'];
        window['__donnerImGuiDrawStats'] = ({
          'vertices' : $0,
          'indices' : $1,
          'commandLists' : $2,
          // The retained staging arrays are sized by the worst frame, not the
          // current one, so the peak is the number that explains the heap.
          'peakVertices' : Math.max(previous ? previous['peakVertices'] : 0, $0),
          'peakIndices' : Math.max(previous ? previous['peakIndices'] : 0, $1),
          'frames' : (previous ? previous['frames'] : 0) + 1,
        });
        window['__donnerPendingImGuiDrawStats'] = ({
          'vertices' : $0,
          'indices' : $1,
          'commandLists' : $2,
        });
      },
      vertexCount, indexCount, commandListCount);
  // clang-format on
}

void PublishHostFrameTiming(double endFrameMs, double imguiRenderMs, double surfaceAcquireMs,
                            double underlayMs, double imguiDrawMs, double directMs,
                            double readbackMs, double presentMs, bool surfaceAcquired,
                            bool surfacePresented) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const stats = window['__donnerHostFrameTiming'] ||
                      (window['__donnerHostFrameTiming'] = ({'frames' : 0, 'sums' : {}}));
        const names = ([
          'endFrameMs', 'imguiRenderMs', 'surfaceAcquireMs', 'underlayMs', 'imguiDrawMs',
          'directMs', 'readbackMs', 'presentMs'
        ]);
        const values = ([ $0, $1, $2, $3, $4, $5, $6, $7 ]);
        stats['frames'] = (stats['frames'] | 0) + 1;
        stats['lastSurfaceAcquired'] = !!$8;
        stats['lastSurfacePresented'] = !!$9;
        stats['surfaceAcquiredFrames'] = (stats['surfaceAcquiredFrames'] | 0) + ($8 ? 1 : 0);
        stats['surfacePresentedFrames'] = (stats['surfacePresentedFrames'] | 0) + ($9 ? 1 : 0);
        const underlay = window['__donnerPendingUnderlayDrawStats'];
        const imgui = window['__donnerPendingImGuiDrawStats'];
        stats['lastUnderlaySequence'] = Number(underlay ? underlay['sequence'] : 0);
        stats['lastUnderlayHostFrame'] = underlay ? stats['frames'] : 0;
        stats['lastCheckerboardDraws'] = Number(underlay ? underlay['checkerboardDraws'] : 0);
        stats['lastOverviewTileDraws'] = Number(underlay ? underlay['overviewTileDraws'] : 0);
        stats['lastActiveTileDraws'] = Number(underlay ? underlay['activeTileDraws'] : 0);
        stats['lastUnderlayDirectMs'] = Number(underlay ? underlay['directTotalMs'] : 0);
        stats['lastImguiVertices'] = Number(imgui ? imgui['vertices'] : 0);
        stats['lastImguiIndices'] = Number(imgui ? imgui['indices'] : 0);
        stats['lastImguiCommandLists'] = Number(imgui ? imgui['commandLists'] : 0);
        delete window['__donnerPendingUnderlayDrawStats'];
        delete window['__donnerPendingImGuiDrawStats'];
        for (let index = 0; index < names.length; ++index) {
          stats[names[index]] = values[index];
          stats['sums'][names[index]] = (stats['sums'][names[index]] || 0) + values[index];
        }
      },
      endFrameMs, imguiRenderMs, surfaceAcquireMs, underlayMs, imguiDrawMs, directMs, readbackMs,
      presentMs, surfaceAcquired ? 1 : 0, surfacePresented ? 1 : 0);
  // clang-format on
}

void PublishPinchZoomPolicy(double wheelDeltaPerLnScale) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      { window['__donnerPinchWheelDeltaPerLnScale'] = $0; }, wheelDeltaPerLnScale);
  // clang-format on
}

void NotifyFirstFramePresented(int headlessDeviceCreations) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerHeadlessDeviceCreations'] = $0;
        if (window['__donnerFirstFramePresented']) {
          return;
        }
        window['__donnerNotifyFirstFramePresented']();
      },
      headlessDeviceCreations);
  // clang-format on
}

// clang-format off
EM_JS(void, RecordPresentedDocumentFrameStats,
      (double documentGeneration, double frameVersion, double presentedAtEpochMs,
       int surfacePresented), {
        if (surfacePresented && Number.isSafeInteger(documentGeneration) &&
            documentGeneration > 0 && Number.isSafeInteger(frameVersion) && frameVersion >= 0 &&
            Number.isFinite(presentedAtEpochMs) && presentedAtEpochMs >= performance.timeOrigin) {
          const presented = window['__donnerPresentedDocumentStats'] || ({
            'count': 0, 'documentGeneration': 0, 'frameVersion': 0, 'samples': [],
          });
          if (presented['documentGeneration'] !== documentGeneration ||
              presented['frameVersion'] !== frameVersion) {
            const at = presentedAtEpochMs - performance.timeOrigin;
            presented['count'] += 1;
            presented['documentGeneration'] = documentGeneration;
            presented['frameVersion'] = frameVersion;
            presented['lastPresentedAtMs'] = at;
            presented['lastPublicationDelayMs'] = Math.max(0, performance.now() - at);
            presented['samples'][(presented['count'] - 1) % 4096] =
                ([presented['count'], documentGeneration, frameVersion, at]);
            window['__donnerPresentedDocumentStats'] = presented;
          }
        }
      });
// clang-format on

// Pure scalar predicates keep completion attribution separate from its accounting effects.
// clang-format off
EM_JS(int, WorkerFrameBoundaryKnown,
      (int supplied, double admissionSequence, double producerGeneration), {
        return Boolean(supplied) && Number.isSafeInteger(admissionSequence) && admissionSequence > 0 &&
            Number.isSafeInteger(producerGeneration) && producerGeneration >= 0;
      });

EM_JS(int, WorkerFrameSameProducer,
      (int boundaryKnown, double expectedGeneration, double completedGeneration), {
        return Boolean(boundaryKnown) && Object.is(expectedGeneration, completedGeneration);
      });

EM_JS(int, WorkerFrameIdentityMatches,
      (double expectedDocument, double expectedVersion, double expectedCapture,
       double completedDocument, double completedVersion, double completedCapture), {
        return Object.is(expectedDocument, completedDocument) &&
            Object.is(expectedVersion, completedVersion) && Object.is(expectedCapture, completedCapture);
      });

EM_JS(int, WorkerFrameEligible,
      (int currentProducer, int sameProducer, double admissionSequence, double boundarySequence), {
        return Boolean(currentProducer) && Boolean(sameProducer) && admissionSequence > boundarySequence;
      });

EM_JS(int, WorkerFrameCompletionTimeValid,
      (double completedAt), {
        return Number.isFinite(completedAt) && completedAt >= 0;
      });
// clang-format on

void PublishPresentedDocumentFrame(std::uint64_t documentGeneration, std::uint64_t frameVersion,
                                   bool surfacePresented, std::uint64_t admissionSequence,
                                   std::uint64_t producerGeneration, std::uint64_t captureId,
                                   bool currentProducer) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        if ($7) RecordPresentedDocumentFrameStats($0, $1, $2, $3);
        const stats = window['__donnerWorkerStats'];
        if (!stats || stats['publishReason'] !== 'render-result' || stats['resultFramePresented']) {
          return;
        }
        const boundaryKnown = Boolean(WorkerFrameBoundaryKnown(
            stats['presentationBoundaryKnown'] === true, $4, $5));
        const sameProducer = Boolean(WorkerFrameSameProducer(
            boundaryKnown, stats['presentationProducerGeneration'], $5));
        const eligible = Boolean(WorkerFrameEligible(
            $7, sameProducer, $4, stats['presentationAdmissionSequence']));
        const matches = sameProducer && Boolean(WorkerFrameIdentityMatches(
            stats['documentGeneration'], stats['frameVersion'], stats['captureId'], $0, $1, $6));
        if (!boundaryKnown) {
          stats['presentationBoundaryUnknown'] = true;
          stats['unattributedFramesCompleted'] = (stats['unattributedFramesCompleted'] | 0) + 1;
          return;
        }
        if (!matches) {
          stats['framesPresentedWithoutResult'] = (stats['framesPresentedWithoutResult'] | 0) + 1;
        }
        if (!eligible) {
          stats['preexistingFramesCompleted'] = (stats['preexistingFramesCompleted'] | 0) + 1;
          return;
        }
        if (matches) {
          const completedAt = $2 - performance.timeOrigin;
          if (!WorkerFrameCompletionTimeValid(completedAt)) return;
          stats['resultFrameCompletedAtMs'] = completedAt;
          stats['resultFramePresented'] = true;
          stats['framesPresentedWithoutResult'] = stats['framesPresentedWithoutResult'] | 0;
          stats['postPollFramesCompletedWithoutResult'] =
              stats['postPollFramesCompletedWithoutResult'] | 0;
        } else {
          stats['postPollFramesCompletedWithoutResult'] =
              (stats['postPollFramesCompletedWithoutResult'] | 0) + 1;
        }
      },
      static_cast<double>(documentGeneration), static_cast<double>(frameVersion), WorkerEpochNowMs(),
      static_cast<int>(surfacePresented), static_cast<double>(admissionSequence),
      static_cast<double>(producerGeneration), static_cast<double>(captureId), currentProducer);
  // clang-format on
}

void RecordScrollDebug(bool zoomModifierHeld, double xoffset, double yoffset,
                       bool physicalKeyHeld) {
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const previous = window['__donnerLastScrollEvent'];
        window['__donnerLastScrollEvent'] = ({
          'zoomModifierHeld' : Boolean($0),
          'phys' : $3,
          'dom' : $0,
          'xoffset' : $1,
          'yoffset' : $2,
          'count' : ((previous && previous['count']) || 0) + 1,
        });
      },
      zoomModifierHeld ? 1 : 0, xoffset, yoffset, physicalKeyHeld ? 1 : 0);
  // clang-format on
}

extern "C" EMSCRIPTEN_KEEPALIVE void donner_catalog_font_complete(
    uint32_t session, uint32_t assetIndex, double requestToken, const uint8_t* bytes, size_t size) {
  constexpr double kMaximumExactJsInteger = 9007199254740991.0;
  const auto assets = svg::CatalogFontAssets();
  if (assetIndex >= assets.size() || !std::isfinite(requestToken) || requestToken < 1 ||
      requestToken > kMaximumExactJsInteger || std::floor(requestToken) != requestToken) {
    return;
  }
  std::shared_ptr<svg::CatalogEncodedFontStore> store;
  {
    auto& sessions = FontSessions();
    std::lock_guard lock(sessions.mutex);
    const auto found = sessions.stores.find(session);
    if (found == sessions.stores.end()) {
      return;
    }
    store = found->second.lock();
  }
  if (!store) {
    return;
  }
  const auto& asset = assets[assetIndex];
  const uint64_t token = static_cast<uint64_t>(requestToken);
  if (!bytes || size != asset.encodedBytes ||
      size > svg::CatalogEncodedFontStore::kMaximumAssetBytes) {
    store->fail(asset.contentId, token);
    return;
  }
  // The application-owned JS broker has checked the exact compiled digest before this callback.
  // The store independently checks token, manifest identity, byte length, and the WOFF2 header.
  if (!store->publishVerified(asset.contentId, token, std::vector<uint8_t>(bytes, bytes + size))) {
    store->fail(asset.contentId, token);
  }
}

uint32_t InstallCatalogFonts(std::shared_ptr<svg::CatalogEncodedFontStore> store) {
  if (!store) {
    return 0;
  }
  uint32_t session;
  {
    auto& sessions = FontSessions();
    std::lock_guard lock(sessions.mutex);
    if (sessions.nextId == 0) {
      return 0;
    }
    session = sessions.nextId++;
    sessions.stores.emplace(session, store);
  }
  std::string manifest = "[";
  for (const auto& asset : svg::CatalogFontAssets()) {
    if (manifest.size() > 1) {
      manifest += ',';
    }
    // Paths and hashes are restricted ASCII generated from the pinned catalog, never user text.
    manifest += "{\"id\":\"" + asset.contentId + "\",\"path\":\"" + asset.packagePath +
                "\",\"encodedBytes\":" + std::to_string(asset.encodedBytes) +
                ",\"decodedBytes\":" + std::to_string(asset.decodedBytes) + "}";
  }
  manifest += ']';
  char* ownedManifest = static_cast<char*>(std::malloc(manifest.size() + 1));
  if (!ownedManifest) {
    UninstallCatalogFonts(session);
    return 0;
  }
  std::memcpy(ownedManifest, manifest.c_str(), manifest.size() + 1);
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
    const session = $0;
    let assets;
    try {
      assets = JSON.parse(UTF8ToString($1));
    } finally {
      _free($1);
    }
    const brokers = window['__donnerCatalogBrokers'] || new Map();
    window['__donnerCatalogBrokers'] = brokers;
    const ids = assets.map(function(asset) { return asset.id; });
        const broker = new window['DonnerCatalogFontBroker']({
          baseUrl: window['__donnerCatalogPackageUrl'], assets: assets,
          enabled: !!window['__donnerFirstFramePresented'],
          onResult: function(result) {
            if (brokers.get(session)?.broker !== broker) return;
            const index = ids.indexOf(result.id);
            if (index < 0) return;
            let pointer = 0;
            try {
      if (result.bytes) {
        pointer = _malloc(result.bytes.byteLength);
        if (pointer) HEAPU8.set(result.bytes, pointer);
      }
      _donner_catalog_font_complete(session, index, result.token, pointer,
                                    pointer ? result.bytes.byteLength : 0);
            } finally {
      if (pointer) _free(pointer);
            }
          }
});
const start = function() {
  broker.start();
};
brokers.set(session, ({broker : broker, ids : ids, start : start}));
if (!window['__donnerFirstFramePresented']) {
  window.addEventListener('donner:first-frame-presented', start, ({once : true}));
}
},
      session, ownedManifest);
// clang-format on
return session;
}

void RequestCatalogFont(uint32_t session, std::string_view contentId, uint64_t requestToken,
                        int priority, bool explicitRetry) {
  const auto assets = svg::CatalogFontAssets();
  const auto found = std::find_if(assets.begin(), assets.end(),
                                  [&](const auto& asset) { return asset.contentId == contentId; });
  if (!session || found == assets.end()) {
    return;
  }
  const size_t index = static_cast<size_t>(found - assets.begin());
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const record = window['__donnerCatalogBrokers'] ?.get($0);
        const accepted = record && ($4 ? record.broker.retry(record.ids[$1], $2)
                                       : record.broker.request(record.ids[$1], $2, $3));
        if (!accepted) {
          _donner_catalog_font_complete($0, $1, $2, 0, 0);
        }
      },
      session, index, static_cast<double>(requestToken), priority, explicitRetry ? 1 : 0);
  // clang-format on
}

void UninstallCatalogFonts(uint32_t session) {
  if (!session) {
    return;
  }
  {
    auto& sessions = FontSessions();
    std::lock_guard lock(sessions.mutex);
    sessions.stores.erase(session);
  }
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const brokers = window['__donnerCatalogBrokers'];
        const record = brokers ?.get($0);
        brokers                ?.delete($0);
        if (record) {
          window.removeEventListener('donner:first-frame-presented', record.start);
          record.broker.close();
        }
      },
      session);
  // clang-format on
}

}  // namespace donner::editor::whole_app_worker

#endif  // DONNER_EDITOR_WHOLE_APP_WORKER
