#pragma once
/// @file

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "donner/editor/FrameCostBreakdown.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/RenderPaneGesture.h"
#include "donner/editor/Tool.h"
#include "donner/editor/ViewportState.h"

namespace donner::editor {

/// Number of UI-frame samples retained in the timing ring.
constexpr std::size_t kFrameHistoryCapacity = 120;

/// Render-pane profiler costs aligned with one UI frame-history sample.
struct FrameProfilerSample {
  /// Time spent starting the current ImGui frame.
  float hostBeginFrameMs = 0.0f;
  /// Time spent ending and presenting the previous host frame.
  float hostPreviousEndFrameMs = 0.0f;
  /// Previous host end-frame time spent in `ImGui::Render`.
  float hostPreviousImguiRenderMs = 0.0f;
  /// Previous host end-frame time spent acquiring the WGPU surface texture.
  float hostPreviousSurfaceAcquireMs = 0.0f;
  /// Previous host end-frame time spent in the document underlay direct pass.
  float hostPreviousUnderlayMs = 0.0f;
  /// Previous host end-frame time spent issuing ImGui backend draw commands.
  float hostPreviousImguiDrawMs = 0.0f;
  /// Previous host end-frame time spent in the overlay/direct append pass.
  float hostPreviousDirectMs = 0.0f;
  /// Previous host end-frame time spent reading the framebuffer back to the CPU.
  float hostPreviousReadbackMs = 0.0f;
  /// Previous host end-frame time spent presenting or swapping the surface.
  float hostPreviousPresentMs = 0.0f;
  /// Early editor-frame bookkeeping before polling renderer results.
  float mainPreparationMs = 0.0f;
  /// Time spent accepting a completed async render result.
  float mainRenderPollMs = 0.0f;
  /// Time spent flushing queued DOM/source mutations.
  float mainDocumentFlushMs = 0.0f;
  /// Time spent refreshing overlay chrome outside normal pane rendering.
  float mainOverlayRefreshMs = 0.0f;
  /// Time spent syncing parse markers and pending source writebacks.
  float mainDocumentSyncMs = 0.0f;
  /// Time spent computing editor pane layout and viewport layout.
  float mainLayoutMs = 0.0f;
  /// Time spent handling global keyboard shortcuts.
  float mainShortcutsMs = 0.0f;
  /// Time spent rendering the menu bar and modal dialogs.
  float mainMenusDialogsMs = 0.0f;
  /// Time spent rendering the XML source pane.
  float mainSourcePaneMs = 0.0f;
  /// Time spent rendering the central document pane widgets.
  float mainRenderPaneMs = 0.0f;
  /// Time spent rendering tree/layer/inspector sidebars.
  float mainSidebarsMs = 0.0f;
  /// Time spent rendering pane splitters and the floating layer panel.
  float mainSplittersMs = 0.0f;
  /// Time spent issuing an end-of-frame document render request.
  float mainEndRenderRequestMs = 0.0f;
  /// Time spent collecting overlay chrome geometry.
  float overlayCaptureMs = 0.0f;
  /// Time spent drawing overlay chrome into a retained overlay payload.
  float overlayDrawMs = 0.0f;
  /// Time spent snapshotting overlay chrome from the renderer.
  float overlaySnapshotMs = 0.0f;
  /// Time spent uploading or registering retained overlay presentation payloads.
  float overlayUploadMs = 0.0f;
  /// Time spent uploading or registering composited content tiles.
  float compositedUploadMs = 0.0f;
  /// Worker time spent rendering transient immediate compositor spans.
  float compositedRenderImmediateMs = 0.0f;
  /// Worker time spent rendering retained cached compositor tiles.
  float compositedRenderCachedMs = 0.0f;
  /// Time spent laying out source-focus ropes.
  float sourceRopeLayoutMs = 0.0f;
  /// Time spent updating source-focus rope simulation/state.
  float sourceRopeUpdateMs = 0.0f;
  /// Time spent issuing source-focus rope draw commands.
  float sourceRopeDrawMs = 0.0f;

