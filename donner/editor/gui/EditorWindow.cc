#include "donner/editor/gui/EditorWindow.h"

#include <algorithm>
#include <atomic>

#include "donner/base/MemoryAttribution.h"
#include "donner/base/Utils.h"
// The browser tier is Geode-only, so `__EMSCRIPTEN__` always implies `DONNER_EDITOR_WGPU`.
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>

#include "GLFW/emscripten_glfw3.h"
#include "donner/editor/WholeAppWorkerBridge.h"
#include "donner/gpu/browser/BrowserGpuOwner.h"
#elif defined(DONNER_EDITOR_WGPU)
#if defined(__APPLE__)
#include "donner/editor/gui/EditorMetalLayer.h"
#endif
#if defined(__linux__)
#include <vulkan/vulkan.h>
#endif

extern "C" {
#include "GLFW/glfw3.h"
}
#else
#include <glad/glad.h>
// glad must be included before GLFW so it takes precedence.
#include <GLFW/glfw3.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/editor/EditorTheme.h"
#include "donner/editor/ImGuiBackendIncludes.h"
#include "donner/editor/TracyWrapper.h"
// `hasQueuedInputEvents` reads the context's pending-input queue on every
// platform, so this is no longer an Emscripten-only dependency.
#include "donner/editor/ImGuiInternalIncludes.h"
#ifdef DONNER_EDITOR_WGPU
// The UI is drawn through the runtime on every tier that defines DONNER_EDITOR_WGPU, including
// the browser one, so these are not part of the desktop-only block above.
#include "donner/editor/gui/ImGuiRuntimeRenderer.h"
#include "donner/editor/gui/UiTextureRegistration.h"
#include "donner/editor/gui/UiTextureRegistry.h"
#include "donner/gpu/CommandEncoder.h"
#include "donner/gpu/DeviceLost.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/geode/GeodeGpuWait.h"
#ifdef __EMSCRIPTEN__
#include "donner/svg/renderer/geode/GeodeBrowserRoot.h"
#else
#include "donner/svg/renderer/geode/GeodeNativeRoot.h"
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
#include "donner/gpu/vulkan/VulkanDevice.h"
#endif
#endif
#endif

namespace donner::editor::gui {

namespace {

double ElapsedMs(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
      .count();
}

#ifdef DONNER_EDITOR_WGPU
struct SubmissionFenceCommit {
  gpu::Device& device;
  internal::PresentationSubmissionQueue& queue;
  std::uint64_t beforeSerial;
  internal::PresentationSubmissionQueue::Fence stamp;
  bool& fullFramePresented;
  ~SubmissionFenceCommit() {
    if (device.lastSubmittedSerial() > beforeSerial) {
      stamp.serial = device.lastSubmittedSerial();
      stamp.inputRepresented &= fullFramePresented;
      stamp.fullFramePresented = fullFramePresented;
      queue.submitted(stamp);
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
      if (fullFramePresented) {
        whole_app_worker::RequestPresentationProgress();
      }
#endif
    }
  }
};
#endif

void GlfwErrorCallback(int error, const char* description) {
  // macOS: reading the clipboard when it holds no UTF-8 string (empty, or
  // non-text content like an image) makes Cocoa's `glfwGetClipboardString` fail
  // with a benign "Failed to retrieve string from pasteboard". ImGui polls the
  // clipboard, so this would otherwise spam the console every frame. Drop it.
  if (description != nullptr &&
      std::string_view(description).find("retrieve string from pasteboard") !=
          std::string_view::npos) {
    return;
  }
#ifdef __EMSCRIPTEN__
  // emscripten-glfw surfaces benign shim-limitation messages through the
  // error callback with a `[Warning]` prefix - e.g. ImGui's backend calls
  // `glfwSetWindowAttrib(GLFW_MOUSE_PASSTHROUGH)` every frame, which the
  // shim can't honor. Drop those so the console only shows real errors.
  if (description != nullptr && std::string_view(description).substr(0, 9) == "[Warning]") {
    return;
  }
#endif
  std::fprintf(stderr, "GLFW error %d: %s\n", error, description);
}

unsigned gGlfwClaims = 0;
#ifndef __APPLE__
bool gGlfwQuarantined = false;
#endif
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
uint64_t gGlfwTerminationCount = 0;
#endif

bool InitializeGlfw() {
  if (glfwInit() == GLFW_FALSE) {
    return false;
  }
  ++gGlfwClaims;
#ifdef __APPLE__
  // Cocoa defers some NSWindow destruction onto AppKit queues. Repeated glfwTerminate/glfwInit
  // cycles can release those objects after the next window is already live, which races teardown
  // and has produced object_cxxDestructFromClass crashes in window-heavy test processes. Keep the
  // process-wide GLFW runtime alive until exit; individual EditorWindow instances still destroy
  // their own windows synchronously.
  static const bool registeredTermination = [] {
    std::atexit([] { glfwTerminate(); });
    return true;
  }();
  (void)registeredTermination;
#endif
  return true;
}

void TerminateGlfw() {
  if (gGlfwClaims == 0) {
    return;
  }
  --gGlfwClaims;
#ifndef __APPLE__
  if (gGlfwClaims == 0 && !gGlfwQuarantined) {
    glfwTerminate();
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
    ++gGlfwTerminationCount;
#endif
  }
#endif
}

#if defined(__linux__) && defined(DONNER_EDITOR_WGPU)
struct RetainedVulkanWindow {
  RetainedVulkanWindow* next = nullptr;
  GLFWwindow* window = nullptr;
  uint64_t surfaceHandle = 0;
  std::shared_ptr<gpu::vulkan::VulkanSharedRoot> root;
  std::shared_ptr<gpu::vulkan::VulkanSurfaceRetirement> retirement;
};

RetainedVulkanWindow* gRetainedVulkanWindows = nullptr;

void QuarantineVulkanWindow(
    std::unique_ptr<RetainedVulkanWindow> capsule, GLFWwindow* window, uint64_t surfaceHandle,
    std::shared_ptr<gpu::vulkan::VulkanSharedRoot> root,
    std::shared_ptr<gpu::vulkan::VulkanSurfaceRetirement> retirement) noexcept {
  static_assert(std::is_nothrow_move_assignable_v<decltype(root)>);
  static_assert(std::is_nothrow_move_assignable_v<decltype(retirement)>);
  RetainedVulkanWindow* retained = capsule.release();
  retained->window = window;
  retained->surfaceHandle = surfaceHandle;
  retained->root = std::move(root);
  retained->retirement = std::move(retirement);
  retained->next = gRetainedVulkanWindows;
  gRetainedVulkanWindows = retained;
  gGlfwQuarantined = true;
}
#endif

#ifdef DONNER_EDITOR_WGPU
/// WebGPU requires texture-to-buffer rows to be 256-byte aligned.
constexpr uint32_t AlignTextureCopyBytesPerRow(uint32_t unpaddedBytesPerRow) {
  constexpr uint32_t kAlignment = 256u;
  return (unpaddedBytesPerRow + kAlignment - 1u) & ~(kAlignment - 1u);
}

gpu::TextureUsage RenderTargetUsage(bool enableReadback) {
  return enableReadback ? (gpu::TextureUsage::RenderAttachment | gpu::TextureUsage::CopySrc)
                        : gpu::TextureUsage::RenderAttachment;
}

/// The window's own frame target, for a window with no presentable surface. Allocated through the
/// runtime, so what the frame draws into is a texture of the framebuffer device either way.
/// @param device Framebuffer device to allocate on.
/// @param width Target width in device pixels. @param height Target height in device pixels.
/// @param format Format the frame is recorded for. @param usage Capabilities the frame needs.
/// @return The target, or a null handle when the allocation failed.
gpu::Texture CreateOffscreenTargetTexture(gpu::Device& device, int width, int height,
                                          gpu::TextureFormat format, gpu::TextureUsage usage) {
  gpu::Result<gpu::Texture> created = device.createTexture(gpu::TextureDescriptor{
      "EditorWindowOffscreenTarget",
      gpu::Extent2d{static_cast<uint32_t>(width), static_cast<uint32_t>(height)}, format, usage});
  if (created.hasError()) {
    return gpu::Texture();
  }
  return std::move(created).result();
}

bool SurfaceUsageSupportsReadback(gpu::TextureUsage usage) {
  return (usage & gpu::TextureUsage::CopySrc) != gpu::TextureUsage::None;
}

bool IsBgraSurfaceFormat(gpu::TextureFormat format) {
  return format == gpu::TextureFormat::BGRA8Unorm;
}

void CopyMappedSurfaceToBitmap(const uint8_t* mapped, uint32_t width, uint32_t height,
                               uint32_t bytesPerRow, gpu::TextureFormat surfaceFormat,
                               svg::RendererBitmap* readback) {
  readback->dimensions = Vector2i(static_cast<int>(width), static_cast<int>(height));
  readback->rowBytes = static_cast<size_t>(width) * 4u;
  readback->alphaType = svg::AlphaType::Premultiplied;
  readback->pixels.resize(readback->rowBytes * static_cast<size_t>(height));

  const bool isBgra = IsBgraSurfaceFormat(surfaceFormat);
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* srcRow = mapped + static_cast<size_t>(y) * bytesPerRow;
    uint8_t* dstRow = readback->pixels.data() + static_cast<size_t>(y) * readback->rowBytes;
    for (uint32_t x = 0; x < width; ++x) {
      const uint8_t src0 = srcRow[x * 4u + 0u];
      const uint8_t src1 = srcRow[x * 4u + 1u];
      const uint8_t src2 = srcRow[x * 4u + 2u];
      const uint8_t src3 = srcRow[x * 4u + 3u];
      dstRow[x * 4u + 0u] = isBgra ? src2 : src0;
      dstRow[x * 4u + 1u] = src1;
      dstRow[x * 4u + 2u] = isBgra ? src0 : src2;
      dstRow[x * 4u + 3u] = src3;
    }
  }
}

bool RecordRuntimeReadbackCopy(gpu::Device& device, const gpu::Texture& frameTarget,
                               const gpu::Buffer& buffer, uint32_t width, uint32_t height,
                               uint32_t bytesPerRow, EditorWindowFrameTiming& timing) {
  const auto readbackStart = std::chrono::steady_clock::now();
  gpu::Result<std::unique_ptr<gpu::CommandEncoder>> encoder = device.createCommandEncoder();
  if (encoder.hasError()) {
    return false;
  }
  if (encoder.result()
          ->copyTextureToBuffer(gpu::TexelCopyTextureInfo{frameTarget}, buffer,
                                gpu::TexelCopyBufferLayout{0, bytesPerRow, height},
                                gpu::Extent2d{width, height})
          .hasError()) {
    return false;
  }
  gpu::Result<gpu::CommandBuffer> commands = encoder.result()->finish();
  if (commands.hasError() || device.submit(std::move(commands).result()).hasError()) {
    return false;
  }
  timing.readbackMs += ElapsedMs(readbackStart);
  return true;
}

#endif

void ApplyInputOverride(const EditorWindowInputOverride& inputOverride) {
  ImGuiIO& io = ImGui::GetIO();
  io.DeltaTime = static_cast<float>(std::max(0.001, inputOverride.deltaSeconds));
  const float mouseX = static_cast<float>(inputOverride.mousePosition.x);
  const float mouseY = static_cast<float>(inputOverride.mousePosition.y);
  io.MousePos = ImVec2(mouseX, mouseY);
  io.AddMousePosEvent(mouseX, mouseY);
  io.AddFocusEvent(true);
  for (int i = 0;
       i < static_cast<int>(inputOverride.mouseDown.size()) && i < IM_ARRAYSIZE(io.MouseDown);
       ++i) {
    io.MouseDown[i] = inputOverride.mouseDown[i];
    io.AddMouseButtonEvent(i, inputOverride.mouseDown[i]);
  }
  io.KeyCtrl = inputOverride.keyCtrl;
  io.KeyShift = inputOverride.keyShift;
  io.KeyAlt = inputOverride.keyAlt;
  io.KeySuper = inputOverride.keySuper;
  io.AddKeyEvent(ImGuiKey_LeftCtrl, inputOverride.keyCtrl);
  io.AddKeyEvent(ImGuiKey_LeftShift, inputOverride.keyShift);
  io.AddKeyEvent(ImGuiKey_LeftAlt, inputOverride.keyAlt);
  io.AddKeyEvent(ImGuiKey_LeftSuper, inputOverride.keySuper);
  // ImGui derives io.KeyCtrl/io.KeyMods from the dedicated ImGuiMod_* reserved
  // key slots, which are distinct from ImGuiKey_LeftCtrl/etc. The real GLFW
  // backend populates them via ImGui_ImplGlfw_UpdateKeyModifiers(); mirror that
  // here so synthesized shortcuts (Ctrl+A, Ctrl+C, ...) match in headless replay.
  io.AddKeyEvent(ImGuiMod_Ctrl, inputOverride.keyCtrl);
  io.AddKeyEvent(ImGuiMod_Shift, inputOverride.keyShift);
  io.AddKeyEvent(ImGuiMod_Alt, inputOverride.keyAlt);
  io.AddKeyEvent(ImGuiMod_Super, inputOverride.keySuper);
  io.MouseWheelH = inputOverride.mouseWheelH;
  io.MouseWheel = inputOverride.mouseWheel;
  if (inputOverride.mouseWheelH != 0.0f || inputOverride.mouseWheel != 0.0f) {
    io.AddMouseWheelEvent(inputOverride.mouseWheelH, inputOverride.mouseWheel);
  }
  for (const int key : inputOverride.keyDownEvents) {
    io.AddKeyEvent(static_cast<ImGuiKey>(key), true);
  }
  for (const int key : inputOverride.keyUpEvents) {
    io.AddKeyEvent(static_cast<ImGuiKey>(key), false);
  }
  for (const std::uint32_t codepoint : inputOverride.inputCharacters) {
    io.AddInputCharacter(codepoint);
  }
}

#ifdef __EMSCRIPTEN__
// clang-format off: this body is JavaScript, including the strict equality operators.
EM_JS(int, BrowserPreferredCanvasFormatCode, (), {
  if (!navigator.gpu || typeof navigator.gpu.getPreferredCanvasFormat !== 'function') {
    return 0;
  }
  try {
    const format = navigator.gpu.getPreferredCanvasFormat();
    return format === 'bgra8unorm' ? 1 : format === 'rgba8unorm' ? 2 : 0;
  } catch (_) {
    return 0;
  }
});
// clang-format on

std::optional<gpu::TextureFormat> BrowserPreferredCanvasFormat() {
  switch (BrowserPreferredCanvasFormatCode()) {
    case 1: return gpu::TextureFormat::BGRA8Unorm;
    case 2: return gpu::TextureFormat::RGBA8Unorm;
    default: return std::nullopt;
  }
}
#endif

#ifdef __EMSCRIPTEN__
int CanvasPixelWidth() {
  return whole_app_worker::CanvasBackingWidth();
}
int CanvasPixelHeight() {
  return whole_app_worker::CanvasBackingHeight();
}
// `window` does not exist in the app pthread's JS context, so the viewport
// geometry, the loader handshake, and the readback diagnostic go through the
// whole-app bridge rather than `EM_JS`.
int CanvasCssWidth() {
  return whole_app_worker::CssWidth();
}
int CanvasCssHeight() {
  return whole_app_worker::CssHeight();
}
/// Resize callback that sizes the GLFW window from the viewport mirror, without a main-thread read.
EM_BOOL ResizeWindowFromViewportMirror(int, const EmscriptenUiEvent*, void* userData) {
  glfwSetWindowSize(static_cast<GLFWwindow*>(userData), CanvasCssWidth(), CanvasCssHeight());
  return EM_TRUE;
}
double BrowserDevicePixelRatio() {
  return whole_app_worker::DevicePixelRatio();
}
void PublishFirstPresentedFrame(int headlessDeviceCreations) {
  whole_app_worker::NotifyFirstFramePresented(headlessDeviceCreations);
}
void PublishPresentedDocumentFrame(std::uint64_t documentGeneration, std::uint64_t frameVersion,
                                   bool surfacePresented, std::uint64_t admissionSequence,
                                   std::uint64_t producerGeneration, std::uint64_t captureId,
                                   bool currentProducer) {
  whole_app_worker::PublishPresentedDocumentFrame(documentGeneration, frameVersion,
                                                  surfacePresented, admissionSequence,
                                                  producerGeneration, captureId, currentProducer);
}
// The readback diagnostic's page handshake lives in the whole-app bridge: the
// request/completed ids ride the shared-memory mirror and the stats publishes
// proxy to the main thread.
bool WgpuReadbackStatsEnabled() {
  return whole_app_worker::ReadbackStatsEnabled();
}
int PeekWgpuReadbackRequest() {
  return whole_app_worker::PeekReadbackRequest();
}
void WakeWasmEditorForPendingWgpuReadback() {
  whole_app_worker::WakeForPendingReadback();
}
void MarkWgpuReadbackCaptureStarted(int requestId) {
  whole_app_worker::MarkReadbackCaptureStarted(requestId);
}
void PublishWgpuReadbackFailure(int requestId) {
  whole_app_worker::PublishReadbackFailure(requestId);
}
void PublishWgpuReadbackStats(int renderSamples, int renderColored, int renderNonBlack,
                              int renderMaxChannel, int layerSamples, int layerColored,
                              int layerNonBlack, int layerMaxChannel, int selectionChromePixels,
                              int requestId, const int* thumbnailValues, int thumbnailCount) {
  whole_app_worker::PublishReadbackStats(renderSamples, renderColored, renderNonBlack,
                                         renderMaxChannel, layerSamples, layerColored,
                                         layerNonBlack, layerMaxChannel, selectionChromePixels,
                                         requestId, thumbnailValues, thumbnailCount);
}

double CurrentDisplayScale() {
  const int logicalWidth = CanvasCssWidth();
  const int framebufferWidth = CanvasPixelWidth();
  if (logicalWidth > 0 && framebufferWidth > 0) {
    return std::max(1.0, static_cast<double>(framebufferWidth) / static_cast<double>(logicalWidth));
  }
  return std::max(1.0, BrowserDevicePixelRatio());
}

#ifdef DONNER_EDITOR_WGPU
struct WgpuReadbackStats {
  int samples = 0;
  int coloredPixels = 0;
  int nonBlackPixels = 0;
  int maxChannel = 0;
  std::uint32_t fingerprint = 0;
  int backgroundPixels = 0;
  int glyphPixels = 0;
};

// Smoke diagnostics only need representative color/chrome coverage, not an exact image
// histogram. Sampling one pixel from each 2x2 block keeps the main thread responsive while the
// reported counts remain on the original full-resolution scale.
constexpr int kWgpuReadbackSampleStride = 2;
constexpr int kWgpuReadbackSampleWeight = kWgpuReadbackSampleStride * kWgpuReadbackSampleStride;

struct WgpuReadbackView {
  const uint8_t* pixels = nullptr;
  int width = 0;
  int height = 0;
  std::size_t rowBytes = 0;
  bool bgra = false;

  [[nodiscard]] bool empty() const {
    return pixels == nullptr || width <= 0 || height <= 0 || rowBytes == 0u;
  }
};

WgpuReadbackStats ComputeWgpuReadbackStatsForCssRegion(const WgpuReadbackView& view, double cssX,
                                                       double cssY, double cssWidth,
                                                       double cssHeight) {
  if (view.empty()) {
    return WgpuReadbackStats{};
  }

  const double displayScale = CurrentDisplayScale();
  const int x0 = std::max(0, static_cast<int>(std::floor(cssX * displayScale)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cssY * displayScale)));
  const int x1 =
      std::min(view.width, static_cast<int>(std::ceil((cssX + cssWidth) * displayScale)));
  const int y1 =
      std::min(view.height, static_cast<int>(std::ceil((cssY + cssHeight) * displayScale)));
  if (x1 <= x0 || y1 <= y0) {
    return WgpuReadbackStats{};
  }

  WgpuReadbackStats stats;
  stats.fingerprint = 2166136261u;
  for (int y = y0; y < y1; y += kWgpuReadbackSampleStride) {
    const uint8_t* row = view.pixels + static_cast<std::size_t>(y) * view.rowBytes;
    for (int x = x0; x < x1; x += kWgpuReadbackSampleStride) {
      const uint8_t* pixel = row + static_cast<std::size_t>(x) * 4u;
      const int red = view.bgra ? pixel[2] : pixel[0];
      const int green = pixel[1];
      const int blue = view.bgra ? pixel[0] : pixel[2];
      const int alpha = pixel[3];
      const int maxRgb = std::max({red, green, blue});
      const int minRgb = std::min({red, green, blue});
      const auto mixFingerprint = [&stats](int value) {
        stats.fingerprint ^= static_cast<std::uint8_t>(value);
        stats.fingerprint *= 16777619u;
      };
      mixFingerprint(red);
      mixFingerprint(green);
      mixFingerprint(blue);
      mixFingerprint(alpha);
      stats.samples += kWgpuReadbackSampleWeight;
      stats.maxChannel = std::max(stats.maxChannel, maxRgb);
      if (alpha > 0 && maxRgb > 12) {
        stats.nonBlackPixels += kWgpuReadbackSampleWeight;
      }
      if (alpha > 0 && maxRgb > 50 && maxRgb - minRgb > 20) {
        stats.coloredPixels += kWgpuReadbackSampleWeight;
      }
      const bool textStyleBackground = alpha > 200 && red >= 15 && red <= 32 && green >= 24 &&
                                       green <= 45 && blue >= 34 && blue <= 55;
      if (textStyleBackground) {
        stats.backgroundPixels += kWgpuReadbackSampleWeight;
      }
      const bool neutralLight = alpha > 200 && minRgb > 130 && maxRgb - minRgb < 35;
      const bool mintText = alpha > 200 && red > 100 && green > 170 && blue > 140 &&
                            green - red > 30 && green - blue > 10;
      if (neutralLight || mintText) {
        stats.glyphPixels += kWgpuReadbackSampleWeight;
      }
    }
  }
  return stats;
}

int CountWgpuSelectionChromePixelsForCssRegion(const WgpuReadbackView& view, double cssX,
                                               double cssY, double cssWidth, double cssHeight) {
  if (view.empty()) {
    return 0;
  }

  const double displayScale = CurrentDisplayScale();
  const int x0 = std::max(0, static_cast<int>(std::floor(cssX * displayScale)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cssY * displayScale)));
  const int x1 =
      std::min(view.width, static_cast<int>(std::ceil((cssX + cssWidth) * displayScale)));
  const int y1 =
      std::min(view.height, static_cast<int>(std::ceil((cssY + cssHeight) * displayScale)));
  int count = 0;
  for (int y = y0; y < y1; y += kWgpuReadbackSampleStride) {
    const uint8_t* row = view.pixels + static_cast<std::size_t>(y) * view.rowBytes;
    for (int x = x0; x < x1; x += kWgpuReadbackSampleStride) {
      const uint8_t* pixel = row + static_cast<std::size_t>(x) * 4u;
      const int red = view.bgra ? pixel[2] : pixel[0];
      const int green = pixel[1];
      const int blue = view.bgra ? pixel[0] : pixel[2];
      // Selection chrome is rendered into a transparent texture. Its Signal Teal pixels blend
      // toward the document color during ImGui composition, so accept both the opaque accent and
      // its lighter antialiased edge pixels. Keep the blue floor high enough to reject the green
      // sample shape used by the smoke test.
      if (red >= 10 && red <= 180 && green >= 145 && green <= 245 && blue >= 140 && blue <= 245 &&
          green >= red + 20) {
        count += kWgpuReadbackSampleWeight;
      }
    }
  }
  return count;
}

void PublishWgpuReadbackStatsForSmokeTests(const WgpuReadbackView& view, int requestId) {
  const double cssWidth = static_cast<double>(CanvasCssWidth());
  const double cssHeight = static_cast<double>(CanvasCssHeight());

  double renderPaneX = 560.0 + 20.0;
  double renderPaneWidth = cssWidth - 560.0 - 420.0 - 40.0;
  if (renderPaneWidth <= 0.0) {
    renderPaneX = cssWidth * 0.35;
    renderPaneWidth = cssWidth * 0.3;
  }

  const WgpuReadbackStats renderStats = ComputeWgpuReadbackStatsForCssRegion(
      view, renderPaneX, 80.0, renderPaneWidth, std::max(1.0, cssHeight - 220.0));
  const WgpuReadbackStats layerStats = ComputeWgpuReadbackStatsForCssRegion(
      view, cssWidth - 420.0 + 8.0, std::max(1.0, cssHeight * 0.05), 90.0,
      std::max(1.0, cssHeight * 0.42));
  const int selectionChromePixels = CountWgpuSelectionChromePixelsForCssRegion(
      view, 0.0, 100.0, std::max(1.0, cssWidth - 420.0), std::max(1.0, cssHeight - 100.0));

  constexpr double kPickerMaxContentWidth = 920.0;
  constexpr double kPickerHorizontalPadding = 32.0;
  constexpr double kGridGap = 12.0;
  constexpr double kThumbnailSlotInset = 8.0;
  constexpr double kThumbnailWidth = 104.0;
  constexpr double kThumbnailHeight = 64.0;
  constexpr double kProbeInset = 6.0;
  const double pickerContentWidth =
      std::min(kPickerMaxContentWidth, cssWidth - kPickerHorizontalPadding);
  const double pickerContentLeft = std::max(32.0, (cssWidth - pickerContentWidth) * 0.5);
  const double cardWidth = (pickerContentWidth - kGridGap * 2.0) / 3.0;
  const auto thumbnailStats = [&](int column, double rowCenter) {
    return ComputeWgpuReadbackStatsForCssRegion(
        view,
        pickerContentLeft + static_cast<double>(column) * (cardWidth + kGridGap) +
            kThumbnailSlotInset + kProbeInset,
        rowCenter - kThumbnailHeight * 0.5 + kProbeInset, kThumbnailWidth - kProbeInset * 2.0,
        kThumbnailHeight - kProbeInset * 2.0);
  };
  // One probe per sample card, laid out three across then wrapping. This must
  // track the sample catalog: a probe past the last card reads an empty slot and
  // reports a thumbnail that never rendered.
  const std::array<WgpuReadbackStats, 4> carouselStats = {
      thumbnailStats(0, 282.0),
      thumbnailStats(1, 282.0),
      thumbnailStats(2, 282.0),
      thumbnailStats(0, 390.0),
  };
  constexpr int kPublishedStatStride = 7;
  std::array<int, carouselStats.size() * kPublishedStatStride> packedCarouselStats{};
  for (std::size_t index = 0; index < carouselStats.size(); ++index) {
    const WgpuReadbackStats& stats = carouselStats[index];
    const std::size_t offset = index * kPublishedStatStride;
    packedCarouselStats[offset + 0] = stats.samples;
    packedCarouselStats[offset + 1] = stats.coloredPixels;
    packedCarouselStats[offset + 2] = stats.nonBlackPixels;
    packedCarouselStats[offset + 3] = stats.maxChannel;
    packedCarouselStats[offset + 4] = static_cast<std::int32_t>(stats.fingerprint);
    packedCarouselStats[offset + 5] = stats.backgroundPixels;
    packedCarouselStats[offset + 6] = stats.glyphPixels;
  }
  // One publication carries the thumbnails with the request they belong to.
  PublishWgpuReadbackStats(renderStats.samples, renderStats.coloredPixels,
                           renderStats.nonBlackPixels, renderStats.maxChannel, layerStats.samples,
                           layerStats.coloredPixels, layerStats.nonBlackPixels,
                           layerStats.maxChannel, selectionChromePixels, requestId,
                           packedCarouselStats.data(), static_cast<int>(carouselStats.size()));
}

void PublishWgpuReadbackStatsForSmokeTests(const svg::RendererBitmap& bitmap, int requestId = 0) {
  PublishWgpuReadbackStatsForSmokeTests(
      WgpuReadbackView{
          .pixels = bitmap.pixels.data(),
          .width = bitmap.dimensions.x,
          .height = bitmap.dimensions.y,
          .rowBytes = bitmap.rowBytes,
      },
      requestId);
}

internal::WgpuDiagnosticReadbackDecision CompleteWgpuDiagnosticReadbackAttempt(
    bool captureSucceeded, int requestId,
    const std::shared_ptr<std::atomic_uint>& consecutiveFailures) {
  const unsigned failuresBeforeAttempt =
      captureSucceeded ? consecutiveFailures->load(std::memory_order_relaxed)
                       : consecutiveFailures->fetch_add(1u, std::memory_order_relaxed);
  const internal::WgpuDiagnosticReadbackDecision decision =
      internal::WgpuDiagnosticReadbackDecisionFor(captureSucceeded, failuresBeforeAttempt);
  if (captureSucceeded || decision.completeRequest) {
    consecutiveFailures->store(0u, std::memory_order_relaxed);
  }
  if (!captureSucceeded && decision.completeRequest) {
    PublishWgpuReadbackFailure(requestId);
  }
  return decision;
}

struct AsyncSmokeReadbackSetupAttempt {
  int requestId = 0;
  bool* handedOffToMapCallback = nullptr;
  std::shared_ptr<std::atomic_bool> alive;
  std::shared_ptr<std::atomic_uint> consecutiveFailures;

  ~AsyncSmokeReadbackSetupAttempt() {
    if (requestId <= 0 || handedOffToMapCallback == nullptr || *handedOffToMapCallback ||
        !alive->load(std::memory_order_acquire)) {
      return;
    }

    const internal::WgpuDiagnosticReadbackDecision decision =
        CompleteWgpuDiagnosticReadbackAttempt(false, requestId, consecutiveFailures);
    if (internal::ShouldRecheckPendingWgpuReadbackRequestsAfterCompletion(
            alive->load(std::memory_order_acquire), decision)) {
      WakeWasmEditorForPendingWgpuReadback();
    }
  }
};

struct AsyncRuntimeSmokeReadback {
  // A deferred browser task keeps its logical device and mapped buffer alive after the frame and
  // window have released their own references. It runs on the same app thread as that device.
  std::shared_ptr<geode::GeodeDevice> context;
  gpu::Buffer buffer;
  gpu::BufferMapping mapping;
  uint64_t size = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t bytesPerRow = 0;
  gpu::TextureFormat surfaceFormat = gpu::TextureFormat::BGRA8Unorm;
  std::chrono::steady_clock::time_point deadline;
  int requestId = 0;
  std::shared_ptr<std::atomic_bool> inFlight;
  std::shared_ptr<std::atomic_bool> alive;
  std::shared_ptr<std::atomic_uint> consecutiveFailures;
};

void CompleteAsyncRuntimeSmokeReadback(void* userdata) {
  std::unique_ptr<AsyncRuntimeSmokeReadback> state(
      static_cast<AsyncRuntimeSmokeReadback*>(userdata));
  gpu::Device& device = state->context->runtimeDevice();
  bool captureSucceeded = false;
  if (state->alive->load(std::memory_order_acquire)) {
    gpu::Result<gpu::MapSliceReport> polled = device.pollMapping(state->mapping);
    if (polled.hasResult() && polled.result().state == gpu::MapSliceState::Pending &&
        std::chrono::steady_clock::now() < state->deadline) {
      emscripten_async_call(CompleteAsyncRuntimeSmokeReadback, state.release(), 1);
      return;
    }
    if (polled.hasResult() && polled.result().state == gpu::MapSliceState::Ready &&
        state->alive->load(std::memory_order_acquire)) {
      gpu::Result<std::span<const uint8_t>> mapped = device.mappedBytes(state->mapping);
      if (mapped.hasResult() && mapped.result().size() >= state->size) {
        PublishWgpuReadbackStatsForSmokeTests(
            WgpuReadbackView{
                .pixels = mapped.result().data(),
                .width = static_cast<int>(state->width),
                .height = static_cast<int>(state->height),
                .rowBytes = state->bytesPerRow,
                .bgra = IsBgraSurfaceFormat(state->surfaceFormat),
            },
            state->requestId);
        captureSucceeded = true;
      }
    }
  }
  (void)device.unmapBuffer(std::move(state->mapping));
  internal::WgpuDiagnosticReadbackDecision decision;
  if (state->alive->load(std::memory_order_acquire)) {
    decision = CompleteWgpuDiagnosticReadbackAttempt(captureSucceeded, state->requestId,
                                                     state->consecutiveFailures);
  }
  state->inFlight->store(false, std::memory_order_release);
  if (internal::ShouldRecheckPendingWgpuReadbackRequestsAfterCompletion(
          state->alive->load(std::memory_order_acquire), decision)) {
    WakeWasmEditorForPendingWgpuReadback();
  }
}

bool StartAsyncRuntimeSmokeReadback(const std::shared_ptr<geode::GeodeDevice>& context,
                                    const gpu::Texture& target, uint32_t width, uint32_t height,
                                    gpu::TextureFormat surfaceFormat,
                                    std::chrono::milliseconds budget, int requestId,
                                    const std::shared_ptr<std::atomic_bool>& inFlight,
                                    const std::shared_ptr<std::atomic_bool>& alive,
                                    const std::shared_ptr<std::atomic_uint>& consecutiveFailures,
                                    EditorWindowFrameTiming& timing) {
  if (context == nullptr || !target.isValid() || width == 0 || height == 0 ||
      width > (std::numeric_limits<uint32_t>::max() - 255u) / 4u) {
    return false;
  }
  gpu::Device& device = context->runtimeDevice();
  const uint32_t bytesPerRow = AlignTextureCopyBytesPerRow(width * 4u);
  const uint64_t size = static_cast<uint64_t>(bytesPerRow) * static_cast<uint64_t>(height);
  gpu::Result<gpu::Buffer> buffer = device.createBuffer(gpu::BufferDescriptor{
      "EditorWindowSurfaceReadback", size, gpu::BufferUsage::CopyDst | gpu::BufferUsage::MapRead});
  if (buffer.hasError() || !RecordRuntimeReadbackCopy(device, target, buffer.result(), width,
                                                      height, bytesPerRow, timing)) {
    return false;
  }
  gpu::Result<gpu::BufferMapping> mapping =
      device.mapBufferAsync(buffer.result(), gpu::MapMode::Read, 0, size);
  if (mapping.hasError()) {
    return false;
  }
  auto state = std::make_unique<AsyncRuntimeSmokeReadback>(AsyncRuntimeSmokeReadback{
      .context = context,
      .buffer = std::move(buffer).result(),
      .mapping = std::move(mapping).result(),
      .size = size,
      .width = width,
      .height = height,
      .bytesPerRow = bytesPerRow,
      .surfaceFormat = surfaceFormat,
      .deadline = std::chrono::steady_clock::now() + budget,
      .requestId = requestId,
      .inFlight = inFlight,
      .alive = alive,
      .consecutiveFailures = consecutiveFailures,
  });
  inFlight->store(true, std::memory_order_release);
  MarkWgpuReadbackCaptureStarted(requestId);
  emscripten_async_call(CompleteAsyncRuntimeSmokeReadback, state.release(), 0);
  return true;
}

bool StartRequestedSmokeReadback(bool requested, bool canReadBack,
                                 const std::shared_ptr<geode::GeodeDevice>& context,
                                 const gpu::Texture& target, uint32_t width, uint32_t height,
                                 gpu::TextureFormat format, std::chrono::milliseconds budget,
                                 int requestId, const std::shared_ptr<std::atomic_bool>& inFlight,
                                 const std::shared_ptr<std::atomic_bool>& alive,
                                 const std::shared_ptr<std::atomic_uint>& consecutiveFailures,
                                 EditorWindowFrameTiming& timing) {
  if (!requested || !canReadBack) {
    return false;
  }
  return StartAsyncRuntimeSmokeReadback(context, target, width, height, format, budget, requestId,
                                        inFlight, alive, consecutiveFailures, timing);
}
#endif
#endif

}  // namespace

UiScaleConfig ComputeUiScaleConfig(int logicalWindowWidth, int framebufferWidth,
                                   double contentScaleX) {
  UiScaleConfig config;
  if (logicalWindowWidth > 0 && framebufferWidth > 0) {
    config.displayScale =
        static_cast<double>(framebufferWidth) / static_cast<double>(logicalWindowWidth);
  } else {
    config.displayScale = contentScaleX;
  }

  if (config.displayScale < 1.0) {
    config.displayScale = 1.0;
  }

  return config;
}