  /// Sum of known profiled costs.
  [[nodiscard]] float totalProfiledMs() const;
};

/// Presentation memory retained by the editor texture cache for one UI frame.
struct FrameMemorySample {
  /// Bytes retained by active composited tile textures.
  std::uint64_t activeTileBytes = 0;
  /// Bytes retained by zoom-out overview tile textures.
  std::uint64_t overviewTileBytes = 0;
  /// Bytes retained by retired textures waiting for presentation-frame aging.
  std::uint64_t retiredBytes = 0;
  /// Total bytes directly tracked by the presentation cache.
  std::uint64_t totalTrackedBytes = 0;
  /// Peak tracked bytes observed by the presentation cache.
  std::uint64_t peakTrackedBytes = 0;
  /// Process-lifetime WebGPU texture-create count from the shared Geode device.
  std::uint64_t wgpuLifetimeTextureCreates = 0;
  /// Process-lifetime WebGPU buffer-create count from the shared Geode device.
  std::uint64_t wgpuLifetimeBufferCreates = 0;
};

/// Bounded ring of aligned UI, worker, profiler, and presentation-memory samples.
struct FrameHistory {
  /// ImGui frame delta per UI-thread frame - populated from
  /// `ImGui::GetIO().DeltaTime` by `noteFrameDelta`.
  std::array<float, kFrameHistoryCapacity> deltaMs{};
  /// Async-renderer worker/presentation latency (ms) per UI frame, aligned 1:1
  /// with the matching `deltaMs[]` slot. Holds `0.0f` for frames where no
  /// render result landed (the worker was still busy or nothing was requested);
  /// consumers skip zero entries so the graph doesn't drop to zero between
  /// drags.
  std::array<float, kFrameHistoryCapacity> backendMs{};
  /// Known frame-cost divisions drawn as the color-bar profiler.
  std::array<FrameProfilerSample, kFrameHistoryCapacity> profiler{};
  /// Presentation memory retained by the editor texture cache.
  std::array<FrameMemorySample, kFrameHistoryCapacity> memory{};
  /// Ring slot that receives the next frame sample.
  std::size_t writeIndex = 0;
  /// Number of valid samples currently retained, bounded by capacity.
  std::size_t samples = 0;
  /// Most recent non-zero worker sample, so latched-worker-latency
  /// readers (the numeric readout, sticky-line rendering) have something
  /// to show between render-result landings.
  float lastBackendMs = 0.0f;

  /// Append a new frame sample. The matching `backendMs[]` slot is
  /// reset to 0 ("no worker result this frame"); `setLatestBackendMs`
  /// fills it in if a render result lands during the same UI frame.
  void push(float ms);
  /// Record an async-renderer worker timing for the most
  /// recently pushed frame. Called by `RenderCoordinator::pollRenderResult`
  /// when a new `RenderResult` arrives. No-op if no frame has been pushed
  /// yet. Also updates `lastBackendMs` so UI elements that want to show the
  /// latest measured worker latency have a persistent value.
  void setLatestBackendMs(float ms);
  /// Record the editor render-cost breakdown for the most recently pushed
  /// frame. No-op if no frame has been pushed yet.
  void setLatestFrameCost(const FrameCostBreakdown& cost);
  /// Record presentation-memory counters for the most recently pushed frame.
  /// No-op if no frame has been pushed yet.
  void setLatestMemorySample(const FrameMemorySample& sample);
  /// Return the newest non-zero presentation-memory sample, or zeroes if none exist.
  [[nodiscard]] FrameMemorySample latestNonZeroMemorySample() const;

  /// Return the latest UI-frame duration in milliseconds, or zero when empty.
  [[nodiscard]] float latest() const;
  /// Return the async worker timing that landed on the newest frame, or zero.
  [[nodiscard]] float latestBackend() const;

  /// Return the largest retained UI-frame duration in milliseconds, or zero when empty.
  [[nodiscard]] float max() const;
};

/// Document-space click buffered until the document is available for interaction.
struct PendingClick {
  Vector2d documentPoint;                     //!< Buffered click position in document coordinates.
  std::optional<Vector2d> releasedDragPoint;  //!< Deferred release position of a completed drag.
  /// Modifiers held at that release, for drawing tools that read them at the end of a drag.
  std::optional<MouseModifiers> releasedModifiers;
  MouseModifiers modifiers;  //!< Keyboard modifiers captured with the click.
};

/// Result of consuming render-pane scroll events for one UI frame.
struct ScrollConsumptionResult {
  /// True if at least one event changed the viewport mapping.
  bool viewportChanged = false;
  /// True if at least one consumed event changed the zoom level.
  bool zoomChanged = false;
};

/**
 * Return whether the render pane should show the pan-mode cursor.
 *
 * @param canvasHovered True when the mouse is over the interactive canvas area.
 * @param spaceHeld True while the spacebar pan modifier is held.
 * @param panning True while an active mouse-pan drag is in progress.
 */
[[nodiscard]] bool ShouldShowRenderPanePanCursor(bool canvasHovered, bool spaceHeld, bool panning);

/// Owns viewport/input state for the render pane: zoom/pan, pending click dispatch, and frame
/// timing history.
class ViewportInteractionController {
public:
  /// Return the viewport used for render-pane layout and pointer transforms.
  [[nodiscard]] ViewportState& viewport() { return viewport_; }