#ifdef DONNER_EDITOR_WGPU
namespace internal {

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
bool AcquireGlfwRuntimeForTesting() {
  return InitializeGlfw();
}

void ReleaseGlfwRuntimeForTesting() {
  TerminateGlfw();
}

uint64_t GlfwTerminationCountForTesting() {
  return gGlfwTerminationCount;
}
#endif

/// How this platform's editor window wants its alpha channel composited with what is behind it.
constexpr gpu::SurfaceAlphaMode kPreferredAlphaMode =
#ifdef __EMSCRIPTEN__
    gpu::SurfaceAlphaMode::Premultiplied;
#else
    gpu::SurfaceAlphaMode::Opaque;
#endif

gpu::SurfaceAlphaMode ChooseSurfaceAlphaMode(const std::vector<gpu::SurfaceAlphaMode>& modes,
                                             gpu::SurfaceAlphaMode preferred) {
  if (std::find(modes.begin(), modes.end(), preferred) != modes.end()) {
    return preferred;
  }
  return modes.empty() ? gpu::SurfaceAlphaMode::Opaque : modes.front();
}

RuntimePresentationSurface::~RuntimePresentationSurface() {
  release();
}

RuntimePresentationSurface::RuntimePresentationSurface(gpu::TextureFormat format,
                                                       bool enableReadback)
    : format_(format), readback_(enableReadback) {
  native_.kind = gpu::NativeSurfaceKind::CanvasSelector;
  native_.selector = RcString("#canvas");
}

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
void RuntimePresentationSurface::attachNativeVulkanSurface(uint64_t surfaceHandle,
                                                           gpu::TextureFormat format,
                                                           bool enableReadback) {
  native_.kind = gpu::NativeSurfaceKind::EmbedderSurface;
  native_.window = surfaceHandle;
  format_ = format;
  readback_ = enableReadback;
}
#endif

#ifndef __EMSCRIPTEN__
bool RuntimePresentationSurface::attachToWindow(GLFWwindow* window) {
#ifdef __APPLE__
  native_.kind = gpu::NativeSurfaceKind::MetalLayer;
  native_.display = AttachMetalLayerToGlfwWindow(window);
  return native_.display != nullptr;
#else
  (void)window;
  return false;
#endif
}

bool RuntimePresentationSurface::chooseConfiguration(bool enableReadback) {
#ifdef __APPLE__
  readback_ = enableReadback;
  format_ = gpu::TextureFormat::BGRA8Unorm;
  return true;
#else
  (void)enableReadback;
  return false;
#endif
}
#endif

bool RuntimePresentationSurface::attachToDevice(geode::GeodeDevice& device) {
  return attachToRuntime(device.runtimeDevice(), native_, format_, readback_);
}

bool RuntimePresentationSurface::attachToRuntime(gpu::Device& device,
                                                 gpu::NativeSurfaceHandle native,
                                                 gpu::TextureFormat format, bool enableReadback) {
  device_ = &device;
  native_ = std::move(native);
  format_ = format;
  readback_ = enableReadback;

  gpu::SurfaceDescriptor descriptor;
  descriptor.label = "EditorWindowSurface";
  descriptor.native = native_;
  gpu::Result<gpu::Surface> created = device_->createSurface(descriptor);
  if (created.hasError()) {
    std::fprintf(stderr, "EditorWindow: could not create a surface: %s\n",
                 created.error().toString().c_str());
    return false;
  }
  surface_ = std::move(created).result();

  gpu::Result<gpu::SurfaceCapabilities> capabilities = device_->surfaceCapabilities(surface_);
  if (capabilities.hasError()) {
    std::fprintf(stderr, "EditorWindow: could not read surface capabilities: %s\n",
                 capabilities.error().toString().c_str());
    return false;
  }
  return applyCapabilities(capabilities.result());
}

bool RuntimePresentationSurface::configure(int width, int height) {
  // A frame acquired under the previous configuration describes a surface that no longer exists
  // in that shape, and the platform holds exactly one of them, so it goes back before a new
  // configuration is asked for. Handing it back here rather than leaving it to the reconfigure is
  // what leaves nothing held when the configuration is refused as well, so the frame after a
  // refusal is still the one frame the platform has to give rather than a second one.
  abandon();

  gpu::SurfaceConfiguration configuration;
  configuration.format = format_;
  configuration.usage = configuredUsage();
  configuration.size = gpu::Extent2d{static_cast<uint32_t>(width), static_cast<uint32_t>(height)};
  configuration.presentMode = gpu::PresentMode::Fifo;
  configuration.alphaMode = alphaMode_;
  if (gpu::Status status = device_->configureSurface(surface_, configuration); status.hasError()) {
    std::fprintf(stderr, "EditorWindow: could not configure the surface: %s\n",
                 status.error().toString().c_str());
    return false;
  }
  return true;
}

AcquiredFrame RuntimePresentationSurface::acquire() {
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
  if (forceSurfaceLossOnNextAcquireForTesting_) {
    forceSurfaceLossOnNextAcquireForTesting_ = false;
    return AcquiredFrame{gpu::Texture(), gpu::SurfaceStatus::Lost};
  }
#endif
  gpu::Result<gpu::SurfaceTexture> acquired = device_->acquireCurrentTexture(surface_);
  if (acquired.hasError()) {
    // The runtime refused the acquire outright rather than reporting on the surface, so it is
    // this surface that cannot serve the frame - it was never configured, or it is still holding
    // one it was not asked to give back - and none of that says the device is gone. Reported the
    // way a lost surface is, so the window spends one bounded rebuild on it and keeps rendering
    // instead of giving the device up for good.
    std::fprintf(stderr, "EditorWindow: could not acquire a frame: %s\n",
                 acquired.error().toString().c_str());
    return AcquiredFrame{gpu::Texture(), gpu::SurfaceStatus::Lost};
  }

  gpu::SurfaceTexture frame = std::move(acquired).result();
  hasAcquiredFrame_ = frame.texture.isValid();
  return AcquiredFrame{std::move(frame.texture), frame.status};
}

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
void RuntimePresentationSurface::forceSurfaceLossForTesting() {
  forceSurfaceLossOnNextAcquireForTesting_ = true;
}
#endif

bool RuntimePresentationSurface::present() {
  if (!hasAcquiredFrame_) {
    return false;
  }
  hasAcquiredFrame_ = false;
  gpu::Result<gpu::SurfaceStatus> presented = device_->presentSurface(surface_);
  if (presented.hasError()) {
    std::fprintf(stderr, "EditorWindow: could not present the frame: %s\n",
                 presented.error().toString().c_str());
    return false;
  }
  return presented.result() == gpu::SurfaceStatus::Success;
}

void RuntimePresentationSurface::abandon() {
  if (!hasAcquiredFrame_) {
    return;
  }
  hasAcquiredFrame_ = false;
  (void)device_->abandonCurrentTexture(surface_);
}

void RuntimePresentationSurface::shutdown() {
  release();
}

gpu::TextureFormat RuntimePresentationSurface::format() const {
  return format_;
}

gpu::TextureUsage RuntimePresentationSurface::usage() const {
  return configuredUsage();
}

bool RuntimePresentationSurface::premultipliedAlpha() const {
  return alphaMode_ == gpu::SurfaceAlphaMode::Premultiplied;
}

bool RuntimePresentationSurface::applyCapabilities(const gpu::SurfaceCapabilities& capabilities) {
  if (std::find(capabilities.formats.begin(), capabilities.formats.end(), format_) ==
      capabilities.formats.end()) {
    std::fprintf(stderr,
                 "EditorWindow: the window surface does not present the format the editor's "
                 "pipelines were compiled for\n");
    return false;
  }
  if (readback_ && (capabilities.usages & gpu::TextureUsage::CopySrc) == gpu::TextureUsage::None) {
    // A frame that cannot be copied out of is still a frame worth showing, so the readback is
    // dropped rather than the whole surface refused.
    readback_ = false;
  }
  alphaMode_ = ChooseSurfaceAlphaMode(capabilities.alphaModes, kPreferredAlphaMode);
  return true;
}

gpu::TextureUsage RuntimePresentationSurface::configuredUsage() const {
  return RenderTargetUsage(readback_);
}

void RuntimePresentationSurface::release() {
  if (device_ != nullptr) {
    abandon();
    if (surface_.isValid()) {
      (void)device_->destroySurface(std::move(surface_));
    }
    device_ = nullptr;
  }
  native_ = gpu::NativeSurfaceHandle{};
}

/// Builds the presentation surface this window presents through.
#ifndef __EMSCRIPTEN__
std::unique_ptr<PresentationSurface> CreateEditorPresentationSurface() {
  return std::make_unique<RuntimePresentationSurface>();
}
#endif

#ifdef __EMSCRIPTEN__
std::unique_ptr<PresentationSurface> CreateEditorBrowserCanvasSurface(gpu::TextureFormat format,
                                                                      bool enableReadback) {
  return std::make_unique<RuntimePresentationSurface>(format, enableReadback);
}
#endif

/**
 * Builds the surface \p window presents through, and readies \p selection for it.
 *
 * A Metal layer presents from any Metal device the system reports and belongs to no instance, so
 * Apple attaches it before native root selection. Native Vulkan instead selects against the
 * actual GLFW VkSurfaceKHR before opening a logical device.
 *
 * @param window Window whose platform object frames are presented to.
 * @param presentation Receives the surface; must outlive the selection.
 * @param attachFailed Set when the window's platform object could not be obtained.
 */
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
void PrepareSurfaceForSelection(GLFWwindow* window,
                                std::unique_ptr<PresentationSurface>& presentation,
                                bool& attachFailed) {
  presentation = CreateEditorPresentationSurface();
  attachFailed = !presentation->attachToWindow(window);
}
#endif

/// Follows the window with a new configuration and acquires again, which is the operation a
/// resize already performs, so a configuration that has drifted out of date costs a
/// reconfiguration rather than a dropped frame.
///
/// @param surface Surface to reconfigure.
/// @param sizePx Framebuffer extent in pixels.
/// @param configuredPx Extent the surface is configured for; cleared first so a refused
///   configuration is tried again on the next frame, and set once one is accepted.
AcquiredFrame FollowWindowAndReacquire(PresentationSurface& surface, Vector2i sizePx,
                                       Vector2i& configuredPx) {
  surface.abandon();
  configuredPx = Vector2i::Zero();
  if (!surface.configure(sizePx.x, sizePx.y)) {
    std::fprintf(stderr, "EditorWindow: could not follow the window to %dx%d; dropping the frame\n",
                 sizePx.x, sizePx.y);
    return AcquiredFrame{gpu::Texture(), gpu::SurfaceStatus::Outdated};
  }
  configuredPx = sizePx;
  return surface.acquire();
}

/// Replaces a lost or missing surface with one built from the window, and acquires from it.
/// Reports loss when no replacement can be built, leaving \p surface clear for a later retry.
///
/// @param surface Surface to replace, or null after an earlier failed rebuild; set to the
///   replacement when there is one.
/// @param sizePx Framebuffer extent in pixels.
/// @param configuredPx Extent the surface is configured for.
/// @param rebuild Builds the replacement, already configured for \p sizePx.
AcquiredFrame RebuildAndReacquire(
    std::unique_ptr<PresentationSurface>& surface, Vector2i sizePx, Vector2i& configuredPx,
    const std::function<std::unique_ptr<PresentationSurface>()>& rebuild) {
  // Give up the old surface before building a replacement, so the window never has two
  // surfaces on the same platform object at once. A later frame may arrive with none left.
  if (surface != nullptr) {
    surface->abandon();
    surface->shutdown();
  }
  surface = rebuild ? rebuild() : nullptr;
  if (surface == nullptr) {
    std::fprintf(stderr,
                 "EditorWindow: the presentation surface was lost and could not be rebuilt from "
                 "the window; this frame cannot be presented\n");
    configuredPx = Vector2i::Zero();
    return AcquiredFrame{gpu::Texture(), gpu::SurfaceStatus::Lost};
  }
  configuredPx = sizePx;
  return surface->acquire();
}

/// Acquires a visible frame, making at most one attempt to replace a missing or lost surface.
AcquiredFrame AcquireOrRecoverSurfaceFrame(
    std::unique_ptr<PresentationSurface>& surface, Vector2i sizePx, Vector2i& configuredPx,
    const std::function<std::unique_ptr<PresentationSurface>()>& rebuild) {
  const bool rebuiltMissingSurface = surface == nullptr;
  AcquiredFrame frame = rebuiltMissingSurface
                            ? RebuildAndReacquire(surface, sizePx, configuredPx, rebuild)
                            : surface->acquire();
  switch (SurfaceFrameActionFor(frame.status)) {
    case SurfaceFrameAction::ReconfigureAndRetry:
      return FollowWindowAndReacquire(*surface, sizePx, configuredPx);
    case SurfaceFrameAction::Release:
      // A lost device cannot be rebuilt here. A missing surface was already rebuilt once.
      if (frame.status == gpu::SurfaceStatus::Lost && !rebuiltMissingSurface) {
        return RebuildAndReacquire(surface, sizePx, configuredPx, rebuild);
      }
      break;
    case SurfaceFrameAction::Draw:
    case SurfaceFrameAction::Skip: break;
  }
  return frame;
}

/// Abandons a frame that cannot be drawn, releasing a terminal surface when necessary.
void AbandonUnpresentableFrame(std::unique_ptr<PresentationSurface>& surface,
                               Vector2i& configuredPx, PresentationFrameOutcome& outcome) {
  if (surface == nullptr) {
    // The rebuild already gave the surface up; there is nothing left to abandon or release.
    outcome.released = true;
    return;
  }
  surface->abandon();
  if (SurfaceFrameActionFor(outcome.status) != SurfaceFrameAction::Release) {
    return;
  }
  std::fprintf(stderr, "EditorWindow: the presentation surface can serve no further frames\n");
  outcome.markDeviceLost = outcome.status == gpu::SurfaceStatus::DeviceLost;
  surface->shutdown();
  surface.reset();
  configuredPx = Vector2i::Zero();
  outcome.released = true;
}

PresentationFrameOutcome AcquirePresentationFrame(
    std::unique_ptr<PresentationSurface>& surface, Vector2i sizePx, Vector2i& configuredPx,
    const std::function<std::unique_ptr<PresentationSurface>()>& rebuild) {
  PresentationFrameOutcome outcome;
  if (sizePx.x <= 0 || sizePx.y <= 0) {
    // A minimized window has no texels to present; the next non-empty extent acquires normally.
    return outcome;
  }

  const auto acquireStart = std::chrono::steady_clock::now();
  AcquiredFrame frame = AcquireOrRecoverSurfaceFrame(surface, sizePx, configuredPx, rebuild);
  outcome.acquireMs = ElapsedMs(acquireStart);
  if (outcome.acquireMs > 250.0) {
    std::fprintf(stderr, "[Editor/WGPU] surface acquire took %.1fms (status=%d, size=%dx%d)\n",
                 outcome.acquireMs, static_cast<int>(frame.status), sizePx.x, sizePx.y);
  }

  outcome.status = frame.status;
  if (SurfaceFrameActionFor(frame.status) == SurfaceFrameAction::Draw && frame.texture.isValid()) {
    outcome.texture = std::move(frame.texture);
  } else {
    AbandonUnpresentableFrame(surface, configuredPx, outcome);
  }
  return outcome;
}

/// Presents a complete frame explicitly and abandons the acquisition on every early exit.
class SurfacePresentGuard {
public:
  /// @param surface Surface holding this frame, or null when there is nothing to present.
  explicit SurfacePresentGuard(PresentationSurface* surface) : surface_(surface) {}
  ~SurfacePresentGuard() {
    if (surface_ != nullptr) {
      surface_->abandon();
    }
  }

  SurfacePresentGuard(const SurfacePresentGuard&) = delete;
  SurfacePresentGuard& operator=(const SurfacePresentGuard&) = delete;

  /// Presents the frame in flight, once.
  bool present() {
    if (surface_ == nullptr) {
      return true;
    }
    const bool presented = surface_->present();
    surface_ = nullptr;
    return presented;
  }

private:
  PresentationSurface* surface_ = nullptr;
};

}  // namespace internal
#endif  // DONNER_EDITOR_WGPU

#ifdef DONNER_EDITOR_WGPU
/// Creates the UI renderer for \p device and uploads \p fonts into it, or returns null after
/// reporting why. Kept out of the window's constructor so the constructor's shape is unchanged.
/// @param device Device the renderer draws through.
/// @param registry Registry the renderer resolves draw commands against.
/// @param surfaceFormat Surface format the pipelines must target.
/// @param fonts Font atlas uploaded and registered as the UI's font texture.
std::unique_ptr<ImGuiRuntimeRenderer> CreateUiRenderer(gpu::Device& device,
                                                       UiTextureRegistry& registry,
                                                       gpu::TextureFormat surfaceFormat,
                                                       ImFontAtlas& fonts) {
  gpu::Result<std::unique_ptr<ImGuiRuntimeRenderer>> renderer =
      ImGuiRuntimeRenderer::Create(device, registry, surfaceFormat);
  if (renderer.hasError()) {
    std::fprintf(stderr, "EditorWindow: UI renderer creation failed: %s\n",
                 renderer.error().toString().c_str());
    return nullptr;
  }
  std::unique_ptr<ImGuiRuntimeRenderer> created = std::move(renderer).result();
  created->install();
  if (const gpu::Status uploaded = created->buildFontAtlas(fonts); uploaded.hasError()) {
    std::fprintf(stderr, "EditorWindow: UI font atlas upload failed: %s\n",
                 uploaded.error().toString().c_str());
    // Abandoning it while still published would leave both texture producers resolving
    // registrations through a destroyed renderer.
    created->uninstall();
    return nullptr;
  }
  return created;
}

/// Starts one UI frame: releases the registrations whose retirement frames have passed, and
/// rebuilds the font atlas when the UI layer invalidated it, which is the point the renderer
/// backend previously rebuilt its font texture.
/// @param registry Registry whose frame is advanced, or null before one exists.
/// @param renderer Renderer owning the font atlas, or null before one exists.
void BeginUiFrame(UiTextureRegistry* registry, ImGuiRuntimeRenderer* renderer) {
  if (renderer == nullptr) {
    return;
  }
  // Advancing through the renderer releases the registrations whose retirement frames have passed
  // and drops the bind group cached for each, so neither outlives the other.
  renderer->advanceFrame();
  if (ImGui::GetIO().Fonts->IsBuilt() && ImGui::GetIO().Fonts->TexID != 0u) {
    return;
  }
  if (const gpu::Status rebuilt = renderer->buildFontAtlas(*ImGui::GetIO().Fonts);
      rebuilt.hasError()) {
    std::fprintf(stderr, "EditorWindow: UI font atlas rebuild failed: %s\n",
                 rebuilt.error().toString().c_str());
  }
}

/// Clears \p target to \p clearColor as a submission of its own, so what the frame draws next
/// lands on the window's clear color rather than on whatever the target held.
/// @param device Device \p target belongs to.
/// @param target Frame's color target, a live texture of \p device.
/// @param clearColor Color the target is cleared to.
/// @return Whether the clear was submitted.
bool ClearFrameTarget(gpu::Device& device, const gpu::Texture& target,
                      const std::array<double, 4>& clearColor) {
  gpu::Result<gpu::TextureView> view =
      device.createTextureView(target, gpu::TextureViewDescriptor{"editorFrameClear"});
  if (view.hasError()) {
    return false;
  }
  gpu::Result<std::unique_ptr<gpu::CommandEncoder>> encoder = device.createCommandEncoder();
  if (encoder.hasError()) {
    return false;
  }
  gpu::Result<gpu::RenderPassEncoder*> pass =
      encoder.result()->beginRenderPass(gpu::RenderPassDescriptor{
          "editorFrameClear",
          {{view.result(), gpu::LoadOp::Clear, gpu::StoreOp::Store, clearColor}}});
  if (pass.hasError() || pass.result()->end().hasError()) {
    return false;
  }
  gpu::Result<gpu::CommandBuffer> commands = encoder.result()->finish();
  if (commands.hasError()) {
    return false;
  }
  return device.submit(std::move(commands).result()).hasResult();
}

/// Records and submits one frame of UI draw data into \p target through the runtime.
/// @param device Device the frame is recorded on.
/// @param renderer Renderer recording the draw data.
/// @param target Frame's color target, a live texture of \p device.
/// @param targetSize Target extent in device pixels.
/// @param loadExisting Whether the target already holds content that must be preserved.
/// @param clearColor Color the target is cleared to when it does not.
bool RenderUiDrawData(gpu::Device& device, ImGuiRuntimeRenderer& renderer,
                      const gpu::Texture& target, const gpu::Extent2d& targetSize,
                      bool loadExisting, const std::array<double, 4>& clearColor) {
  gpu::Result<gpu::TextureDescriptor> descriptor = device.textureDescriptor(target);
  if (descriptor.hasError()) {
    return false;
  }
  // The scissor is clamped to this extent, so it must be the device's record of the attachment
  // rather than a separately computed size: clamping against a larger one would let a rectangle
  // past the edge.
  const gpu::Extent2d attachmentSize = descriptor.result().size;
  if (attachmentSize.width != targetSize.width || attachmentSize.height != targetSize.height) {
    std::fprintf(stderr, "EditorWindow: frame target is %ux%u but the frame reported %ux%u\n",
                 attachmentSize.width, attachmentSize.height, targetSize.width, targetSize.height);
  }
  gpu::Result<gpu::TextureView> runtimeView =
      device.createTextureView(target, gpu::TextureViewDescriptor{"editorFrame"});
  if (runtimeView.hasError()) {
    return false;
  }
  gpu::Result<std::unique_ptr<gpu::CommandEncoder>> encoder = device.createCommandEncoder();
  if (encoder.hasError()) {
    return false;
  }
  gpu::Result<gpu::RenderPassEncoder*> pass =
      encoder.result()->beginRenderPass(gpu::RenderPassDescriptor{
          "editorUi",
          {{runtimeView.result(), loadExisting ? gpu::LoadOp::Load : gpu::LoadOp::Clear,
            gpu::StoreOp::Store, clearColor}}});
  if (pass.hasError()) {
    return false;
  }
  const gpu::Status drawn = renderer.render(*ImGui::GetDrawData(), *pass.result(), attachmentSize);
  if (drawn.hasError()) {
    std::fprintf(stderr, "EditorWindow: UI draw failed: %s\n", drawn.error().toString().c_str());
  }
  if (pass.result()->end().hasError()) {
    return false;
  }
  gpu::Result<gpu::CommandBuffer> commands = encoder.result()->finish();
  if (commands.hasError()) {
    return false;
  }
  return device.submit(std::move(commands).result()).hasResult();
}

struct EditorWindow::WgpuState {
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
  std::unique_ptr<RetainedVulkanWindow> nativeQuarantineCapsule;
  std::shared_ptr<gpu::vulkan::VulkanSharedRoot> nativeVulkanRoot;
  std::shared_ptr<gpu::vulkan::VulkanSurfaceRetirement> nativeVulkanRetirement;
  uint64_t nativeVulkanSurface = 0;
#endif
  // Declared first so every context, renderer, registry, presentation object,
  // and texture below is destroyed before the shared physical roots.
  std::shared_ptr<geode::GeodePhysicalDeviceOwner> physicalDevice;
  /// The backend objects the contexts below render through, reached through the selected runtime
  /// device rather than held separately, so there is one owner of them. Recorded once the first
  /// context retains the root, so it never names one nothing holds.
  const geode::GeodeGpuRoot* root = nullptr;
  gpu::TextureFormat surfaceFormat = gpu::TextureFormat::BGRA8Unorm;
  gpu::TextureUsage surfaceUsage = gpu::TextureUsage::RenderAttachment;
  bool browserRuntimeSelected = false;
  std::shared_ptr<geode::GeodeDevice> geodeDevice;
  /// The browser canvas uses a distinct logical UI context over the shared physical owner.
  std::shared_ptr<geode::GeodeDevice> framebufferGeodeDevice;
  /// This window's own frame target, for a window with no presentable surface. Allocated on
  /// \ref framebufferGeodeDevice, so it is declared after that device and released before it.
  gpu::Texture offscreenTexture;
  /// Where frames are presented. Null in explicit offscreen mode or temporarily after a lost
  /// surface; \ref presentationRequired distinguishes those cases. Giving a surface up hands its
  /// frame back through the device it was built on, so this is destroyed before that device.
  std::unique_ptr<internal::PresentationSurface> presentation;
  /// A window created for a visible surface must retry attaching it after a transient loss;
  /// a null surface must never silently become a headless target.
  bool presentationRequired = false;
  /// A native Vulkan surface cannot be rebuilt over the existing physical owner after it is lost.
  /// Once that rebuild is refused, later frames must not try the same impossible operation.
  bool presentationTerminal = false;
  /// Registrations of the textures UI draw data may sample, and the renderer that resolves them.
  /// Both are created once the device exists and torn down before it.
  std::unique_ptr<UiTextureRegistry> uiTextureRegistry;
  std::unique_ptr<ImGuiRuntimeRenderer> uiRenderer;
#ifdef __EMSCRIPTEN__
  std::shared_ptr<std::atomic_bool> smokeReadbackInFlight =
      std::make_shared<std::atomic_bool>(false);
  std::shared_ptr<std::atomic_bool> smokeReadbackAlive = std::make_shared<std::atomic_bool>(true);
  std::shared_ptr<std::atomic_uint> smokeReadbackConsecutiveFailures =
      std::make_shared<std::atomic_uint>(0u);
  unsigned consecutiveSurfaceFrameFailures = 0;
#endif
  int configuredWidth = 0;
  int configuredHeight = 0;
  /// Whether finished frames are copied back to the host, remembered so a rebuilt surface asks
  /// for the same thing the first one did.
  bool surfaceReadbackEnabled = false;
  /// Longest a framebuffer readback waits for its map without the device making progress before
  /// the device is declared lost; see
  /// \ref EditorWindow::setFramebufferReadbackBudgetForTesting.
  std::chrono::milliseconds readbackBudget = geode::kDefaultGpuWaitTimeout;

  /// A constructor that gave up before the framebuffer context existed leaves it null with the
  /// rest of the state in place. A visible window may rebuild a missing surface only while its
  /// device is healthy; a terminal device loss cannot be repaired by attaching another surface.
  /// @return Whether this state can attempt a frame on its selected target.
  bool canPresentFrames() const {
    return framebufferGeodeDevice != nullptr && !framebufferGeodeDevice->isDeviceLost() &&
           !presentationTerminal && (presentationRequired || offscreenTexture.isValid());
  }
};
#else
struct EditorWindow::WgpuState {};
#endif

#ifdef DONNER_EDITOR_WGPU
bool BrowserRuntimeSelectedForEditor(const geode::GpuRootSelection& selection) {
#ifdef __EMSCRIPTEN__
  const char* backendRequest = std::getenv("DONNER_GPU_BACKEND");
  const gpu::Result<geode::GpuBackendKind> requestedBackend = geode::ResolveGpuBackendKind(
      selection, backendRequest == nullptr ? std::string_view{} : std::string_view(backendRequest),
      geode::BuildDefaultGpuBackendKind());
  return requestedBackend.hasResult() &&
         requestedBackend.result() == geode::GpuBackendKind::Browser;
#else
  (void)selection;
  return false;
#endif
}

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
struct NativeVulkanSelection {
  std::shared_ptr<geode::GeodeGpuRoot> geodeRoot;
  std::shared_ptr<gpu::vulkan::VulkanSharedRoot> nativeRoot;
  std::shared_ptr<gpu::vulkan::VulkanSurfaceRetirement> retirement;
  uint64_t surfaceHandle = 0;
  gpu::TextureFormat format = gpu::TextureFormat::BGRA8Unorm;
};

bool NativeVulkanWindowSelected(const geode::GpuRootSelection& selection, bool offscreen) {
  if (offscreen) {
    return false;
  }
  const char* backendRequest = std::getenv("DONNER_GPU_BACKEND");
  const gpu::Result<geode::GpuBackendKind> kind = geode::ResolveGpuBackendKind(
      selection, backendRequest == nullptr ? std::string_view{} : std::string_view(backendRequest));
  return kind.hasResult() && kind.result() == geode::GpuBackendKind::NativeVulkan;
}

NativeVulkanSelection SelectNativeVulkanWindow(GLFWwindow* window) {
  NativeVulkanSelection selected;
  if (glfwVulkanSupported() != GLFW_TRUE) {
    return selected;
  }
  uint32_t extensionCount = 0;
  const char** required = glfwGetRequiredInstanceExtensions(&extensionCount);
  if (required == nullptr || extensionCount == 0) {
    return selected;
  }
  std::vector<std::string> extensionNames;
  extensionNames.reserve(extensionCount);
  for (uint32_t index = 0; index < extensionCount; ++index) {
    if (required[index] == nullptr) {
      return selected;
    }
    extensionNames.emplace_back(required[index]);
  }
  std::vector<const char*> extensions;
  extensions.reserve(extensionNames.size());
  for (const std::string& name : extensionNames) {
    extensions.push_back(name.c_str());
  }
  auto loss = std::make_shared<gpu::DeviceLostState>();
  std::unique_ptr<gpu::vulkan::VulkanPresentationProbe> probe =
      gpu::vulkan::VulkanDevice::CreatePresentationProbe(extensions, loss);
  if (probe == nullptr) {
    return selected;
  }
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  const VkResult created = glfwCreateWindowSurface(static_cast<VkInstance>(probe->nativeInstance()),
                                                   window, nullptr, &surface);
  if (created != VK_SUCCESS || surface == VK_NULL_HANDLE) {
    if (surface != VK_NULL_HANDLE) {
      uint64_t failedSurface = 0;
      static_assert(sizeof(surface) == sizeof(failedSurface));
      std::memcpy(&failedSurface, &surface, sizeof(surface));
      probe->destroyExternalSurface(failedSurface);
    }
    return selected;
  }
  static_assert(sizeof(surface) == sizeof(selected.surfaceHandle));
  std::memcpy(&selected.surfaceHandle, &surface, sizeof(surface));
  selected.nativeRoot =
      gpu::vulkan::VulkanDevice::CompletePresentationRoot(*probe, selected.surfaceHandle);
  if (selected.nativeRoot == nullptr) {
    if (probe->nativeInstance() != nullptr) {
      probe->destroyExternalSurface(selected.surfaceHandle);
      selected.surfaceHandle = 0;
    }
    return selected;
  }
  selected.retirement = selected.nativeRoot->registerExternalSurface(selected.surfaceHandle);
  if (selected.retirement == nullptr) {
    return selected;
  }
  const std::optional<gpu::TextureFormat> format =
      selected.nativeRoot->preferredExternalSurfaceFormat(selected.surfaceHandle);
  if (!format.has_value()) {
    return selected;
  }
  selected.format = *format;
  selected.geodeRoot = geode::AdoptNativeVulkanRoot(selected.nativeRoot, loss);
  return selected;
}
#endif

#ifndef __EMSCRIPTEN__
bool NeedsWindowPresentationSurface(bool offscreen, bool browserRuntimeSelected) {
#if defined(__APPLE__)
  return !offscreen && !browserRuntimeSelected;
#else
  (void)offscreen;
  (void)browserRuntimeSelected;
  return false;
#endif
}
#endif

bool PrepareEditorSurfaceFormat(std::unique_ptr<internal::PresentationSurface>& presentation,
                                const geode::GeodeGpuRoot& root, bool browserRuntimeSelected,
                                bool offscreen, bool enableReadback, gpu::TextureFormat& format,
                                gpu::TextureUsage& usage) {
#ifdef __EMSCRIPTEN__
  (void)root;
  if (browserRuntimeSelected && !offscreen) {
    const std::optional<gpu::TextureFormat> preferred = BrowserPreferredCanvasFormat();
    if (!preferred.has_value()) {
      std::fprintf(stderr, "EditorWindow: the browser reported no supported canvas format\n");
      return false;
    }
    format = *preferred;
    presentation = internal::CreateEditorBrowserCanvasSurface(*preferred, enableReadback);
    return true;
  }
#else
  (void)root;
  (void)browserRuntimeSelected;
  (void)offscreen;
  if (presentation != nullptr) {
    if (!presentation->chooseConfiguration(enableReadback)) {
      return false;
    }
    format = presentation->format();
    return true;
  }
#endif
  format = gpu::TextureFormat::BGRA8Unorm;
  usage = RenderTargetUsage(enableReadback);
  return true;
}

#ifdef __EMSCRIPTEN__
std::shared_ptr<geode::GeodeDevice> CreateBrowserUiContext(
    const std::shared_ptr<geode::GeodePhysicalDeviceOwner>& owner, gpu::TextureFormat format) {
  std::shared_ptr<geode::GeodeDevice> context(
      geode::GeodeDevice::CreateOverPhysicalDeviceOwner(owner, format));
  // The editor needs these on-demand pipelines soon after boot: the checkerboard with the first
  // document it presents, the mask with the first clip path, the readback with the first sample
  // thumbnail. Building them now lets the browser compile them before the first interaction,
  // rather than in order with that interaction's GPU work.
  if (context != nullptr) {
    context->buildOnDemandPipelinesAheadOfUse();
  }
  return context;
}

void ReportBrowserCanvasAttachment(bool browserRuntimeSelected) {
  if (browserRuntimeSelected) {
    std::fprintf(stderr, "[EditorWindow] browser canvas runtime surface attached\n");
  }
}

std::unique_ptr<internal::PresentationSurface> RebuildBrowserCanvasSurface(
    const std::shared_ptr<geode::GeodeDevice>& context, gpu::TextureFormat format,
    bool enableReadback, gpu::TextureUsage& usage, int width, int height) {
  const std::optional<gpu::TextureFormat> preferred = BrowserPreferredCanvasFormat();
  if (!preferred.has_value() || *preferred != format) {
    std::fprintf(stderr, "EditorWindow: the rebuilt browser canvas changed format\n");
    return nullptr;
  }
  std::unique_ptr<internal::PresentationSurface> replacement =
      internal::CreateEditorBrowserCanvasSurface(*preferred, enableReadback);
  if (!replacement->attachToDevice(*context) || !replacement->configure(width, height)) {
    return nullptr;
  }
  usage = replacement->usage();
  return replacement;
}
#endif
#endif

#ifdef DONNER_EDITOR_WGPU
std::shared_ptr<geode::GeodeGpuRoot> EditorWindow::selectGpuRootForWindow(bool offscreen,
                                                                          bool enableReadback) {
  geode::GpuRootSelection selection;
  selection.label = "DonnerEditorWGPUDevice";
  wgpuState_->browserRuntimeSelected = BrowserRuntimeSelectedForEditor(selection);
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
  if (NativeVulkanWindowSelected(selection, offscreen)) {
    wgpuState_->nativeQuarantineCapsule = std::make_unique<RetainedVulkanWindow>();
    NativeVulkanSelection native = SelectNativeVulkanWindow(window_);
    wgpuState_->nativeVulkanRoot = std::move(native.nativeRoot);
    wgpuState_->nativeVulkanRetirement = std::move(native.retirement);
    wgpuState_->nativeVulkanSurface = native.surfaceHandle;
    wgpuState_->surfaceFormat = native.format;
    if (native.geodeRoot == nullptr) {
      return nullptr;
    }
    auto presentation = std::make_unique<internal::RuntimePresentationSurface>();
    presentation->attachNativeVulkanSurface(native.surfaceHandle, native.format, enableReadback);
    wgpuState_->presentation = std::move(presentation);
    wgpuState_->surfaceUsage = RenderTargetUsage(enableReadback);
    return native.geodeRoot;
  }
#endif
#ifndef __EMSCRIPTEN__
  bool attachFailed = false;
  if (NeedsWindowPresentationSurface(offscreen, wgpuState_->browserRuntimeSelected)) {
#if defined(__APPLE__)
    internal::PrepareSurfaceForSelection(window_, wgpuState_->presentation, attachFailed);
#endif
  }
  if (attachFailed) {
    return nullptr;
  }
#endif
  std::shared_ptr<geode::GeodeGpuRoot> root = geode::SelectGpuRoot(selection);
  if (root == nullptr) {
    return nullptr;
  }
  if (!PrepareEditorSurfaceFormat(wgpuState_->presentation, *root,
                                  wgpuState_->browserRuntimeSelected, offscreen, enableReadback,
                                  wgpuState_->surfaceFormat, wgpuState_->surfaceUsage)) {
    return nullptr;
  }
  return root;
}
#endif

EditorWindow::EditorWindow(EditorWindowOptions options) : options_(std::move(options)) {
#if defined(__EMSCRIPTEN__) && defined(DONNER_EDITOR_WGPU)
  // The worker-owned document canvas sits behind this ImGui surface. Keep
  // uncovered render-pane pixels transparent so the browser can composite the
  // worker's WebGPU surface underneath the UI chrome.
  options_.clearColor[3] = 0.0f;
#endif
  glfwSetErrorCallback(&GlfwErrorCallback);

  bool useNullPlatform = false;
#ifdef __EMSCRIPTEN__
  glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_EMSCRIPTEN);
#else
#if defined(__linux__)
  // Use GLFW's windowless "null" platform for offscreen Linux replay. We also
  // fall back to it automatically when there is no X11/Wayland display, so
  // headless runs degrade gracefully.
  useNullPlatform = options_.offscreen;
  const bool hasDisplay =
      std::getenv("DISPLAY") != nullptr || std::getenv("WAYLAND_DISPLAY") != nullptr;
  useNullPlatform = useNullPlatform || !hasDisplay;
  if (useNullPlatform) {
    if (gGlfwQuarantined) {
      std::fprintf(stderr,
                   "EditorWindow: null GLFW platform refused while a native window is retained\n");
      return;
    }
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_NULL);
    // Force Mesa's software renderer (llvmpipe) for offscreen/headless replay.
    // The null-platform path uses an EGL surfaceless context, which otherwise
    // binds the host GPU when one is present (e.g. an Intel Arc dev box). That
    // driver renders replay frames differently from CI's GPU-less software
    // path, making golden/content checks host-dependent (gl_rnr_replay passed
    // on CI but failed on Arc). CI already lands on llvmpipe because it has no
    // GPU; set it explicitly so every host matches. overwrite=0 honors an
    // operator who deliberately pre-set it.
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", /*overwrite=*/0);
  } else {
    // GLFW keeps init hints across termination; restore display detection after a null window.
    glfwInitHint(GLFW_PLATFORM, GLFW_ANY_PLATFORM);
  }
#endif
#endif
  if (!InitializeGlfw()) {
    std::fprintf(stderr, "EditorWindow: glfwInit() failed\n");
    return;
  }
  glfwClaimed_ = true;

#ifdef __EMSCRIPTEN__
  // emscripten-glfw does not own the browser graphics API, so neither the
  // version hints nor `GLFW_OPENGL_PROFILE` apply - setting them only
  // produces "Hint ... not currently supported on this platform"
  // warnings at startup.
  glfwWindowHint(GLFW_SCALE_FRAMEBUFFER, GLFW_TRUE);
  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
  emscripten_glfw_set_next_window_canvas_selector("#canvas");
#elif defined(DONNER_EDITOR_WGPU)
  glfwWindowHint(GLFW_VISIBLE, options_.visible ? GLFW_TRUE : GLFW_FALSE);
  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
#else
  if (useNullPlatform) {
    // GLFW's native context on the null platform is OSMesa. Use EGL instead so
    // Linux CI exercises Mesa's surfaceless llvmpipe path on both Ubuntu and
    // NixOS, without requiring a physical GPU or libOSMesa.
    glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
  }
  // OpenGL 3.3 core is plenty - matches what imgui_impl_opengl3 targets
  // by default and what glad was generated for.
  glfwWindowHint(GLFW_VISIBLE, options_.visible ? GLFW_TRUE : GLFW_FALSE);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
  glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
  glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
#endif
#endif

#ifndef __EMSCRIPTEN__
  // Hidden windows are undecorated so the window server cannot quietly rewrite
  // the size they asked for. AppKit constrains a *titled* window's frame to the
  // display it lands on, and where it lands matters: the first window in a
  // process is centered and usually escapes, while a later cascaded one is
  // pushed toward the screen edge and shrunk to fit. A replay window that comes
  // back smaller reshapes the editor's dock layout, which invalidates every
  // device-pixel crop and canvas-relative pointer coordinate a capture test
  // asserts on, while the replay still reports success. Borderless windows are
  // exempt from that constraint, so hidden windows keep the geometry they
  // requested on any display.
  //
  // Hints are sticky for the lifetime of the GLFW library, so set both arms
  // rather than only the false one: a hidden window must not leave later
  // windows in the same process undecorated.
  //
  // A visible replay (the interactive debugging path) stays decorated and so
  // keeps the constraint. It can still reflow on a display smaller than the
  // recording, which is worth knowing when using it to chase a hidden-replay
  // failure.
  glfwWindowHint(GLFW_DECORATED, options_.visible ? GLFW_TRUE : GLFW_FALSE);
#endif

  const int initialWidth =
#ifdef __EMSCRIPTEN__
      CanvasPixelWidth();
#else
      options_.initialWidth;
#endif
  const int initialHeight =
#ifdef __EMSCRIPTEN__
      CanvasPixelHeight();
#else
      options_.initialHeight;
#endif
  const double offscreenScale = (options_.offscreen && options_.offscreenContentScale > 0.0)
                                    ? options_.offscreenContentScale
                                    : 1.0;
  // The null platform reports no HiDPI scale, so allocate it at the emulated
  // framebuffer size up front. Native platforms are resized after creation once
  // their real framebuffer/logical scale is known.
  const int createWidth =
      useNullPlatform ? static_cast<int>(std::lround(initialWidth * offscreenScale)) : initialWidth;
  const int createHeight = useNullPlatform
                               ? static_cast<int>(std::lround(initialHeight * offscreenScale))
                               : initialHeight;
  window_ = glfwCreateWindow(createWidth, createHeight, options_.title.c_str(), /*monitor=*/nullptr,
                             /*share=*/nullptr);
  if (window_ == nullptr) {
    const char* glfwErrorDesc = nullptr;
    const int glfwErrorCode = glfwGetError(&glfwErrorDesc);
    // A headless / GPU-less host with no software-GL fallback (e.g.
    // GitHub-hosted macOS, whose NSGL path reports "Failed to find a suitable
    // pixel format") genuinely cannot provide a GL context. GLFW surfaces that
    // as one of the *_UNAVAILABLE codes or a platform error at window-creation
    // time. Flag it so callers can distinguish "this environment has no usable
    // GL" (skip GL-dependent work) from a real window-init regression on a
    // capable host. Linux CI still exercises this path on llvmpipe, so genuine
    // GL-init regressions remain covered there.
    glUnavailable_ =
        glfwErrorCode == GLFW_FORMAT_UNAVAILABLE || glfwErrorCode == GLFW_API_UNAVAILABLE ||
        glfwErrorCode == GLFW_VERSION_UNAVAILABLE || glfwErrorCode == GLFW_PLATFORM_ERROR;
    std::fprintf(stderr, "EditorWindow: glfwCreateWindow() failed (GLFW error %d: %s)\n",
                 glfwErrorCode, glfwErrorDesc != nullptr ? glfwErrorDesc : "");
    closeWindow();
    return;
  }