  /// Return the viewport used for render-pane layout and pointer transforms.
  [[nodiscard]] const ViewportState& viewport() const { return viewport_; }

  /// Return the bounded history of frame timings and memory samples.
  [[nodiscard]] FrameHistory& frameHistory() { return frameHistory_; }

  /// Return the bounded history of frame timings and memory samples.
  [[nodiscard]] const FrameHistory& frameHistory() const { return frameHistory_; }

  /// Append one UI-frame duration to the timing history.
  /// @param deltaMs Frame duration in milliseconds.
  void noteFrameDelta(float deltaMs) { frameHistory_.push(deltaMs); }

  /// Update pane geometry and optionally retain the document point at its center.
  /// @param paneOrigin Pane origin in logical screen pixels.
  /// @param paneSize Pane size in logical pixels.
  /// @param documentViewBox New document viewBox, or no value to preserve the current document
  /// geometry.
  /// @param preservePaneCenterDocumentPoint Whether layout changes keep the center document point
  /// anchored.
  void updatePaneLayout(const Vector2d& paneOrigin, const Vector2d& paneSize,
                        const std::optional<Box2d>& documentViewBox,
                        bool preservePaneCenterDocumentPoint = false);

  /// Update the physical-to-logical pixel ratio used by the viewport.
  /// @param devicePixelRatio Current display pixel ratio.
  void updateDevicePixelRatio(double devicePixelRatio);
  /// Reset the viewport to 100%.
  ///
  /// @return True if the viewport mapping changed.
  [[nodiscard]] bool resetToActualSize();
  /// Fit the whole document into the unobstructed canvas area.
  ///
  /// @param fitScreenRect Unobstructed canvas area, in screen pixels.
  /// @return True if the viewport mapping changed.
  [[nodiscard]] bool zoomToFit(const Box2d& fitScreenRect);
  /// Show a newly opened document at 100%, or fitted when it is larger than the canvas area.
  ///
  /// @param fitScreenRect Unobstructed canvas area, in screen pixels.
  /// @return True if the viewport mapping changed.
  [[nodiscard]] bool resetToInitialView(const Box2d& fitScreenRect);
  /// Apply a multiplicative zoom around a screen-space focal point.
  ///
  /// @param factor Zoom multiplier.
  /// @param focalScreen Screen-space point that remains anchored.
  /// @return True if the viewport mapping changed.
  [[nodiscard]] bool applyZoom(double factor, const Vector2d& focalScreen);

  /// Update mouse-drag pan state.
  ///
  /// @return True if the viewport mapping changed.
  [[nodiscard]] bool updatePanState(bool paneHovered, bool spaceHeld, bool middleDown,
                                    bool leftDown, const ImVec2& mousePosition);

  /// Return whether a mouse-pan gesture is in progress.
  [[nodiscard]] bool panning() const { return panning_; }

  /// Consume queued trackpad/wheel events.
  ///
  /// @return Viewport mutation summary for the consumed events.
  [[nodiscard]] ScrollConsumptionResult consumeScrollEvents(
      std::vector<RenderPaneScrollEvent>& events, const Box2d& paneRect, bool modalCapturingInput,
      double wheelZoomStep, double panPixelsPerScrollUnit);

  /// Retain a document-space click until it can be dispatched.
  /// @param documentPoint Click position in document coordinates.
  /// @param modifiers Keyboard modifiers captured with the click.
  void bufferPendingClick(const Vector2d& documentPoint, MouseModifiers modifiers);

  /// Return the buffered click, if one is waiting.
  [[nodiscard]] const std::optional<PendingClick>& pendingClick() const { return pendingClick_; }

  /// Preserve the end of a drag released before the renderer grants document access.
  /// @param documentPoint Release position in document coordinates.
  /// @param modifiers Modifiers held at the release, when the tool reads them.
  void finishPendingDrag(const Vector2d& documentPoint,
                         std::optional<MouseModifiers> modifiers = std::nullopt);

  /// Discard the buffered click.
  void clearPendingClick() { pendingClick_.reset(); }

private:
  ViewportState viewport_;
  FrameHistory frameHistory_;
  bool panning_ = false;
  ImVec2 lastPanMouse_ = ImVec2(0.0f, 0.0f);
  std::optional<PendingClick> pendingClick_;
};

}  // namespace donner::editor