#ifndef __EMSCRIPTEN__
  // Size the native window so its framebuffer matches the emulated scale even
  // when the display it lands on has a different one, including an emulated
  // 1x on a HiDPI display.
  if (options_.offscreen && !useNullPlatform) {
    int nativeLogicalWidth = 0;
    int nativeLogicalHeight = 0;
    glfwGetWindowSize(window_, &nativeLogicalWidth, &nativeLogicalHeight);
    int nativeFramebufferWidth = 0;
    int nativeFramebufferHeight = 0;
    glfwGetFramebufferSize(window_, &nativeFramebufferWidth, &nativeFramebufferHeight);
    const double nativeScaleX =
        nativeLogicalWidth > 0 && nativeFramebufferWidth > 0
            ? static_cast<double>(nativeFramebufferWidth) / static_cast<double>(nativeLogicalWidth)
            : 1.0;
    const double nativeScaleY = nativeLogicalHeight > 0 && nativeFramebufferHeight > 0
                                    ? static_cast<double>(nativeFramebufferHeight) /
                                          static_cast<double>(nativeLogicalHeight)
                                    : nativeScaleX;
    const int emulatedLogicalWidth = static_cast<int>(std::lround(
        static_cast<double>(initialWidth) * offscreenScale / std::max(nativeScaleX, 0.001)));
    const int emulatedLogicalHeight = static_cast<int>(std::lround(
        static_cast<double>(initialHeight) * offscreenScale / std::max(nativeScaleY, 0.001)));
    glfwSetWindowSize(window_, emulatedLogicalWidth, emulatedLogicalHeight);
  }
#endif

#ifdef __EMSCRIPTEN__
  emscripten_glfw_make_canvas_resizable(window_, "window", nullptr);
#endif

#ifdef DONNER_EDITOR_WGPU
  wgpuState_ = std::make_unique<WgpuState>();
  // The browser readback-stats lane keeps the real canvas surface rather than an offscreen mirror.
  const bool useOffscreenWgpuTarget = useNullPlatform || options_.forceOffscreenRenderTarget;
  bool enableSurfaceReadback = options_.enableFramebufferReadback;
#if defined(__EMSCRIPTEN__) && defined(DONNER_EDITOR_WGPU)
  enableSurfaceReadback = enableSurfaceReadback || WgpuReadbackStatsEnabled();
#endif
  wgpuState_->surfaceReadbackEnabled = enableSurfaceReadback;
  std::shared_ptr<geode::GeodeGpuRoot> root =
      selectGpuRootForWindow(useOffscreenWgpuTarget, enableSurfaceReadback);
  if (root == nullptr) {
    std::fprintf(stderr, "EditorWindow: no usable presentation device or surface available\n");
    closeWindow();
    return;
  }

  int surfaceWidth = 0;
  int surfaceHeight = 0;
#ifdef __EMSCRIPTEN__
  surfaceWidth = CanvasPixelWidth();
  surfaceHeight = CanvasPixelHeight();
#else
  glfwGetFramebufferSize(window_, &surfaceWidth, &surfaceHeight);
#endif
  surfaceWidth = std::max(1, surfaceWidth);
  surfaceHeight = std::max(1, surfaceHeight);

  wgpuState_->geodeDevice =
      geode::GeodeDevice::CreateOverSelectedRoot(std::move(root), wgpuState_->surfaceFormat);
  if (wgpuState_->geodeDevice == nullptr) {
    std::fprintf(stderr,
                 "EditorWindow: could not build a Geode context over the selected device\n");
    closeWindow();
    return;
  }
  // Retained separately so it outlives both contexts below: it is declared before them, so the
  // selected device and its backend objects are released only after the last context is gone.
  wgpuState_->physicalDevice = wgpuState_->geodeDevice->physicalDeviceOwner();
  wgpuState_->root = &wgpuState_->physicalDevice->root();
#ifdef __EMSCRIPTEN__
  // The browser owns the canvas and uses a separate logical UI context over the selected device.
  wgpuState_->framebufferGeodeDevice =
      CreateBrowserUiContext(wgpuState_->physicalDevice, wgpuState_->surfaceFormat);
#else
  // Native RenderWorker shares the primary wrapper with its background
  // thread. Keep the UI framebuffer's mutable counters and deferred-destroy
  // queues isolated in a second wrapper even though both wrap the same raw
  // WebGPU device and queue.
  wgpuState_->framebufferGeodeDevice = geode::GeodeDevice::CreateOverPhysicalDeviceOwner(
      wgpuState_->physicalDevice, wgpuState_->surfaceFormat);
#endif
  if (wgpuState_->framebufferGeodeDevice == nullptr) {
    std::fprintf(stderr, "EditorWindow: could not create the framebuffer Geode context\n");
    wgpuState_->presentation.reset();
    closeWindow();
    return;
  }
  // The framebuffer context belongs to this event-loop thread. A document or UI snapshot can
  // retire its handles from another thread after the final frame; post a wake to drain them.
  wgpuState_->framebufferGeodeDevice->setIdleWakeCallback([this] { wakeEventLoop(); });

  if (wgpuState_->presentation != nullptr) {
    if (!wgpuState_->presentation->attachToDevice(*wgpuState_->framebufferGeodeDevice) ||
        !wgpuState_->presentation->configure(surfaceWidth, surfaceHeight)) {
      std::fprintf(stderr, "EditorWindow: failed to configure the presentation surface\n");
      // Let the surface go while the window it was built on is still there, rather than leaving
      // it to this window's teardown to release a platform object outliving its window.
      wgpuState_->presentation.reset();
      closeWindow();
      return;
    }
    // The surface narrowed what it was asked for to what it reported it can do, so this is the
    // first point the frames it hands out are actually described. Reading the usage earlier would
    // let the frame loop copy out of frames that were never configured to be copied from.
    wgpuState_->surfaceUsage = wgpuState_->presentation->usage();
    wgpuState_->presentationRequired = true;
#ifdef __EMSCRIPTEN__
    ReportBrowserCanvasAttachment(wgpuState_->browserRuntimeSelected);
#endif
#ifdef __EMSCRIPTEN__
    // The constructor optimistically set an alpha-0 clear so the worker's document canvas can
    // composite under the UI surface. That is only correct once the surface is known to honor the
    // alpha channel; without premultiplied compositing the same clear presents as opaque black.
    {
      const std::array<float, 4> clearColor =
          internal::WasmSurfaceClearColor({options_.clearColor[0], options_.clearColor[1],
                                           options_.clearColor[2], options_.clearColor[3]},
                                          wgpuState_->presentation->premultipliedAlpha());
      std::copy(clearColor.begin(), clearColor.end(), std::begin(options_.clearColor));
    }
#endif
  } else {
    wgpuState_->offscreenTexture = CreateOffscreenTargetTexture(
        wgpuState_->framebufferGeodeDevice->runtimeDevice(), surfaceWidth, surfaceHeight,
        wgpuState_->surfaceFormat, wgpuState_->surfaceUsage);
    if (!wgpuState_->offscreenTexture.isValid()) {
      std::fprintf(stderr, "EditorWindow: failed to create offscreen WebGPU target\n");
      closeWindow();
      return;
    }
  }
  wgpuState_->configuredWidth = surfaceWidth;
  wgpuState_->configuredHeight = surfaceHeight;
#else
#ifndef __EMSCRIPTEN__
  glfwMakeContextCurrent(window_);
  glfwSwapInterval(1);  // vsync

  if (gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)) == 0) {
    std::fprintf(stderr, "EditorWindow: glad failed to load GL symbols\n");
    closeWindow();
    return;
  }

#endif
#endif

  // Dear ImGui setup. Matches the canonical example from the imgui docs.
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  // Numeric fields retain drag-to-adjust, but a click-release without a drag
  // enters text input immediately. This removes ImGui's default requirement
  // for Ctrl-click or double-click on transform and other DragScalar fields.
  io.ConfigDragClickToInputText = true;
  // Enable native ImGui docking (the vendored imgui is the docking branch). The
  // editor's panel layout is a locked DockSpace. Multi-viewport (OS-window
  // tear-off) intentionally stays OFF - we never set ImGuiConfigFlags_ViewportsEnable.
  io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
  // Persist the dock layout to a scoped .ini path when one was provided (the
  // desktop app), otherwise keep ImGui settings in-memory only so tests and
  // replay stay hermetic. `options_` outlives the context, so the c_str()
  // pointer stays valid for ImGui's lifetime.
  io.IniFilename = options_.imguiIniPath.empty() ? nullptr : options_.imguiIniPath.c_str();

  int logicalWindowWidth = 0;
  int logicalWindowHeight = 0;
  glfwGetWindowSize(window_, &logicalWindowWidth, &logicalWindowHeight);
  int framebufferWidth = 0;
#ifdef __EMSCRIPTEN__
  framebufferWidth = CanvasPixelWidth();
#else
  int framebufferHeight = 0;
  glfwGetFramebufferSize(window_, &framebufferWidth, &framebufferHeight);
#endif
  if (options_.offscreen) {
    // An offscreen window emulates its requested scale on every platform, so a
    // test or replay renders at that scale whatever the host display reports.
    // The native window may have been resized to emulate it, so reapply the
    // scale every frame (see beginFrameImpl) because ImGui_ImplGlfw_NewFrame
    // would otherwise reset it.
    uiScaleConfig_.displayScale = offscreenScale;
    frameDisplayScaleOverride_ = offscreenScale;
  } else {
    const Vector2d scale = contentScale();
    uiScaleConfig_ = ComputeUiScaleConfig(logicalWindowWidth, framebufferWidth, scale.x);
  }
  io.DisplayFramebufferScale = ImVec2(static_cast<float>(uiScaleConfig_.displayScale),
                                      static_cast<float>(uiScaleConfig_.displayScale));
  io.FontGlobalScale = uiScaleConfig_.fontGlobalScale();

  // Donner editor design language: apply the Dark Slate token
  // theme with the operator-approved Signal Teal accent (variant B) in place of
  // ImGui's stock dark ramp. This also publishes the active theme so raw
  // ImDrawList widgets (overlay, chips, toolbar selection) read the same tokens.
  EditorTheme::Dark(Accent::SignalTeal).applyToImGuiStyle(ImGui::GetStyle());
#ifdef DONNER_EDITOR_WGPU
  if (!ImGui_ImplGlfw_InitForOther(window_, /*install_callbacks=*/true)) {
    std::fprintf(stderr, "EditorWindow: ImGui_ImplGlfw_InitForOther failed\n");
    return;
  }
  gpu::Device& runtimeDevice = wgpuState_->framebufferGeodeDevice->runtimeDevice();
  wgpuState_->uiTextureRegistry = std::make_unique<UiTextureRegistry>(runtimeDevice);
  wgpuState_->uiRenderer = CreateUiRenderer(runtimeDevice, *wgpuState_->uiTextureRegistry,
                                            wgpuState_->surfaceFormat, *io.Fonts);
  if (wgpuState_->uiRenderer == nullptr) {
    return;
  }
#else
  if (!ImGui_ImplGlfw_InitForOpenGL(window_, /*install_callbacks=*/true)) {
    std::fprintf(stderr, "EditorWindow: ImGui_ImplGlfw_InitForOpenGL failed\n");
    return;
  }
  // The OpenGL backend is desktop-only; the browser tier is Geode-only.
  if (!ImGui_ImplOpenGL3_Init("#version 330 core")) {
    std::fprintf(stderr, "EditorWindow: ImGui_ImplOpenGL3_Init failed\n");
    return;
  }
#endif
#ifdef __EMSCRIPTEN__
  ImGui_ImplGlfw_InstallEmscriptenCallbacks(window_, "#canvas");
  // ImGui's window resize callback runs on this canvas-owning pthread and reads the canvas size
  // from the main thread synchronously. The main thread can itself be waiting on this pthread for
  // a canvas snapshot, so replace it with one that reads the bridge's viewport mirror, which the
  // main thread updates before the event reaches this pthread. ImGui's fullscreenchange listener
  // makes the same read, but only on Fullscreen API changes, which the editor never requests, and
  // it shares its document target with GLFW's own listener, so it stays.
  emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, false, nullptr);
  emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, window_, false,
                                 &ResizeWindowFromViewportMirror);
#endif
  imguiInitialized_ = true;
  valid_ = true;
}

void EditorWindow::attachShell() {
  UTILS_RELEASE_ASSERT_MSG(!shellAttached_,
                           "an EditorWindow hosts at most one live EditorShell; destroy the "
                           "previous shell before creating another over the same window");
  shellAttached_ = true;
}

void EditorWindow::detachShell() {
  shellAttached_ = false;
}

EditorWindow::~EditorWindow() {
#ifdef DONNER_EDITOR_WGPU
  if (wgpuState_ != nullptr && wgpuState_->framebufferGeodeDevice != nullptr) {
    wgpuState_->framebufferGeodeDevice->setIdleWakeCallback({});
  }
#endif
#if defined(__EMSCRIPTEN__) && defined(DONNER_EDITOR_WGPU)
  if (wgpuState_ != nullptr) {
    wgpuState_->smokeReadbackAlive->store(false, std::memory_order_release);
  }
#endif
  if (imguiInitialized_) {
#ifdef DONNER_EDITOR_WGPU
    if (wgpuState_ != nullptr && wgpuState_->uiRenderer != nullptr) {
      wgpuState_->uiRenderer->uninstall();
      wgpuState_->uiRenderer.reset();
      wgpuState_->uiTextureRegistry.reset();
    }
#else
    ImGui_ImplOpenGL3_Shutdown();
#endif
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
  }
#ifndef DONNER_EDITOR_WGPU
  if (textureId_ != 0) {
    glDeleteTextures(1, &textureId_);
    textureId_ = 0;
  }
#endif
#ifdef DONNER_EDITOR_WGPU
  if (wgpuState_ != nullptr) {
    // The surface is completed against a device and may name runtime resources belonging to it,
    // so it is torn down first.
    if (wgpuState_->presentation != nullptr) {
      wgpuState_->presentation->shutdown();
      wgpuState_->presentation.reset();
    }
    // The window's own target is allocated on the framebuffer device, so it goes back before
    // that device does rather than relying on teardown order to make the release a no-op.
    wgpuState_->offscreenTexture = gpu::Texture();
    wgpuState_->framebufferGeodeDevice.reset();
    wgpuState_->geodeDevice.reset();
  }
#endif
  closeWindow();
}

void EditorWindow::closeWindow() {
#ifdef DONNER_EDITOR_WGPU
  if (wgpuState_ != nullptr && wgpuState_->presentation != nullptr) {
    wgpuState_->presentation->shutdown();
    wgpuState_->presentation.reset();
  }
#endif
#if defined(__linux__) && defined(DONNER_EDITOR_WGPU)
  if (wgpuState_ != nullptr && wgpuState_->nativeVulkanSurface != 0) {
    const bool released = wgpuState_->nativeVulkanRoot != nullptr &&
                          wgpuState_->nativeVulkanRoot->destroyExternalSurface(
                              wgpuState_->nativeVulkanSurface, wgpuState_->nativeVulkanRetirement);
    if (!released) {
      QuarantineVulkanWindow(
          std::move(wgpuState_->nativeQuarantineCapsule), window_, wgpuState_->nativeVulkanSurface,
          std::move(wgpuState_->nativeVulkanRoot), std::move(wgpuState_->nativeVulkanRetirement));
      std::fprintf(stderr,
                   "EditorWindow: native surface retirement is unproven; retaining its window\n");
      window_ = nullptr;
      glfwClaimed_ = false;
      wgpuState_->nativeVulkanSurface = 0;
      return;
    }
    wgpuState_->nativeVulkanSurface = 0;
    wgpuState_->nativeVulkanRetirement.reset();
  }
#endif
  if (window_ != nullptr) {
    glfwDestroyWindow(window_);
    window_ = nullptr;
  }
  if (glfwClaimed_) {
    TerminateGlfw();
    glfwClaimed_ = false;
  }
}

bool EditorWindow::shouldClose() const {
  return window_ == nullptr || glfwWindowShouldClose(window_) != 0;
}

void EditorWindow::setTitle(std::string_view title) {
  if (window_ == nullptr) {
    return;
  }

  glfwSetWindowTitle(window_, std::string(title).c_str());
}

Vector2i EditorWindow::windowSize() const {
  if (window_ == nullptr) {
    return Vector2i::Zero();
  }

  if (frameDisplayScaleOverride_ > 0.0) {
    // An offscreen window's native size reflects the scale it emulates relative to its host
    // display (and the null platform's is the framebuffer itself), so report the logical size the
    // UI is laid out in, matching the ImGui display size set in beginFrameImpl.
    int framebufferWidth = 0;
    int framebufferHeight = 0;
    glfwGetFramebufferSize(window_, &framebufferWidth, &framebufferHeight);
    return Vector2i(static_cast<int>(std::lround(framebufferWidth / frameDisplayScaleOverride_)),
                    static_cast<int>(std::lround(framebufferHeight / frameDisplayScaleOverride_)));
  }

#ifdef __EMSCRIPTEN__
  // Pane layout and canvas sizing must agree before queued GLFW resize callbacks arrive.
  return Vector2i(CanvasCssWidth(), CanvasCssHeight());
#else
  int width = 0;
  int height = 0;
  glfwGetWindowSize(window_, &width, &height);
  return Vector2i(width, height);
#endif
}

Vector2i EditorWindow::framebufferSize() const {
  if (window_ == nullptr) {
    return Vector2i::Zero();
  }

#ifdef __EMSCRIPTEN__
  return Vector2i(CanvasPixelWidth(), CanvasPixelHeight());
#else
  int width = 0;
  int height = 0;
  glfwGetFramebufferSize(window_, &width, &height);
  return Vector2i(width, height);
#endif
}

Vector2d EditorWindow::contentScale() const {
  if (window_ == nullptr) {
    return Vector2d::Zero();
  }

#ifdef __EMSCRIPTEN__
  const double scale = CurrentDisplayScale();
  return Vector2d(scale, scale);
#else
  if (frameDisplayScaleOverride_ > 0.0) {
    // An offscreen window reports the scale it emulates rather than the scale
    // of whatever display hosts it, so the viewport's device pixel ratio
    // agrees with the emulated framebuffer.
    return Vector2d(frameDisplayScaleOverride_, frameDisplayScaleOverride_);
  }
  float xScale = 1.0f;
  float yScale = 1.0f;
  glfwGetWindowContentScale(window_, &xScale, &yScale);
  return Vector2d(xScale, yScale);
#endif
}

void EditorWindow::setUserPointer(void* pointer) {
  if (window_ == nullptr) {
    return;
  }

  glfwSetWindowUserPointer(window_, pointer);
}

GLFWscrollfun EditorWindow::setScrollCallback(GLFWscrollfun callback) {
  if (window_ == nullptr) {
    return nullptr;
  }

  return glfwSetScrollCallback(window_, callback);
}

std::shared_ptr<geode::GeodeDevice> EditorWindow::geodeDevice() const {
#ifdef DONNER_EDITOR_WGPU
  return wgpuState_ != nullptr ? wgpuState_->geodeDevice : nullptr;
#else
  return nullptr;
#endif
}

#ifdef DONNER_EDITOR_WGPU
bool EditorWindow::usingOffscreenRenderTarget() const {
  return wgpuState_ != nullptr && wgpuState_->presentation == nullptr &&
         wgpuState_->offscreenTexture.isValid();
}

bool EditorWindow::framebufferReadbackAvailable() const {
  return wgpuState_ != nullptr && wgpuState_->canPresentFrames() &&
         (wgpuState_->presentation != nullptr || wgpuState_->offscreenTexture.isValid()) &&
         SurfaceUsageSupportsReadback(wgpuState_->surfaceUsage);
}

std::shared_ptr<geode::GeodeDevice> EditorWindow::geodeFramebufferDevice() const {
  return wgpuState_ != nullptr ? wgpuState_->framebufferGeodeDevice : nullptr;
}

void EditorWindow::setWgpuUnderlayRenderCallback(WgpuUnderlayRenderCallback callback) {
  wgpuUnderlayRenderCallback_ = std::move(callback);
}

void EditorWindow::setWgpuDirectRenderCallback(WgpuDirectRenderCallback callback) {
  wgpuDirectRenderCallback_ = std::move(callback);
}

void EditorWindow::setFramebufferReadbackBudgetForTesting(std::chrono::milliseconds budget) {
  if (wgpuState_ == nullptr) {
    return;
  }
  wgpuState_->readbackBudget = budget > std::chrono::milliseconds::zero()
                                   ? std::min(budget, geode::kDefaultGpuWaitTimeout)
                                   : geode::kDefaultGpuWaitTimeout;
}

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
void EditorWindow::forcePresentationSurfaceLossForTesting() {
  if (wgpuState_ != nullptr && wgpuState_->nativeVulkanSurface != 0 &&
      wgpuState_->presentation != nullptr) {
    static_cast<internal::RuntimePresentationSurface&>(*wgpuState_->presentation)
        .forceSurfaceLossForTesting();
  }
}
#endif
#endif

void EditorWindow::pollEvents() {
  glfwPollEvents();
}

void EditorWindow::waitEvents() {
#ifdef __EMSCRIPTEN__
  // emscripten-glfw's `glfwWaitEvents` is a no-op; the browser drives
  // the main loop via `requestAnimationFrame`. Fall back to a regular
  // poll so the loop still processes queued input this tick.
  glfwPollEvents();
#else
  glfwWaitEvents();
#endif
}

void EditorWindow::waitEventsTimeout(double timeoutSeconds) {
#ifdef __EMSCRIPTEN__
  // The browser already clocks frames through requestAnimationFrame.
  glfwPollEvents();
#else
  glfwWaitEventsTimeout(std::max(0.0, timeoutSeconds));
#endif
}

#ifdef DONNER_EDITOR_WGPU
void EditorWindow::setPresentationFrameIdentity(std::uint64_t frameId, std::uint64_t captureId,
                                                std::uint64_t documentGeneration,
                                                std::uint64_t frameVersion, double pointerX,
                                                double pointerY, bool mouseDown, bool dragging,
                                                bool inputRepresented, double viewportZoom) {
  presentationFrameId_ = frameId;
  presentationCaptureId_ = captureId;
  presentationInputStamp_ = {.frameId = frameId,
                             .captureId = captureId,
                             .pointerX = pointerX,
                             .pointerY = pointerY,
                             .mouseDown = mouseDown,
                             .dragging = dragging,
                             .inputRepresented = inputRepresented,
                             .viewportZoom = viewportZoom};
#ifdef __EMSCRIPTEN__
  // Stamp the sealed input itself. A frame submitted before a release can retire after it,
  // even when the page has yet to receive the admission counters for that frame.
  presentationInputStamp_.inputSealedAtEpochMs =
      EM_ASM_DOUBLE({ return performance.timeOrigin + performance.now(); });
#endif
  presentationDocumentIdentity_ = {.documentGeneration = documentGeneration,
                                   .frameVersion = frameVersion,
                                   .captureId = captureId};
}

bool EditorWindow::hasUsableFrameTarget(int width, int height) {
  if (wgpuState_ != nullptr && wgpuState_->framebufferGeodeDevice != nullptr) {
    observePresentationDeviceLoss(wgpuState_->framebufferGeodeDevice->runtimeDevice());
  }
  return wgpuState_ != nullptr && wgpuState_->canPresentFrames() && width > 0 && height > 0;
}

bool EditorWindow::admitFrameSubmission(bool requestedReadback) {
  const bool heldDragSubmissionLimited =
      presentationSubmissionLimit() == internal::kHeldDragPresentationSubmissions;
  bool ready = observePresentationCompletion();
  // A submission already confirmed overdue is waited out by polling, not by another recheck.
  if (!ready && requestedReadback && !heldDragSubmissionLimited &&
      !presentationCompletionProbeForTesting_ &&
      !wgpuState_->framebufferGeodeDevice->isDeviceLost() && !presentationOverdueConfirmed()) {
    auto& device = wgpuState_->framebufferGeodeDevice->runtimeDevice();
    if (device.waitForSerial(presentationSubmissions_.oldestSerial(), 0.25)) {
      ready = observePresentationCompletion();
    }
  }
  if (!ready) {
    presentationWasDeferred_ = true;
    ++coalescedPresentationFrames_;
    if (heldDragSubmissionLimited) {
      ++heldDragSubmissionDeferrals_;
    }
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    if (!wgpuState_->framebufferGeodeDevice->isDeviceLost()) {
      whole_app_worker::RequestPresentationProgress();
    }
#endif
    return false;
  }
  presentationWasDeferred_ = false;
  return true;
}

std::size_t EditorWindow::presentationSubmissionLimit() const {
#ifdef __EMSCRIPTEN__
  constexpr bool kBrowserHeldDragExperiment = true;
#else
  constexpr bool kBrowserHeldDragExperiment = false;
#endif
  return internal::PresentationSubmissionLimit(kBrowserHeldDragExperiment,
                                               presentationInputStamp_.dragging,
                                               presentationSubmissions_.hasHeldDragSubmission());
}

void EditorWindow::observePresentationDeviceLoss(gpu::Device& device) {
  if (!presentationDeviceLoss_.observe(device.deviceLossSnapshot(), [&] {
        return internal::PresentationDeviceLossRecord::Observation{
            .observedAt = std::chrono::steady_clock::now(),
            .completedSerial = device.completedSerial(),
            .submittedSerial = device.lastSubmittedSerial(),
            .oldestSerial = presentationSubmissions_.oldestSerial(),
            .browserReason = device.deviceLostReason(),
        };
      })) {
    return;
  }
#ifdef __EMSCRIPTEN__
  const auto& loss = presentationDeviceLoss_;
  const double firstObservedAbsoluteMs = emscripten_get_now();
  const std::string reason =
      internal::BoundedPresentationDeviceLossReason(loss.browserReason.str());
  const std::size_t reasonBytes = reason.size();
  char* ownedReason = static_cast<char*>(std::malloc(reasonBytes + 1));
  if (ownedReason != nullptr) {
    std::memcpy(ownedReason, reason.data(), reasonBytes);
    ownedReason[reasonBytes] = '\0';
  }
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        try {
          if (!window['__donnerPresentationDeviceLoss']) {
            window['__donnerPresentationDeviceLoss'] = ({
              'firstObservedAbsoluteMs' : $6,
              'firstObservedAtMs' : $6 - performance.timeOrigin,
              'pageTimeOriginMs' : performance.timeOrigin,
              'publishedAtMs' : performance.now(),
              'completedSerial' : $0,
              'submittedSerial' : $1,
              'oldestSerial' : $2,
              'timedOutSite' : $3,
              'timedOutElapsedMs' : $4,
              'browserReason' : $5 ? UTF8ToString($5) : String(),
            });
          }
        } finally {
          if ($5) {
            _free($5);
          }
        }
      },
      static_cast<double>(loss.completedSerial), static_cast<double>(loss.submittedSerial),
      static_cast<double>(loss.oldestSerial), static_cast<int>(loss.loss.timedOutSite),
      loss.loss.timedOutElapsedMs, ownedReason, firstObservedAbsoluteMs);
#endif
}

void EditorWindow::declarePresentationTimeoutLoss(gpu::Device& device,
                                                  std::chrono::milliseconds age) {
  wgpuState_->framebufferGeodeDevice->markDeviceLostAfterWaitTimeout(
      geode::GpuWaitSite::QueueIdle, age, "UI submission completion remained overdue");
  observePresentationDeviceLoss(device);
}

void EditorWindow::declarePresentationTimeoutLossForTesting(std::chrono::milliseconds age) {
  UTILS_RELEASE_ASSERT(wgpuState_ != nullptr && wgpuState_->framebufferGeodeDevice != nullptr);
  auto& device = wgpuState_->framebufferGeodeDevice->runtimeDevice();
  declarePresentationTimeoutLoss(device, age);
}

bool EditorWindow::hasPresentationDevice() const {
  return wgpuState_ != nullptr && wgpuState_->framebufferGeodeDevice != nullptr;
}

void EditorWindow::observeCompletedPresentationAdmission(
    const internal::PresentationSubmissionQueue::Fence& frame) {
  lastFullyPresentedAdmissionSequence_ =
      std::max(lastFullyPresentedAdmissionSequence_, frame.admissionSequence);
  unpresentedAdmissionWakes_ = 0;
  if (!pendingPresentationAdmissionWake_.has_value() ||
      frame.admissionSequence < *pendingPresentationAdmissionWake_) {
    return;
  }
  pendingPresentationAdmissionWake_.reset();
  wakeEventLoop();
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
  whole_app_worker::RequestFrame();
#endif
}

void EditorWindow::wakeForUnpresentedAdmission(
    const internal::PresentationSubmissionQueue::Fence& frame) {
  if (!pendingPresentationAdmissionWake_.has_value() ||
      frame.admissionSequence < *pendingPresentationAdmissionWake_ ||
      unpresentedAdmissionWakes_ >= internal::kMaxConsecutivePresentationRetries) {
    return;
  }
  ++unpresentedAdmissionWakes_;
  wakeEventLoop();
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
  whole_app_worker::RequestFrame();
#endif
}

#ifdef __EMSCRIPTEN__
namespace {

/// Append where \p frame drew the dragged layer to the page's bounded list, in completion order.
void PublishDrawnDragPosition(const internal::PresentationSubmissionQueue::Fence& frame) {
  const Vector2d positionDoc = frame.drawnDragPositionDoc.value_or(Vector2d::Zero());
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const positions = window['__donnerDrawnDragPositions'] ??
                          (window['__donnerDrawnDragPositions'] = []);
        positions.push({
          'frameId' : $0,
          'presented' : Boolean($1),
          'x' : $2 ? $3 : null,
          'y' : $2 ? $4 : null,
          'zoom' : $5,
          'completedAtMs' : performance.now(),
          'admissionSequence' : $6,
        });
        positions.splice(0, positions.length - 4096);
      },
      static_cast<double>(frame.frameId), frame.fullFramePresented,
      frame.drawnDragPositionDoc.has_value(), positionDoc.x, positionDoc.y, frame.viewportZoom,
      static_cast<double>(frame.admissionSequence));
  // clang-format on
}

}  // namespace
#endif

void EditorWindow::recordCompletedDocumentFrame(
    const internal::PresentationSubmissionQueue::Fence& frame) {
#ifdef __EMSCRIPTEN__
  if (frame.drawnDragPositionRecorded) {
    PublishDrawnDragPosition(frame);
  }
#endif
  if (!frame.fullFramePresented) {
    // The waiter needs another frame to reach a full presentation; nothing else may wake it.
    wakeForUnpresentedAdmission(frame);
    return;
  }
  auto& device = wgpuState_->framebufferGeodeDevice->runtimeDevice();
  if (wgpuState_->framebufferGeodeDevice->isDeviceLost()) {
    observePresentationDeviceLoss(device);
    return;
  }
  const bool currentProducer = frame.producerGeneration == presentationProducerGeneration_;
#ifdef __EMSCRIPTEN__
  PublishPresentedDocumentFrame(frame.documentGeneration, frame.frameVersion,
                                frame.surfacePresented, frame.admissionSequence,
                                frame.producerGeneration, frame.captureId, currentProducer);
#endif
  // Admission is queue-global: an old producer's completed frame releases background work, while
  // its document identity remains stale below.
  observeCompletedPresentationAdmission(frame);
  if (!currentProducer) {
    return;
  }
  const PresentedDocumentFrameIdentity identity{frame.documentGeneration, frame.frameVersion,
                                                frame.captureId};
  lastFullyPresentedDocumentFrame_ = identity;
  if (pendingPresentedDocumentWake_ == identity) {
    pendingPresentedDocumentWake_.reset();
    wakeEventLoopForPresentedDocument();
  }
#ifdef __EMSCRIPTEN__
  PublishFirstPresentedFrame(geode::GeodeDevice::headlessCreationCountForTesting());
#endif
}

bool EditorWindow::presentationOverdueConfirmed() const {
#ifdef __EMSCRIPTEN__
  return presentationSubmissions_.pendingCount() != 0 &&
         presentationSubmissions_.oldestSerial() == presentationOverdueSerial_;
#else
  return false;
#endif
}

EditorWindow::PresentationProgress EditorWindow::timedOutPresentationProgress() const {
  // Already confirmed overdue in the browser: keep polling for its completion. The progress window
  // still ends in a frame, which defers again without repeating the blocking recheck.
  if (presentationOverdueConfirmed()) {
    return PresentationProgress::Pending;
  }
  // Only the actual frame performs the bounded confirmation or marks device loss.
  return PresentationProgress::Deadline;
}

#ifdef __EMSCRIPTEN__
bool EditorWindow::shouldRecheckOverduePresentation() const {
  return !wgpuState_->framebufferGeodeDevice->isDeviceLost() && !presentationOverdueConfirmed();
}

void EditorWindow::deferOverduePresentation() {
  // The browser reports a lost device itself through `GPUDevice.lost`, including a GPU process its
  // watchdog gave up on. A loss declared here could never be recovered: every later frame would be
  // refused even after the overdue work completes, so a stall of a few seconds would leave the
  // editor showing its last frame for good. An overdue UI frame therefore only defers
  // presentation; its completion, or the browser's loss report, ends the wait.
  if (presentationOverdueConfirmed()) {
    return;
  }
  presentationOverdueSerial_ = presentationSubmissions_.oldestSerial();
  const std::string overdueMs =
      std::to_string(presentationSubmissions_.oldestAge(std::chrono::steady_clock::now()).count());
  std::fprintf(stderr,
               "[EditorWindow] UI submission %s is %s ms overdue; presentation is deferred until "
               "the browser completes it\n",
               std::to_string(presentationOverdueSerial_).c_str(), overdueMs.c_str());
}
#endif

#ifdef __EMSCRIPTEN__
void EditorWindow::publishPresentationStats(
    gpu::Device& device, internal::PresentationSubmissionQueue::Admission admission,
    bool deviceLost, std::size_t maximumPending) const {
  const auto frame = presentationSubmissions_.completed();
  // EM_ASM accepts arguments $0 through $15. Stage the snapshot privately in the first
  // ordered main-thread task and publish it only when the second has supplied the fence
  // identity, so a reader never observes fields from different frames.
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        window['__donnerPendingPresentationStats'] = ({
          'completedSerial' : $0,
          'submittedSerial' : $1,
          'framesInFlight' : $2,
          'deviceCompletedSerial' : $11,
          'oldestSerial' : $12,
          'deviceLost' : Boolean($13),
          'admission' : $14,
          'coalescedFrames' : $3,
          'frameId' : $4,
          'captureId' : $5,
          'pointerX' : $6,
          'pointerY' : $7,
          'mouseDown' : Boolean($8),
          'inputRepresented' : Boolean($9), 'viewportZoom' : $10,
          'dragging' : Boolean($15),
          'completedAtMs' : performance.now(),
        });
        // Bounded admission timeline for failure diagnostics: time, admission, frames in flight,
        // device completed serial, submitted serial, oldest pending serial.
        const timeline = window['__donnerPresentationTimeline'] ??
                         (window['__donnerPresentationTimeline'] = []);
        timeline.push([ Math.round(performance.now() * 10) / 10, $14, $2, $11, $1, $12 ]);
        timeline.splice(0, timeline.length - 512);
      },
      static_cast<double>(frame.serial), static_cast<double>(device.lastSubmittedSerial()),
      static_cast<double>(presentationSubmissions_.pendingCount()),
      static_cast<double>(coalescedPresentationFrames_), static_cast<double>(frame.frameId),
      static_cast<double>(frame.captureId), frame.pointerX, frame.pointerY, frame.mouseDown, frame.inputRepresented, frame.viewportZoom,
      static_cast<double>(device.completedSerial()), static_cast<double>(presentationSubmissions_.oldestSerial()),
      deviceLost, static_cast<int>(admission), frame.dragging);
  MAIN_THREAD_ASYNC_EM_ASM({
    const stats = window['__donnerPendingPresentationStats'];
    if (stats) {
      stats['timeoutSerial'] = $0;
      stats['timeoutAgeMs'] = $1;
      stats['completionConfirmations'] = $2;
      stats['producerGeneration'] = $3;
      stats['admissionSequence'] = $4;
      stats['currentProducer'] = Boolean($5);
      stats['documentGeneration'] = $6;
      stats['frameVersion'] = $7;
      stats['inputSealedAtMs'] = $8 - performance.timeOrigin;
      stats['heldDragSubmissionDeferrals'] = $9;
      stats['submissionLimit'] = $10;
      const previous = window['__donnerPresentationQueueStats'];
      if (previous && previous['completedSerial'] === stats['completedSerial'] &&
          previous['producerGeneration'] === stats['producerGeneration'] &&
          previous['admissionSequence'] === stats['admissionSequence']) {
        stats['completedAtMs'] = previous['completedAtMs'];
      }
      window['__donnerPresentationQueueStats'] = stats;
      window['__donnerPendingPresentationStats'] = null;
    }
  }, static_cast<double>(presentationTimeoutSerial_), static_cast<double>(presentationTimeoutAge_.count()),
      static_cast<double>(presentationCompletionConfirmations_), static_cast<double>(frame.producerGeneration),
      static_cast<double>(frame.admissionSequence), frame.producerGeneration == presentationProducerGeneration_,
      static_cast<double>(frame.documentGeneration), static_cast<double>(frame.frameVersion),
      frame.inputSealedAtEpochMs, static_cast<double>(heldDragSubmissionDeferrals_),
      static_cast<double>(maximumPending));
  // clang-format on
}
#endif

bool EditorWindow::observePresentationCompletion() {
  if (!hasPresentationDevice()) {
    return false;
  }
  auto& device = wgpuState_->framebufferGeodeDevice->runtimeDevice();
#ifdef __EMSCRIPTEN__
  device.pollCompletionOnce();
#endif
  device.poll();
  const auto completed = presentationCompletionProbeForTesting_
                             ? presentationCompletionProbeForTesting_()
                             : device.completedSerial();
  const auto onCompleted = [this](const internal::PresentationSubmissionQueue::Fence& frame) {
    recordCompletedDocumentFrame(frame);
  };
  const std::size_t maximumPending = presentationSubmissionLimit();
#ifdef __EMSCRIPTEN__
  const auto admission = presentationSubmissions_.observe(
      completed, std::chrono::steady_clock::now(),
      [&] {
        if (shouldRecheckOverduePresentation()) {
          ++presentationCompletionConfirmations_;
          // A paused browser can have finished GPU work whose callback has not run yet.
          (void)device.waitForSerial(presentationSubmissions_.oldestSerial(), 0.25);
        }
        return internal::PresentationSubmissionQueue::CompletionObservation{
            device.completedSerial(), std::chrono::steady_clock::now()};
      },
      onCompleted, maximumPending);
#else
  const auto admission =
      presentationSubmissions_.observe(completed, std::chrono::steady_clock::now(),
                                       device.lastProgress(), onCompleted, maximumPending);
#endif
  if (admission == internal::PresentationSubmissionQueue::Admission::TimedOut &&
      presentationTimeoutSerial_ == 0) {
    presentationTimeoutSerial_ = presentationSubmissions_.oldestSerial();
    presentationTimeoutAge_ = presentationSubmissions_.oldestAge(std::chrono::steady_clock::now());
  }
#ifdef __EMSCRIPTEN__
  const bool deviceLost = wgpuState_->framebufferGeodeDevice->isDeviceLost();
  observePresentationDeviceLoss(device);
  publishPresentationStats(device, admission, deviceLost, maximumPending);
#endif
  if (wgpuState_->framebufferGeodeDevice->isDeviceLost()) {
    observePresentationDeviceLoss(device);
    return false;
  }
  if (admission == internal::PresentationSubmissionQueue::Admission::TimedOut) {
#ifdef __EMSCRIPTEN__
    deferOverduePresentation();
#else
    declarePresentationTimeoutLoss(device, presentationTimeoutAge_);
#endif
    return false;
  }
  return admission == internal::PresentationSubmissionQueue::Admission::Ready;
}
#endif

void EditorWindow::pollIdleGpu() {
#ifdef DONNER_EDITOR_WGPU
  if (wgpuState_ == nullptr) {
    return;
  }
#ifdef __EMSCRIPTEN__
  // Both browser contexts are used on this thread. The native render context is worker-owned.
  if (wgpuState_->geodeDevice != nullptr) {
    wgpuState_->geodeDevice->pollIdle();
  }
#endif
  if (wgpuState_->framebufferGeodeDevice != nullptr) {
    wgpuState_->framebufferGeodeDevice->pollIdle();
    if (observePresentationCompletion() && presentationWasDeferred_) {
      presentationWasDeferred_ = false;
      wakeEventLoop();
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
      whole_app_worker::RequestFrame();
#endif
    }
  }
#endif
}

EditorWindow::PresentationProgress EditorWindow::pollDeferredPresentation() {
#ifdef DONNER_EDITOR_WGPU
  if (presentationWasDeferred_ || presentationSubmissions_.pendingCount() != 0) {
    if (!hasPresentationDevice()) {
      return PresentationProgress::Failed;
    }
    auto& device = wgpuState_->framebufferGeodeDevice->runtimeDevice();
#ifdef __EMSCRIPTEN__
    device.pollCompletionOnce();
#endif
    device.poll();
    const auto completed = presentationCompletionProbeForTesting_
                               ? presentationCompletionProbeForTesting_()
                               : device.completedSerial();
    const auto now = std::chrono::steady_clock::now();
    const auto onCompleted = [this](const internal::PresentationSubmissionQueue::Fence& frame) {
      recordCompletedDocumentFrame(frame);
    };
#ifdef __EMSCRIPTEN__
    const auto admission = presentationSubmissions_.observe(
        completed, now, std::nullopt, onCompleted, presentationSubmissionLimit());
#else
    const auto admission = presentationSubmissions_.observe(
        completed, now, device.lastProgress(), onCompleted, presentationSubmissionLimit());
#endif
    if (wgpuState_->framebufferGeodeDevice->isDeviceLost()) {
      observePresentationDeviceLoss(device);
      return PresentationProgress::Failed;
    }
    switch (admission) {
      case internal::PresentationSubmissionQueue::Admission::Ready:
        if (presentationWasDeferred_) {
          return PresentationProgress::Ready;
        }
        return presentationSubmissions_.pendingCount() != 0 ? PresentationProgress::Pending
                                                            : PresentationProgress::Idle;
      case internal::PresentationSubmissionQueue::Admission::Busy:
        return PresentationProgress::Pending;
      case internal::PresentationSubmissionQueue::Admission::TimedOut:
        return timedOutPresentationProgress();
    }
  }
#endif
  return PresentationProgress::Idle;
}

bool EditorWindow::hasIdleGpuWork() const {
#ifdef DONNER_EDITOR_WGPU
  if (wgpuState_ != nullptr) {
    if (presentationSubmissions_.pendingCount() != 0 || presentationWasDeferred_) {
      return true;
    }
#ifdef __EMSCRIPTEN__
    if (wgpuState_->geodeDevice != nullptr && wgpuState_->geodeDevice->hasIdleWork()) {
      return true;
    }
#endif
    return wgpuState_->framebufferGeodeDevice != nullptr &&
           wgpuState_->framebufferGeodeDevice->hasIdleWork();
  }
#endif
  return false;
}

void EditorWindow::wakeEventLoop() {
  wakeEventLoopRequestSerial_.fetch_add(1, std::memory_order_acq_rel);
#ifdef __EMSCRIPTEN__
  // The browser still invokes the lightweight rAF scheduler continuously, but expensive ImGui and
  // swapchain work is event-driven. Worker completion and editor animation paths land here.
  wasmFrameRequested_.store(true, std::memory_order_release);
#else
  glfwPostEmptyEvent();
#endif
}

void EditorWindow::wakeEventLoopForPresentedDocument() {
  wakeEventLoop();
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
  whole_app_worker::RequestFrame();
#endif
  presentedDocumentWakeSerial_.fetch_add(1, std::memory_order_acq_rel);
}

bool EditorWindow::hasQueuedInputEvents() const {
  const ImGuiContext* context = ImGui::GetCurrentContext();
  return context != nullptr && context->InputEventsQueue.Size > 0;
}

void EditorWindow::beginFrame() {
  beginFrameImpl(nullptr);
}

void EditorWindow::beginFrameWithInput(const EditorWindowInputOverride& inputOverride) {
  beginFrameImpl(&inputOverride);
}

namespace {

/// Compute how much of the previous frame's active execution duration exceeded a nominal 60 Hz
/// frame slice, so held-key repeat timers do not absorb a single slow render stall while
/// preserving ImGui's wall-clock `DeltaTime` and `GetTime()` for mouse click timing.
float ComputeExcessFrameExecutionStallSeconds(
    std::optional<std::chrono::steady_clock::time_point> previousFrameBeginTime,
    std::optional<std::chrono::steady_clock::time_point> previousFrameEndTime) {
  if (!previousFrameBeginTime.has_value() || !previousFrameEndTime.has_value()) {
    return 0.0f;
  }
  constexpr float kMaxChargedFrameExecutionSeconds = 1.0f / 60.0f;
  const float previousFrameExecSeconds = std::max(
      0.0f, std::chrono::duration<float>(*previousFrameEndTime - *previousFrameBeginTime).count());
  return std::max(0.0f, previousFrameExecSeconds - kMaxChargedFrameExecutionSeconds);
}

/// Subtract a previous-frame execution stall from `ImGuiIO::DeltaTime` and currently held keys'
/// `DownDuration` immediately after `ImGui::NewFrame()` so `ImGui::GetTime()` and mouse
/// double-click timing stay at wall-clock time while ImGui's typematic repeat interval
/// `[DownDuration - io.DeltaTime, DownDuration]` stays continuous with `DownDurationPrev` and
/// cannot replay an already-consumed repeat tick.
void ApplyPostNewFrameStallClamp(float excessStallSeconds) {
  if (excessStallSeconds <= 0.0f) {
    return;
  }
  ImGuiIO& io = ImGui::GetIO();
  const float boundedDelta = std::max(1e-4f, io.DeltaTime - excessStallSeconds);
  io.DeltaTime = boundedDelta;
  for (ImGuiKeyData& keyData : io.KeysData) {
    if (keyData.Down && keyData.DownDuration > 0.0f && keyData.DownDurationPrev >= 0.0f) {
      float candidate = keyData.DownDurationPrev + boundedDelta;
      if (candidate - boundedDelta < keyData.DownDurationPrev) {
        candidate = std::nextafter(candidate, std::numeric_limits<float>::infinity());
      }
      keyData.DownDuration = candidate;
    }
  }
}

}  // namespace

void EditorWindow::beginFrameImpl(const EditorWindowInputOverride* inputOverride) {
  ZoneScopedN("EditorWindow::beginFrame");
  const auto beginFrameStart = std::chrono::steady_clock::now();
#ifdef DONNER_EDITOR_WGPU
  BeginUiFrame(wgpuState_->uiTextureRegistry.get(), wgpuState_->uiRenderer.get());
#else
  ImGui_ImplOpenGL3_NewFrame();
#endif
  ImGui_ImplGlfw_NewFrame();
#if defined(__EMSCRIPTEN__) && defined(DONNER_EDITOR_WGPU)
  {
    ImGuiIO& io = ImGui::GetIO();
    const double displayScale = CurrentDisplayScale();
    io.DisplaySize =
        ImVec2(static_cast<float>(CanvasCssWidth()), static_cast<float>(CanvasCssHeight()));
    io.DisplayFramebufferScale =
        ImVec2(static_cast<float>(displayScale), static_cast<float>(displayScale));
  }
#endif
  if (frameDisplayScaleOverride_ > 0.0) {
    // The null platform reports a 1:1 framebuffer/window ratio, so ImGui's GLFW
    // backend just reset DisplayFramebufferScale to 1. Restore the emulated
    // HiDPI scale and the matching logical DisplaySize for this frame.
    ImGuiIO& io = ImGui::GetIO();
    int framebufferWidth = 0;
    int framebufferHeight = 0;
    glfwGetFramebufferSize(window_, &framebufferWidth, &framebufferHeight);
    io.DisplaySize = ImVec2(static_cast<float>(framebufferWidth / frameDisplayScaleOverride_),
                            static_cast<float>(framebufferHeight / frameDisplayScaleOverride_));
    io.DisplayFramebufferScale = ImVec2(static_cast<float>(frameDisplayScaleOverride_),
                                        static_cast<float>(frameDisplayScaleOverride_));
  }
  float excessFrameStallSeconds = 0.0f;
  if (inputOverride != nullptr) {
    ApplyInputOverride(*inputOverride);
    lastWallClockDeltaSeconds_ = ImGui::GetIO().DeltaTime;
    if (inputOverride->repeatDeltaSeconds.has_value()) {
      const float boundedRepeat =
          std::max(1e-4f, static_cast<float>(*inputOverride->repeatDeltaSeconds));
      excessFrameStallSeconds = std::max(0.0f, lastWallClockDeltaSeconds_ - boundedRepeat);
    }
  } else {
    lastWallClockDeltaSeconds_ = ImGui::GetIO().DeltaTime;
    excessFrameStallSeconds =
        ComputeExcessFrameExecutionStallSeconds(previousFrameBeginTime_, previousFrameEndTime_);
  }
  previousFrameBeginTime_ = beginFrameStart;
  inputEventsConsumedThisFrame_ = ImGui::GetCurrentContext() != nullptr &&
                                  ImGui::GetCurrentContext()->InputEventsQueue.Size > 0;
  ImGui::NewFrame();
  ApplyPostNewFrameStallClamp(excessFrameStallSeconds);
#ifdef __EMSCRIPTEN__
  // ImGui trickles conflicting transitions such as mouse-down and mouse-up across frames. Preserve
  // that ordering after the browser coalesces both DOM events into one animation-frame wake.
  if (ImGui::GetCurrentContext()->InputEventsQueue.Size > 0) {
    wakeEventLoop();
  }
#endif
  lastBeginFrameMs_ = ElapsedMs(beginFrameStart);
}

void EditorWindow::endFrame() {
  const ScopedHeapDelta hostFrameHeapDelta(MemoryStage::AppHostFrame);
  endFrameImpl(nullptr);
}

svg::RendererBitmap EditorWindow::endFrameAndReadPixels() {
  svg::RendererBitmap readback;
  endFrameImpl(&readback);
  return readback;
}

#ifdef DONNER_EDITOR_WGPU
gpu::Texture EditorWindow::acquirePresentationFrame(int framebufferWidth, int framebufferHeight,
                                                    EditorWindowFrameTiming& timing,
                                                    gpu::SurfaceStatus& status) {
  Vector2i configuredPx(wgpuState_->configuredWidth, wgpuState_->configuredHeight);
  internal::PresentationFrameOutcome outcome = internal::AcquirePresentationFrame(
      wgpuState_->presentation, Vector2i(framebufferWidth, framebufferHeight), configuredPx,
      [this, framebufferWidth, framebufferHeight] {
        return rebuildPresentationSurface(framebufferWidth, framebufferHeight);
      });

  wgpuState_->configuredWidth = configuredPx.x;
  wgpuState_->configuredHeight = configuredPx.y;
  timing.surfaceAcquireMs = outcome.acquireMs;
  status = outcome.status;
  if (outcome.markDeviceLost && wgpuState_->framebufferGeodeDevice != nullptr) {
    // Renderers already watch this flag for a driver-reported loss, so a loss the surface reports
    // reaches them through the same condition instead of needing a path of its own.
    wgpuState_->framebufferGeodeDevice->markDeviceLost(
        "the presentation surface reported the device as lost");
  }
  return std::move(outcome.texture);
}

std::unique_ptr<internal::PresentationSurface> EditorWindow::rebuildPresentationSurface(
    int framebufferWidth, int framebufferHeight) {
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
  // A lost VkSurfaceKHR cannot be replaced without selecting a new physical owner and rebuilding
  // both contexts' pipelines against its format. Later frames cannot retry that rebuild.
  wgpuState_->presentationTerminal = true;
  return nullptr;
#endif
#ifdef __EMSCRIPTEN__
  return RebuildBrowserCanvasSurface(wgpuState_->framebufferGeodeDevice, wgpuState_->surfaceFormat,
                                     wgpuState_->surfaceReadbackEnabled, wgpuState_->surfaceUsage,
                                     framebufferWidth, framebufferHeight);
#else
  // The same staged bringup the constructor runs, against the window that is still here: a
  // surface whose platform object is gone recovers by a fresh handle, and this is where the
  // window hands one over.
  std::unique_ptr<internal::PresentationSurface> replacement =
      internal::CreateEditorPresentationSurface();
  if (wgpuState_->root == nullptr || !replacement->attachToWindow(window_) ||
      !replacement->chooseConfiguration(wgpuState_->surfaceReadbackEnabled)) {
    return nullptr;
  }
  if (replacement->format() != wgpuState_->surfaceFormat) {
    // The renderer's pipelines and the UI backend were compiled for the format the first surface
    // reported, so a replacement presenting a different one is not one either can draw into.
    std::fprintf(stderr, "EditorWindow: the rebuilt surface presents a different format\n");
    return nullptr;
  }
  if (!replacement->attachToDevice(*wgpuState_->framebufferGeodeDevice) ||
      !replacement->configure(framebufferWidth, framebufferHeight)) {
    return nullptr;
  }
  // A replacement narrows its own configuration against what it reports, so what the frame loop
  // believes about the frames it will hand out follows it rather than the surface it replaces.
  wgpuState_->surfaceUsage = replacement->usage();
  return replacement;
#endif
}
#endif

#ifdef DONNER_EDITOR_WGPU
bool EditorWindow::configureFrameTarget(int displayW, int displayH) {
#ifdef __APPLE__
  if (wgpuState_->presentation != nullptr) {
    UpdateMetalLayerBackingScale(window_);
  }
#endif
  // The next acquire rebuilds a lost presentation surface. Never replace a visible canvas with
  // an offscreen target when its surface temporarily disappears.
  if (wgpuState_->presentationRequired && wgpuState_->presentation == nullptr) {
    return true;
  }
  if (displayW == wgpuState_->configuredWidth && displayH == wgpuState_->configuredHeight) {
    return true;
  }
  if (wgpuState_->presentation != nullptr) {
    if (!wgpuState_->presentation->configure(displayW, displayH)) {
      return false;
    }
  } else {
    wgpuState_->offscreenTexture =
        CreateOffscreenTargetTexture(wgpuState_->framebufferGeodeDevice->runtimeDevice(), displayW,
                                     displayH, wgpuState_->surfaceFormat, wgpuState_->surfaceUsage);
    if (!wgpuState_->offscreenTexture.isValid()) {
      return false;
    }
  }
  wgpuState_->configuredWidth = displayW;
  wgpuState_->configuredHeight = displayH;
  return true;
}

bool EditorWindow::drawFrameBelowUi(const gpu::Texture& frameTarget, Vector2i framebufferSizePx,
                                    const Vector2d& framebufferFromLogicalScale, bool hasUnderlay,
                                    bool hasDirect, EditorWindowFrameTiming& timing) {
  if (hasUnderlay || hasDirect) {
    const auto underlayStart = std::chrono::steady_clock::now();
    if (!ClearFrameTarget(wgpuState_->framebufferGeodeDevice->runtimeDevice(), frameTarget,
                          {options_.clearColor[0], options_.clearColor[1], options_.clearColor[2],
                           options_.clearColor[3]})) {
      return false;
    }

    if (hasUnderlay) {
      EditorWindowWgpuRenderTarget underlayTarget{
          .texture = frameTarget,
          .framebufferSizePx = framebufferSizePx,
          .framebufferFromLogicalScale = framebufferFromLogicalScale,
      };
      wgpuUnderlayRenderCallback_(underlayTarget);
      timing.underlayMs = ElapsedMs(underlayStart);
    }
  }

  // The direct pass carries selection/path chrome. It belongs above the
  // document underlay, but below every ImGui surface so menus, popups, and
  // contextual controls remain usable and visually unobstructed.
  if (hasDirect) {
    const auto directStart = std::chrono::steady_clock::now();
    EditorWindowWgpuRenderTarget directTarget{
        .texture = frameTarget,
        .framebufferSizePx = framebufferSizePx,
        .framebufferFromLogicalScale = framebufferFromLogicalScale,
    };
    wgpuDirectRenderCallback_(directTarget);
    timing.directMs = ElapsedMs(directStart);
  }
  return true;
}

bool EditorWindow::recordFrameUi(const gpu::Texture& frameTarget, Vector2i framebufferSizePx,
                                 bool loadExisting, EditorWindowFrameTiming& timing) {
  const auto imguiDrawStart = std::chrono::steady_clock::now();
  if (forceUiPassFailureForTesting_) {
    return false;
  }
  if (wgpuState_->uiRenderer == nullptr) {
    return false;
  }
  {
    ZoneScopedN("EditorWindow::renderUiDrawData");
    // The host-side staging arrays the frame's geometry is packed into only ever grow, so one
    // busy frame sets their size for the rest of the session. Tagged so the large-block table
    // names them instead of listing anonymous multi-megabyte blocks.
    const ScopedAllocTag imguiUploadTag(AllocTag::PresentationUpload);
    if (!RenderUiDrawData(wgpuState_->framebufferGeodeDevice->runtimeDevice(),
                          *wgpuState_->uiRenderer, frameTarget,
                          {static_cast<uint32_t>(framebufferSizePx.x),
                           static_cast<uint32_t>(framebufferSizePx.y)},
                          loadExisting,
                          {options_.clearColor[0], options_.clearColor[1], options_.clearColor[2],
                           options_.clearColor[3]})) {
      return false;
    }
  }
  timing.imguiDrawMs = ElapsedMs(imguiDrawStart);
  return true;
}

bool EditorWindow::recordFrameReadback(const gpu::Texture& frameTarget, const gpu::Buffer& buffer,
                                       uint32_t width, uint32_t height, uint32_t bytesPerRow,
                                       EditorWindowFrameTiming& timing) {
  return RecordRuntimeReadbackCopy(wgpuState_->framebufferGeodeDevice->runtimeDevice(), frameTarget,
                                   buffer, width, height, bytesPerRow, timing);
}

void EditorWindow::readFrameReadback(const gpu::Buffer& buffer, uint64_t byteSize, uint32_t width,
                                     uint32_t height, uint32_t bytesPerRow,
                                     svg::RendererBitmap* destination,
                                     EditorWindowFrameTiming& timing) {
  const geode::GeodeDevice& context = *wgpuState_->framebufferGeodeDevice;
  if (context.isDeviceLost()) {
    // A lost device never completes the map, so asking would only spend the wait's bound on the
    // editor thread.
    return;
  }
  gpu::Device& device = context.runtimeDevice();
  gpu::Result<gpu::BufferMapping> mapping =
      device.mapBufferAsync(buffer, gpu::MapMode::Read, 0, byteSize);
  if (mapping.hasError()) {
    return;
  }
  // The copy completes only after everything queued ahead of it, so the bound is on time without
  // progress: each wait runs until the device's last progress is a whole bound old, and a device
  // that has not progressed meanwhile is the one that stopped answering. A device that does not
  // track progress gives the whole wait the bound. Each look at the map lasts at least one poll
  // interval, so work that has already completed is never declared lost, and at most
  // kProgressLookInterval, so progress made meanwhile is read promptly.
  constexpr std::chrono::milliseconds kProgressLookInterval{10};
  const auto waitStart = std::chrono::steady_clock::now();
  const auto untilStalled = [&] {
    return std::max<std::chrono::steady_clock::duration>(
        device.lastProgress().value_or(waitStart) + wgpuState_->readbackBudget -
            std::chrono::steady_clock::now(),
        std::chrono::steady_clock::duration::zero());
  };
  gpu::MapWaitOutcome outcome = gpu::MapWaitOutcome::TimedOut;
  std::chrono::steady_clock::duration remaining = untilStalled();
  do {
    const std::chrono::steady_clock::duration budget =
        std::clamp<std::chrono::steady_clock::duration>(remaining, geode::kGpuWaitPollInterval,
                                                        kProgressLookInterval);
    const gpu::Result<gpu::MapWaitReport> waited = device.waitForMapping(
        mapping.result(),
        gpu::MapWaitParams{
            std::chrono::duration<double>(geode::kGpuWaitPollInterval).count(),
            std::chrono::duration<double>(budget).count(),
        },
        /*shouldCancel=*/{});
    outcome = waited.hasError() ? gpu::MapWaitOutcome::Failed : waited.result().outcome;
    if (outcome != gpu::MapWaitOutcome::TimedOut) {
      break;
    }
    remaining = untilStalled();
  } while (remaining > std::chrono::steady_clock::duration::zero());
  if (outcome == gpu::MapWaitOutcome::TimedOut) {
    // The runtime leaves a spent budget to its caller. This bound is the editor's, and a map whose
    // work stopped progressing for it means the device stopped answering, so later frames fail at
    // once instead.
    context.markDeviceLostAfterWaitTimeout(
        geode::GpuWaitSite::ReadbackMap,
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              waitStart),
        "editor surface readback map made no progress within the bound");
  } else if (outcome == gpu::MapWaitOutcome::Ready) {
    const auto readbackStart = std::chrono::steady_clock::now();
    const gpu::Result<std::span<const uint8_t>> mapped = device.mappedBytes(mapping.result());
    if (mapped.hasResult()) {
      CopyMappedSurfaceToBitmap(mapped.result().data(), width, height, bytesPerRow,
                                wgpuState_->surfaceFormat, destination);
    }
    timing.readbackMs += ElapsedMs(readbackStart);
  }
  (void)device.unmapBuffer(std::move(mapping).result());
}
#else
void EditorWindow::endFrameGl(svg::RendererBitmap* readback, int displayW, int displayH,
                              EditorWindowFrameTiming& timing) {
  glViewport(0, 0, displayW, displayH);
  glClearColor(options_.clearColor[0], options_.clearColor[1], options_.clearColor[2],
               options_.clearColor[3]);
  glClear(GL_COLOR_BUFFER_BIT);
  {
    ZoneScopedN("ImGui_ImplOpenGL3_RenderDrawData");
    const auto imguiDrawStart = std::chrono::steady_clock::now();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    timing.imguiDrawMs = ElapsedMs(imguiDrawStart);
  }
  if (readback != nullptr && displayW > 0 && displayH > 0) {
    ZoneScopedN("glReadPixels");
    const auto readbackStart = std::chrono::steady_clock::now();
    constexpr int kChannels = 4;
    const std::size_t rowBytes = static_cast<std::size_t>(displayW) * kChannels;
    std::vector<uint8_t> bottomUp(rowBytes * static_cast<std::size_t>(displayH));
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, displayW, displayH, GL_RGBA, GL_UNSIGNED_BYTE, bottomUp.data());
    readback->dimensions = Vector2i(displayW, displayH);
    readback->rowBytes = rowBytes;
    readback->alphaType = svg::AlphaType::Premultiplied;
    readback->pixels.resize(bottomUp.size());
    for (int y = 0; y < displayH; ++y) {
      const uint8_t* src = bottomUp.data() + static_cast<std::size_t>(displayH - 1 - y) * rowBytes;
      uint8_t* dst = readback->pixels.data() + static_cast<std::size_t>(y) * rowBytes;
      std::memcpy(dst, src, rowBytes);
    }
    timing.readbackMs = ElapsedMs(readbackStart);
  }
  {
    ZoneScopedN("glfwSwapBuffers");
    const auto presentStart = std::chrono::steady_clock::now();
    glfwSwapBuffers(window_);
    timing.presentMs = ElapsedMs(presentStart);
  }
}
#endif

namespace {

/// Flattens UI draw data and returns the current framebuffer extent.
/// @param window Native window, unused when the browser owns the canvas.
/// @param timing Receives UI preparation timing and vertex count.
Vector2i RenderFrameDrawData([[maybe_unused]] GLFWwindow* window, EditorWindowFrameTiming& timing) {
  {
    ZoneScopedN("ImGui::Render");
    const auto imguiRenderStart = std::chrono::steady_clock::now();
    // `ImGui::Render` flattens every draw list into `ImDrawData`; the per-list
    // `ImVector<ImDrawVert>` behind it grows and never shrinks.
    const ScopedAllocTag imguiRenderTag(AllocTag::ImGuiDrawLists);
    ImGui::Render();
    timing.imguiRenderMs = ElapsedMs(imguiRenderStart);
    if (const ImDrawData* drawData = ImGui::GetDrawData(); drawData != nullptr) {
      timing.imguiVertexCount = drawData->TotalVtxCount;
    }
  }
#if defined(__EMSCRIPTEN__) && defined(DONNER_EDITOR_WHOLE_APP_WORKER)
  if (const ImDrawData* drawData = ImGui::GetDrawData(); drawData != nullptr) {
    whole_app_worker::PublishImGuiDrawStats(drawData->TotalVtxCount, drawData->TotalIdxCount,
                                            drawData->CmdListsCount);
  } else {
    // Every host frame, including an early surface return, needs fresh draw counts.
    whole_app_worker::PublishImGuiDrawStats(0, 0, 0);
  }
#endif
  int displayW = 0;
  int displayH = 0;
#ifdef __EMSCRIPTEN__
  displayW = CanvasPixelWidth();
  displayH = CanvasPixelHeight();
#else
  glfwGetFramebufferSize(window, &displayW, &displayH);
#endif
  return Vector2i(displayW, displayH);
}

#ifdef DONNER_EDITOR_WGPU
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
/// Defer raw worker GPU batches only while the canvas acquisition is live.
struct BrowserCanvasFrameScope {
  explicit BrowserCanvasFrameScope(bool active) : active_(active) {
    if (active_) {
      gpu::browser::SetBrowserGpuOwnerCanvasFrameActive(true);
    }
  }
  ~BrowserCanvasFrameScope() {
    if (active_) {
      gpu::browser::SetBrowserGpuOwnerCanvasFrameActive(false);
    }
  }
  BrowserCanvasFrameScope(const BrowserCanvasFrameScope&) = delete;
  BrowserCanvasFrameScope& operator=(const BrowserCanvasFrameScope&) = delete;

private:
  bool active_;
};
#endif

/// Computes the scale between this frame's ImGui coordinates and its actual framebuffer.
/// @param size Actual framebuffer extent in pixels.
Vector2d FramebufferFromLogicalScale(Vector2i size) {
  const ImDrawData* data = ImGui::GetDrawData();
  if (data != nullptr && data->DisplaySize.x > 0.0f && data->DisplaySize.y > 0.0f) {
    return Vector2d(static_cast<double>(size.x) / data->DisplaySize.x,
                    static_cast<double>(size.y) / data->DisplaySize.y);
  }
  return Vector2d(1.0, 1.0);
}
#endif

}  // namespace

#ifdef DONNER_EDITOR_WGPU
/// Owns one frame's acquisition, diagnostic setup and retry state until drawing finishes.
struct EditorWindow::GpuFrameSubmission {
  EditorWindow& window;
  Vector2i size;
  EditorWindowFrameTiming& timing;
  svg::RendererBitmap* readback;
  bool& surfaceAcquired;
  bool& surfacePresented;
  bool admitted = false;
  bool completed = false;
#ifdef __EMSCRIPTEN__
  bool publishSmokeStats = false;
  bool requestSmokeReadback = false;
  int smokeRequestId = 0;
  bool smokeHandedOff = true;
  internal::WgpuSurfaceFailureKind failure = internal::WgpuSurfaceFailureKind::Setup;
  std::optional<AsyncSmokeReadbackSetupAttempt> smokeSetup{};
#endif

  ~GpuFrameSubmission() {
#ifdef __EMSCRIPTEN__
    smokeSetup.reset();
    if (!admitted) {
      return;
    }
    auto& state = *window.wgpuState_;
    if (completed) {
      state.consecutiveSurfaceFrameFailures = 0;
      return;
    }
    const auto decision =
        internal::WgpuSurfaceRetryDecisionFor(failure, state.consecutiveSurfaceFrameFailures);
    if (decision.reconfigure) {
      state.configuredWidth = 0;
      state.configuredHeight = 0;
    }
    if (decision.requestFrame) {
      ++state.consecutiveSurfaceFrameFailures;
      window.wakeEventLoop();
    }
#endif
  }

  /// Clears caller-owned output and identifies an explicit browser diagnostic request.
  void initializeReadback() {
    if (readback != nullptr) {
      *readback = svg::RendererBitmap{};
    }
#ifdef __EMSCRIPTEN__
    publishSmokeStats = WgpuReadbackStatsEnabled();
    if (readback == nullptr && publishSmokeStats) {
      smokeRequestId = PeekWgpuReadbackRequest();
    }
#endif
  }

  /// Completes a diagnostic request that has no viable rendering target.
  void failUnavailableReadback() {
#ifdef __EMSCRIPTEN__
    if (smokeRequestId > 0) {
      PublishWgpuReadbackFailure(smokeRequestId);
      WakeWasmEditorForPendingWgpuReadback();
    }
#endif
  }

  /// Arms failure reporting until a requested asynchronous capture owns its completion callback.
  void prepareSmokeReadback() {
#ifdef __EMSCRIPTEN__
    auto& state = *window.wgpuState_;
    requestSmokeReadback =
        smokeRequestId > 0 && !state.smokeReadbackInFlight->load(std::memory_order_acquire);
    smokeHandedOff = !requestSmokeReadback;
    auto& setup = smokeSetup.emplace();
    setup.requestId = smokeRequestId;
    setup.handedOffToMapCallback = &smokeHandedOff;
    setup.alive = state.smokeReadbackAlive;
    setup.consecutiveFailures = state.smokeReadbackConsecutiveFailures;
#endif
  }

  /// Admits the frame before configuring its surface or attempting any diagnostic capture.
  bool prepare() {
    initializeReadback();
    if (!window.hasUsableFrameTarget(size.x, size.y)) {
      failUnavailableReadback();
      return false;
    }
    if (!window.admitFrameSubmission(readback != nullptr)) {
      return false;
    }
    admitted = true;
    prepareSmokeReadback();
    return window.configureFrameTarget(size.x, size.y);
  }

  /// Acquires a window frame, leaving an offscreen target alone when no surface is required.
  /// @param acquiredFrame Receives the surface acquisition owned by the draw scope.
  bool acquireTarget(gpu::Texture& acquiredFrame) {
    if (!window.wgpuState_->presentationRequired) {
      return true;
    }
    gpu::SurfaceStatus status = gpu::SurfaceStatus::Success;
    acquiredFrame = window.acquirePresentationFrame(size.x, size.y, timing, status);
    if (!acquiredFrame.isValid()) {
#ifdef __EMSCRIPTEN__
      failure = internal::WgpuSurfaceFailureKindFor(status);
#endif
      return false;
    }
    surfaceAcquired = true;
    return true;
  }

  /// Copies and maps a caller-requested CPU output; ordinary presentation never enters this path.
  /// @param target The acquired frame or the window's offscreen texture.
  void captureCpuOutput(const gpu::Texture& target) {
    if (readback == nullptr || !SurfaceUsageSupportsReadback(window.wgpuState_->surfaceUsage)) {
      return;
    }
    const auto width = static_cast<uint32_t>(size.x);
    const auto height = static_cast<uint32_t>(size.y);
    const uint32_t bytesPerRow = AlignTextureCopyBytesPerRow(width * 4u);
    const uint64_t bufferSize = static_cast<uint64_t>(bytesPerRow) * height;
    auto buffer = window.wgpuState_->framebufferGeodeDevice->runtimeDevice().createBuffer(
        gpu::BufferDescriptor{"EditorWindowSurfaceReadback", bufferSize,
                              gpu::BufferUsage::CopyDst | gpu::BufferUsage::MapRead});
    if (buffer.hasResult() &&
        window.recordFrameReadback(target, buffer.result(), width, height, bytesPerRow, timing)) {
      window.readFrameReadback(buffer.result(), bufferSize, width, height, bytesPerRow, readback,
                               timing);
    }
  }

  /// Starts the optional diagnostic copy, retaining its completion state beyond this frame.
  /// @param target The acquired frame or the window's offscreen texture.
  void captureSmokeOutput([[maybe_unused]] const gpu::Texture& target) {
#ifdef __EMSCRIPTEN__
    auto& state = *window.wgpuState_;
    if (StartRequestedSmokeReadback(
            requestSmokeReadback, SurfaceUsageSupportsReadback(state.surfaceUsage),
            state.framebufferGeodeDevice, target, static_cast<uint32_t>(size.x),
            static_cast<uint32_t>(size.y), state.surfaceFormat, state.readbackBudget,
            smokeRequestId, state.smokeReadbackInFlight, state.smokeReadbackAlive,
            state.smokeReadbackConsecutiveFailures, timing)) {
      smokeHandedOff = true;
    }
    if (publishSmokeStats && readback != nullptr && !readback->empty()) {
      PublishWgpuReadbackStatsForSmokeTests(*readback);
    }
#endif
  }

  /// Presents only a fully drawn frame and records failure for the bounded browser retry policy.
  /// @param guard Owns the current surface acquisition.
  bool present(internal::SurfacePresentGuard& guard) {
    const auto start = std::chrono::steady_clock::now();
    if (!guard.present()) {
#ifdef __EMSCRIPTEN__
      failure = window.wgpuState_->framebufferGeodeDevice->isDeviceLost()
                    ? internal::WgpuSurfaceFailureKind::Fatal
                    : internal::WgpuSurfaceFailureKind::OutdatedOrLost;
#endif
      return false;
    }
    surfacePresented = surfaceAcquired;
    timing.presentMs = ElapsedMs(start);
    return true;
  }

  /// Draws document content and UI directly into the frame target, then presents it.
  void draw() {
    if (!prepare()) {
      return;
    }
#ifdef DONNER_EDITOR_WHOLE_APP_WORKER
    BrowserCanvasFrameScope canvasScope(window.wgpuState_->presentationRequired);
#endif
    auto& state = *window.wgpuState_;
    auto& device = state.framebufferGeodeDevice->runtimeDevice();
    bool fullFramePresented = false;
    SubmissionFenceCommit fence{.device = device,
                                .queue = window.presentationSubmissions_,
                                .beforeSerial = device.lastSubmittedSerial(),
                                .stamp = window.presentationInputStamp_,
                                .fullFramePresented = fullFramePresented};
    fence.stamp.submittedAt = std::chrono::steady_clock::now();
    fence.stamp.documentGeneration = window.presentationDocumentIdentity_.documentGeneration;
    fence.stamp.frameVersion = window.presentationDocumentIdentity_.frameVersion;
    fence.stamp.producerGeneration = window.presentationProducerGeneration_;
    gpu::Texture acquiredFrame;
    if (!acquireTarget(acquiredFrame)) {
      return;
    }
    const gpu::Texture& target =
        state.presentationRequired ? acquiredFrame : state.offscreenTexture;
    internal::SurfacePresentGuard guard(state.presentation.get());
    const bool hasUnderlay = static_cast<bool>(window.wgpuUnderlayRenderCallback_);
    const bool hasDirect = static_cast<bool>(window.wgpuDirectRenderCallback_);
    if (!window.drawFrameBelowUi(target, size, FramebufferFromLogicalScale(size), hasUnderlay,
                                 hasDirect, timing)) {
      return;
    }
    if (!window.recordFrameUi(target, size, hasUnderlay || hasDirect, timing)) {
      return;
    }
    captureCpuOutput(target);
    captureSmokeOutput(target);
    if (!present(guard)) {
      return;
    }
    fence.stamp.surfacePresented = surfacePresented;
    fullFramePresented = true;
    completed = true;
  }
};
#endif

void EditorWindow::endFrameImpl(svg::RendererBitmap* readback) {
  ZoneScopedN("EditorWindow::endFrame");
  EditorWindowFrameTiming timing;
  const auto endFrameStart = std::chrono::steady_clock::now();
  bool surfaceAcquired = false;
  // Only the complete-draw path sets this; early exits abandon their acquired frame.
  bool surfacePresented = false;
  struct TimingCommit {
    EditorWindowFrameTiming* destination;
    EditorWindowFrameTiming* timing;
    std::optional<std::chrono::steady_clock::time_point>* endTimeDestination;
    std::chrono::steady_clock::time_point start;
    bool* surfaceAcquired;
    bool* surfacePresented;

    ~TimingCommit() {
      const auto now = std::chrono::steady_clock::now();
      *endTimeDestination = now;
      timing->endFrameMs = ElapsedMs(start);
      *destination = *timing;
#if defined(__EMSCRIPTEN__) && defined(DONNER_EDITOR_WHOLE_APP_WORKER)
      whole_app_worker::PublishHostFrameTiming(
          timing->endFrameMs, timing->imguiRenderMs, timing->surfaceAcquireMs, timing->underlayMs,
          timing->imguiDrawMs, timing->directMs, timing->readbackMs, timing->presentMs,
          *surfaceAcquired, *surfacePresented);
#endif
    }
  };
  TimingCommit timingCommit{
      .destination = &lastEndFrameTiming_,
      .timing = &timing,
      .endTimeDestination = &previousFrameEndTime_,
      .start = endFrameStart,
      .surfaceAcquired = &surfaceAcquired,
      .surfacePresented = &surfacePresented,
  };
  const Vector2i framebufferSize = RenderFrameDrawData(window_, timing);
#ifdef DONNER_EDITOR_WGPU
  GpuFrameSubmission frame{*this,    framebufferSize, timing,
                           readback, surfaceAcquired, surfacePresented};
  frame.draw();
#else
  endFrameGl(readback, framebufferSize.x, framebufferSize.y, timing);
#endif
}

void EditorWindow::uploadBitmap(const svg::RendererBitmap& bitmap) {
#ifdef DONNER_EDITOR_WGPU
  (void)bitmap;
  return;
#else
  if (bitmap.pixels.empty() || bitmap.dimensions.x <= 0 || bitmap.dimensions.y <= 0) {
    return;
  }

  if (textureId_ == 0) {
    glGenTextures(1, &textureId_);
  }
  glBindTexture(GL_TEXTURE_2D, textureId_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  const int strideInPixels =
      bitmap.rowBytes > 0 ? static_cast<int>(bitmap.rowBytes / 4) : bitmap.dimensions.x;
  glPixelStorei(GL_UNPACK_ROW_LENGTH, strideInPixels);
  glTexImage2D(GL_TEXTURE_2D, /*level=*/0, GL_RGBA, bitmap.dimensions.x, bitmap.dimensions.y,
               /*border=*/0, GL_RGBA, GL_UNSIGNED_BYTE, bitmap.pixels.data());
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

  textureWidth_ = bitmap.dimensions.x;
  textureHeight_ = bitmap.dimensions.y;
#endif
}

}  // namespace donner::editor::gui
