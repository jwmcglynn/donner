#pragma once
/// @file

#define IMGUI_DEFINE_MATH_OPERATORS
// INVARIANT: Include ImGui internals before EditorShell.h brings in imgui.h.
// clang-format off
#include "donner/editor/ImGuiInternalIncludes.h"
// clang-format on

#include <GLFW/glfw3.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/css/Color.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/EditorDockLayout.h"
#include "donner/editor/EditorSampleCatalog.h"
#include "donner/editor/EditorShell.h"
#include "donner/editor/EditorShellInternal.h"
#include "donner/editor/EditorShellPresentation.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/FillStrokeWidget.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/InMemoryClipboard.h"
#include "donner/editor/LayersPanel.h"
#include "donner/editor/PresentedFrameComposer.h"
#include "donner/editor/gui/EditorWindow.h"
#include "donner/editor/gui/ImGuiRuntimeRenderer.h"
#include "donner/editor/gui/UiTextureRegistry.h"
#include "donner/editor/repro/ReplayResourceBudget.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/editor/tests/AsyncTestPolling.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/editor/tests/CompositorDebugPanelTestAccess.h"
#include "donner/editor/tests/ImGuiPopupTestUtils.h"
#include "donner/editor/tests/RenderCoordinatorTestAccess.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/GifEncoder.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#include "donner/svg/renderer/tests/RendererImageTestUtils.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::editor {

inline void PrintTo(SampleThumbnailRenderOutcome outcome, std::ostream* os) {
  switch (outcome) {
    case SampleThumbnailRenderOutcome::Rendered: *os << "Rendered"; return;
    case SampleThumbnailRenderOutcome::FontsPending: *os << "FontsPending"; return;
    case SampleThumbnailRenderOutcome::ResourceLimit: *os << "ResourceLimit"; return;
    case SampleThumbnailRenderOutcome::Cancelled: *os << "Cancelled"; return;
    case SampleThumbnailRenderOutcome::ParseError: *os << "ParseError"; return;
    case SampleThumbnailRenderOutcome::RenderError: *os << "RenderError"; return;
    case SampleThumbnailRenderOutcome::RendererUnavailable: *os << "RendererUnavailable"; return;
  }
}

inline void PrintTo(const SampleThumbnailRenderStats& stats, std::ostream* os) {
  *os << "SampleThumbnailRenderStats{readbackCount=" << stats.readbackCount
      << ", requested=" << stats.requested << ", started=" << stats.started
      << ", completed=" << stats.completed << ", rendered=" << stats.rendered
      << ", cancelled=" << stats.cancelled
      << ", offscreenRendererCreations=" << stats.offscreenRendererCreations
      << ", offscreenRendererConstructionStarts=" << stats.offscreenRendererConstructionStarts
      << ", offscreenRendererConstructionBlocked=" << stats.offscreenRendererConstructionBlocked
      << ", foregroundHandoffWaits=" << stats.foregroundHandoffWaits
      << ", firstAttemptCompleted=" << stats.firstAttemptCompleted << ", pending=" << stats.pending
      << ", active=" << stats.active << ", resultReady=" << stats.resultReady
      << ", lastStageTimings={offscreenAcquireMs=" << stats.lastStageTimings.offscreenAcquireMs
      << ", parseMs=" << stats.lastStageTimings.parseMs
      << ", prepareMs=" << stats.lastStageTimings.prepareMs
      << ", drawMs=" << stats.lastStageTimings.drawMs
      << ", snapshotMs=" << stats.lastStageTimings.snapshotMs
      << ", cancelLatencyMs=" << stats.lastStageTimings.cancelLatencyMs << "}}";
}

constexpr std::string_view kInitialSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="background" width="120" height="80" fill="#ffffff"/>
  <rect id="target" x="10" y="12" width="40" height="24" fill="#3366cc"/>
  <text id="label" x="12" y="60">Donner</text>
</svg>
)svg";

constexpr std::string_view kStyledSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <style>
    .hit { fill: red; stroke: blue; }
  </style>
  <rect id="target" class="hit" x="10" y="12" width="40" height="24"/>
  <circle id="other" cx="80" cy="40" r="10" fill="url(#paint)"/>
  <linearGradient id="paint">
    <stop offset="0" stop-color="red"/>
  </linearGradient>
</svg>
)svg";

constexpr std::string_view kPaintSnapshotSelectionChangeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="first" x="10" y="12" width="40" height="24" fill="#ff0000"/>
  <rect id="second" x="65" y="12" width="40" height="24" fill="#0000ff"/>
</svg>
)svg";

constexpr std::string_view kReferencedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <defs>
    <linearGradient id="paint">
      <stop offset="0" stop-color="red"/>
    </linearGradient>
    <clipPath id="clip">
      <rect width="100" height="60"/>
    </clipPath>
  </defs>
  <rect id="target" x="10" y="12" width="40" height="24" fill="url(#paint)" clip-path="url(#clip)"/>
  <circle id="referrer" cx="80" cy="40" r="10" fill="url(#paint)"/>
</svg>
)svg";

constexpr std::string_view kPaintToolbarSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <defs>
    <linearGradient id="paint">
      <stop offset="0" stop-color="red"/>
    </linearGradient>
  </defs>
  <rect id="local" x="10" y="12" width="20" height="20" fill="url(#paint)" stroke="url(#paint)"/>
  <rect id="missing" x="40" y="12" width="20" height="20" fill="url(#missing)"/>
  <rect id="contextual" x="70" y="12" width="20" height="20" fill="context-fill"/>
  <rect id="styled-none-attribute" x="70" y="42" width="20" height="20"
        fill="context-stroke" style="fill: none"/>
  <rect id="external" x="10" y="42" width="20" height="20"
        fill="url(https://example.invalid/paint.svg#paint)"/>
</svg>
)svg";

constexpr std::string_view kIntrinsicSizeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="160" height="90">
  <rect id="target" width="160" height="90"/>
</svg>
)svg";

/// Content scale every editor shell test window emulates unless a test asks for another.
///
/// The suite runs at 2x on purpose, on every platform. Without a forced scale a hidden macOS window
/// takes the main display's scale while Linux's windowless platform is always 1x, so whether HiDPI
/// was tested depended on the host's display. `EditorShell1xSmokeTest` keeps a small 1x
/// cross-section so regressions at 1x are still caught.
constexpr double kTestContentScale = 2.0;

class EditorShellTestAccess {
public:
  using NativeSaveOutcome = EditorShell::NativeSaveOutcome;

  static void SetAnimationPreview(EditorShell& shell, bool enabled) {
    shell.setAnimationPreview(enabled);
  }
  static void SeekPausedPreview(EditorShell& shell, double seconds) {
    shell.previewPaused_ = true;
    shell.pendingPreviewSeek_ = seconds;
  }
  static void AdvanceAnimationPreview(EditorShell& shell, double nowSeconds,
                                      EditorFrameKind frameKind = EditorFrameKind::Scheduled) {
    shell.advanceAnimationPreview(nowSeconds, frameKind);
  }
  static bool PreviewInputReady(const EditorShell& shell) {
    return shell.animationFramePresented() && !shell.animationResetPending_ &&
           !shell.renderCoordinator_.renderWorker().isBusy();
  }
  static void SetPreviewStart(EditorShell& shell, double seconds) {
    shell.animationPreviewStartSeconds_ = seconds;
  }
  static void ClearPreviewPointer(EditorShell& shell) { shell.resetPreviewPointer(); }
  static void SetPreviewResetPending(EditorShell& shell, bool pending) {
    shell.animationResetPending_ = pending;
  }
  static std::size_t QueuedPreviewEdges(const EditorShell& shell) {
    return shell.previewPointerEdges_.size();
  }
  static void QueuePreviewClick(EditorShell& shell, const svg::SVGElement& target, Vector2d point,
                                const std::vector<svg::SVGElement>& instancePath) {
    for (bool pressed : {true, false}) {
      shell.previewPointerInput_ = {
          .point = point,
          .target = target,
          .instancePath = instancePath,
          .documentGeneration = shell.app_.document().documentGeneration(),
          .pressed = pressed,
          .released = !pressed,
      };
      shell.queuePreviewPointerEdge();
    }
  }
  static void ApplyPreviewInputAt(EditorShell& shell, double nowSeconds) {
    shell.applyPreviewPointerInput(nowSeconds);
  }
  static bool IsAnimationPreview(const EditorShell& shell) { return shell.animationPreview_; }
  static bool ViewportInitialized(const EditorShell& shell) { return shell.viewportInitialized_; }
  static Box2d ToolPaletteRect(const EditorShell& shell) {
    const ViewportState& viewport = shell.interactionController_.viewport();
    return shell.toolPaletteScreenRect(
        ImVec2(static_cast<float>(viewport.paneOrigin.x),
               static_cast<float>(viewport.paneOrigin.y)),
        ImVec2(static_cast<float>(viewport.paneSize.x), static_cast<float>(viewport.paneSize.y)));
  }
  static bool AnimationResetPending(const EditorShell& shell) {
    return shell.animationResetPending_;
  }
  static void HoldAnimationAtStart(EditorShell& shell) {
    shell.animationPreviewStartSeconds_ = std::numeric_limits<double>::max();
  }
  static std::optional<svg::SVGElement> PreviewHoveredElement(const EditorShell& shell) {
    return shell.previewHoveredElement_;
  }
  static std::vector<std::pair<svg::EventType, RcString>> HoverTransition(
      EditorShell& shell, const std::optional<svg::SVGElement>& target,
      const std::vector<svg::SVGElement>& instancePath = {}) {
    std::vector<EditorShell::PreviewMouseDispatch> events;
    shell.collectPreviewHoverEvents(target, events, instancePath);
    std::vector<std::pair<svg::EventType, RcString>> result;
    for (const auto& event : events) {
      result.emplace_back(event.type, event.target.id());
    }
    return result;
  }
  static Box2d AnimationControlRect(const EditorShell& shell) {
    return shell.animationPreviewControlScreenRect();
  }

  static EditorApp& App(EditorShell& shell) { return shell.app_; }
  static const EditorApp& App(const EditorShell& shell) { return shell.app_; }
  static svg::RendererReadbackStats PeekIconRendererReadbacks(const EditorShell& shell) {
    return shell.directOverlayRenderer_ != nullptr
               ? shell.directOverlayRenderer_->peekReadbackStats()
               : svg::RendererReadbackStats{};
  }
#ifndef __EMSCRIPTEN__
  static void InitializeDeferredNativeCursors(EditorShell& shell) {
    shell.initializeDeferredNativeCursors();
  }
  static bool NativeCursorsValid(const EditorShell& shell) {
    return shell.rotateCursorSet_.valid();
  }
  static bool NativeCursorFirstPresentationObserved(const EditorShell& shell) {
    return shell.nativeCursorFirstPresentationObserved_;
  }
  static bool ApplyNativeSelectCursor(EditorShell& shell) {
    return shell.rotateCursorSet_.setSelectCursor();
  }
  static std::optional<EditorCursorVariant> ActiveNativeCursor(const EditorShell& shell) {
    return shell.rotateCursorSet_.activeCursor();
  }
#endif
  static std::size_t PendingHistoryActionCount(const EditorShell& shell) {
    return shell.pendingHistoryActions_.size();
  }

  static void RequestUndo(EditorShell& shell) {
    shell.requestHistoryAction(EditorShell::HistoryAction::Undo);
  }

  static void RequestRedo(EditorShell& shell) {
    shell.requestHistoryAction(EditorShell::HistoryAction::Redo);
  }

  static TextEditor& Source(EditorShell& shell) { return shell.textEditor_; }
  static bool SourceTextSyncPending(const EditorShell& shell) {
    return shell.textEditor_.isTextChanged() ||
           shell.documentSyncController_.hasPendingSourceTextSync();
  }
  static const TextEditor& Source(const EditorShell& shell) { return shell.textEditor_; }

  static ImFont* UiBoldFont(const EditorShell& shell) { return shell.uiFontBold_; }
  static ImFont* CodeFont(const EditorShell& shell) { return shell.codeFont_; }

  static bool RotateCursorSetValid(const EditorShell& shell) {
    return shell.rotateCursorSet_.valid();
  }

  static void RequestFontPreviews(EditorShell& shell, std::vector<std::string> families) {
    shell.visibleFontPreviewFamilies_.insert(families.begin(), families.end());
    shell.requestFontPreviews(families);
  }

  static void PrepareSingleFontPreviewRequest(EditorShell& shell, std::string family) {
    shell.pendingFontPreviews_.clear();
    shell.waitingFontPreviews_.clear();
    shell.fontPreviewInFlight_.reset();
    shell.sampleThumbnailInFlightIndex_.reset();
    shell.fontPreviewBitmaps_.erase(family);
    shell.fontPreviewIdentities_.erase(family);
    RequestFontPreviews(shell, {std::move(family)});
  }

  /// Drops the startup queue of background font previews, so no preview work shares the render
  /// worker with a test's foreground renders.
  static void DropBackgroundFontPreviews(EditorShell& shell) {
    shell.pendingFontPreviews_.clear();
    shell.backgroundFontPreviewFamilies_.clear();
  }

  static std::size_t PendingFontPreviewCount(const EditorShell& shell) {
    return shell.pendingFontPreviews_.size();
  }

  static void PumpPickerPreviews(gui::EditorWindow& window, EditorShell& shell) {
    window.pollIdleGpu();
    shell.prepareFrame();
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
  }

  static void AdvanceVisiblePreviews(EditorShell& shell) { shell.advanceVisiblePreviews(); }

  static void AdvanceFontPreviewGeneration(EditorShell& shell) {
    shell.advanceFontPreviewGeneration();
  }

  static std::size_t RequestedAuxiliaryPreviewCount(const EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker().sampleThumbnailRenderStats().requested;
  }

  static SampleThumbnailRenderStats SampleThumbnailStats(const EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker().sampleThumbnailRenderStats();
  }

  static const std::vector<bool>& SampleThumbnailRegistrationsPending(const EditorShell& shell) {
    return shell.sampleThumbnailRegistrationPending_;
  }

  static const std::vector<bool>& SampleThumbnailRegistrationsFailed(const EditorShell& shell) {
    return shell.sampleThumbnailRegistrationFailed_;
  }

  static std::optional<std::uint64_t> SampleThumbnailPresentationAdmission(
      const EditorShell& shell) {
    return shell.sampleThumbnailPresentationAdmission_;
  }

  static void BeginSampleThumbnailResult(EditorShell& shell, std::size_t index) {
    shell.initializeSampleThumbnailSlots(GetEditorSampleCatalog().size());
    shell.showSamplePicker_ = true;
    shell.visibleSamplePreviewIndices_.insert(index);
    shell.sampleThumbnailInFlightIndex_ = index;
  }

  static void HandleSampleThumbnailResult(EditorShell& shell, SampleThumbnailRenderResult result) {
    result.taskGeneration = shell.previewTaskGeneration_;
    shell.handleAuxiliaryPreviewResult(std::move(result));
  }

  static bool SampleThumbnailLaneDrained(const EditorShell& shell) {
    return shell.sampleThumbnailLaneDrained(SampleThumbnailRenderStats{});
  }

  static std::size_t LayerThumbnailRefreshCount(const EditorShell& shell) {
    return shell.layersPanel_.thumbnailRefreshCount();
  }

  static std::size_t LayerThumbnailRenderAttempts(const EditorShell& shell) {
    return shell.layersPanel_.thumbnailRenderAttemptCount();
  }

  static std::size_t LayerThumbnailCacheInspections(const EditorShell& shell) {
    return shell.layersPanel_.thumbnailCacheInspectionCountForTesting();
  }

  static std::size_t RenderedLayerThumbnailCount(const EditorShell& shell) {
    return shell.layerInspectorStatusForReadback().thumbnailRefreshStats.renderedCount;
  }

  static bool ForegroundPresentationAcknowledged(const EditorShell& shell) {
    return shell.foregroundPresentationAcknowledged();
  }

  static std::optional<gui::EditorWindow::PresentedDocumentFrameIdentity>
  ForegroundPresentationObligation(const EditorShell& shell) {
    return shell.foregroundPresentationObligation_;
  }

  static void SetForegroundPresentationObligation(
      EditorShell& shell, gui::EditorWindow::PresentedDocumentFrameIdentity identity) {
    shell.foregroundPresentationObligation_ = identity;
  }

  static bool MotionTimelineOpen(const EditorShell& shell) { return shell.motionTimelineOpen_; }
  static bool PosingMotionTarget(const EditorShell& shell) { return shell.posingMotionTarget(); }
  static bool MotionPaused(const EditorShell& shell) { return shell.motionPaused_; }
  static bool MotionLoop(const EditorShell& shell) { return shell.motionLoop_; }
  static bool MotionRecording(const EditorShell& shell) { return shell.motionRecording_; }
  static float MotionDockTop(const EditorShell& shell) { return shell.motionDockTop_; }
  static int MotionFrame(const EditorShell& shell) { return shell.motionFrame_; }
  static Box2d MotionActionRect(const EditorShell& shell) { return shell.motionActionRect_; }
  static std::optional<Box2d> CanvasTimelineControlRect(const EditorShell& shell) {
    return shell.canvasTimelineControlScreenRect();
  }
  static const std::vector<MotionHandle>& StageHandles(const EditorShell& shell) {
    return shell.motionHandles_;
  }
  static void ToggleMotionTimeline(EditorShell& shell) { shell.toggleMotionTimeline(); }
  static void SeekMotionFrame(EditorShell& shell, int frame) { shell.seekMotionFrame(frame); }
  static void ToggleMotionPlayback(EditorShell& shell) { shell.toggleMotionPlayback(); }
  static void SetMotionLoop(EditorShell& shell, bool loop) { shell.motionLoop_ = loop; }
  static void SetMotionRecording(EditorShell& shell, bool recording) {
    shell.motionRecording_ = recording;
  }
  static bool HitsActiveMotionTarget(const EditorShell& shell, const Vector2d& documentPoint) {
    return shell.hitActiveMotionTarget(documentPoint);
  }
  static void SelectMotionTarget(EditorShell& shell, svg::SVGElement target) {
    shell.selectMotionTarget(std::move(target));
  }
  static void TickMotionPreviewForTesting(EditorShell& shell, double nowSeconds) {
    shell.tickAnimationPreview(nowSeconds);
  }
  static void SetPreviewClockForTesting(EditorShell& shell, double startSeconds, double lastTime) {
    shell.animationPreviewStartSeconds_ = startSeconds;
    shell.animationPreviewLastTime_ = lastTime;
  }

  static void SetSidebarSnapshotRefreshPending(EditorShell& shell, bool pending) {
    shell.sidebarSnapshotRefreshPending_ = pending;
  }

  static bool SidebarSnapshotRefreshPending(const EditorShell& shell) {
    return shell.sidebarSnapshotRefreshPending_;
  }

  static void InstallFramePresentation(EditorShell& shell,
                                       std::shared_ptr<const FramePresentation> frame) {
    shell.installFramePresentation(std::move(frame));
  }

  static bool InteractionWorkerBusyForStats(const EditorShell& shell) {
    return shell.interactionWorkerBusyForStats();
  }

  static bool HasPendingRenderWorkForIdleStats(const EditorShell& shell) {
    return shell.hasPendingRenderWorkForIdleStats();
  }

  static FormatBarFontPreview FontPreviewForFamily(EditorShell& shell, std::string_view family) {
    return shell.fontPreviewForFamily(family);
  }

  static std::size_t CachedFontPreviewCount(const EditorShell& shell) {
    return shell.fontPreviewBitmaps_.size();
  }

  static std::vector<svg::FontFaceDependency> FontPreviewDependencies(const EditorShell& shell,
                                                                      std::string_view family) {
    const auto it = shell.fontPreviewIdentities_.find(std::string(family));
    return it == shell.fontPreviewIdentities_.end() ? std::vector<svg::FontFaceDependency>{}
                                                    : it->second.dependencies;
  }

  static SampleThumbnailRenderResult PendingSampleFontResult(EditorShell& shell,
                                                             svg::FontFaceDependency dependency,
                                                             std::uint64_t wakeRevision) {
    shell.showSamplePicker_ = true;
    shell.visibleSamplePreviewIndices_.insert(0);
    shell.sampleThumbnailInFlightIndex_ = 0;
    return {.kind = AuxiliaryPreviewKind::Sample,
            .key = 0,
            .taskGeneration = shell.previewTaskGeneration_,
            .fontWakeRevision = wakeRevision,
            .fontDependencies = {std::move(dependency)},
            .outcome = SampleThumbnailRenderOutcome::FontsPending};
  }

  static void ConsumePreviewResult(EditorShell& shell, SampleThumbnailRenderResult result) {
    shell.handleAuxiliaryPreviewResult(std::move(result));
  }

  static void RetryPendingFontPreviews(EditorShell& shell) { shell.retryPendingFontPreviews(); }
  static void UpdateVisiblePreviewTasks(EditorShell& shell) { shell.updateVisiblePreviewTasks(); }
  static void CancelPreviews(EditorShell& shell) { shell.cancelSampleThumbnailGeneration(); }
  static std::size_t PendingSampleFontCount(const EditorShell& shell) {
    return shell.waitingSamplePreviews_.size();
  }
  static std::size_t FinishedSampleCount(const EditorShell& shell) {
    return shell.finishedSamplePreviewIndices_.size();
  }

  static void RememberOutputFonts(EditorShell& shell,
                                  std::span<const svg::FontFaceDependency> dependencies) {
    shell.rememberOutputFontDemand(dependencies);
  }
  static void DrainOutputFonts(EditorShell& shell) { shell.drainOutputFontDemand(); }
  static std::size_t OutputFontDemandCount(const EditorShell& shell) {
    return shell.outputFontDemand_.size();
  }

  static bool TryOpenPath(EditorShell& shell, std::string_view path, std::string* error) {
    return shell.tryOpenPath(path, error);
  }

  static void SetShowSamplePicker(EditorShell& shell, bool visible) {
    shell.showSamplePicker_ = visible;
  }

  static void CaptureSampleThumbnailPixelsForTesting(EditorShell& shell) {
    shell.captureSampleThumbnailPixelsForTesting_ = true;
  }

  static bool ShowSamplePicker(const EditorShell& shell) { return shell.showSamplePicker_; }

  static void RequestNewDocument(EditorShell& shell) { shell.requestNewDocument(); }

  static void SetSessionRecordingNotice(EditorShell& shell, std::string notice) {
    shell.sessionRecordingNotice_ = std::move(notice);
  }

  static void RenderPasteError(EditorShell& shell) { shell.renderPasteError(); }

  static std::optional<float> NextPasteErrorWake(const EditorShell& shell) {
    return shell.nextPasteErrorWake();
  }

  static std::size_t SampleThumbnailCursor(const EditorShell& shell) {
    return shell.sampleThumbnailGenerationCursor_;
  }

  static std::size_t VisibleSamplePreviewCount(const EditorShell& shell) {
    return shell.visibleSamplePreviewIndices_.size();
  }

  static std::size_t SampleThumbnailSlotCount(const EditorShell& shell) {
    return shell.sampleThumbnailBitmaps_.size();
  }

  static std::size_t SampleThumbnailGeneratedCount(const EditorShell& shell) {
    return static_cast<std::size_t>(std::ranges::count(shell.sampleThumbnailReady_, true));
  }

  static SamplePickerThumbnail SampleThumbnailForCard(EditorShell& shell, std::size_t index) {
    bool registrationAvailable = true;
    return shell.sampleThumbnailForCard(index, registrationAvailable);
  }

  static std::optional<svg::RendererBitmap> SampleThumbnailBitmap(const EditorShell& shell,
                                                                  std::size_t index) {
    return shell.sampleThumbnailBitmaps_.at(index);
  }

  static bool TrySavePath(EditorShell& shell, std::string_view path, std::string* error) {
    return shell.trySavePath(path, error);
  }

  static void RequestRevert(EditorShell& shell) { shell.requestRevert(); }

  static bool TryApplyGroupOperation(EditorShell& shell, bool ungroup) {
    return shell.tryApplyGroupOperation(ungroup);
  }

  static void QueueSampleLoad(EditorShell& shell, std::string sampleId) {
    shell.queuePendingSampleLoad(std::move(sampleId));
    shell.showSamplePicker_ = true;
  }

  static void ProcessPendingSampleLoad(EditorShell& shell) { shell.processPendingSampleLoad(); }

  static std::string_view PendingSampleLoad(const EditorShell& shell) {
    return shell.pendingSampleLoadId_;
  }

  static bool PendingSampleLoadNeedsConfirmation(const EditorShell& shell) {
    return shell.pendingSampleLoadNeedsConfirmation_;
  }

  static void ConfirmPendingSampleLoadDiscard(EditorShell& shell) {
    shell.confirmPendingSampleLoadDiscard();
  }

  static void ResetFileDialogInput(EditorShell& shell) { shell.resetFileDialogInput(); }

  static void StageBrowserSave(EditorShell& shell) {
    shell.browserSavedSource_ = std::string(shell.app_.document().document().source());
    shell.browserSaveSessionId_ = shell.documentSessionId_;
    shell.browserSavedFrameVersion_ = shell.app_.document().currentFrameVersion();
  }

  static void CompleteBrowserSave(
      EditorShell& shell, BrowserFileDialog::Status status = BrowserFileDialog::Status::Success) {
    shell.consumeBrowserFileResult(BrowserFileDialog::Result{
        .operation = BrowserFileDialog::Operation::Write,
        .status = status,
        .name = "saved.svg",
    });
  }

  static void RequestSave(EditorShell& shell) { shell.requestSave(); }

  static void RequestSaveAs(EditorShell& shell, std::string error = std::string()) {
    shell.requestSaveAs(std::move(error));
  }

  static void QueueNativeSaveSelection(EditorShell& shell, std::string path) {
    shell.queueNativeSaveSelection(std::move(path));
  }

  static NativeSaveOutcome TryPendingNativeSave(EditorShell& shell, std::string* error) {
    return shell.tryPendingNativeSave(error);
  }

  static std::optional<std::string> PendingNativeSavePath(const EditorShell& shell) {
    return shell.pendingNativeSavePath_;
  }

  static void ExpirePendingNativeSave(EditorShell& shell) {
    shell.pendingNativeSaveDeadline_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  }

  static void RequestExportViewportSvg(EditorShell& shell, bool includeOverlay,
                                       std::string error = std::string()) {
    shell.requestExportViewportSvg(includeOverlay, std::move(error));
  }

  static bool TryExportViewportSvgToPath(EditorShell& shell, std::string_view path,
                                         std::string* error) {
    return shell.trySaveDialogPath(path, error);
  }

  static bool CanUseRecordingControls(const EditorShell& shell) {
    return shell.supportsSessionRecordingControls();
  }

  static void OpenRecordingToolbar(EditorShell& shell) {
    shell.applyMenuActions(MenuBarActions{.openSessionRecording = true});
  }

  static bool CountingDown(const EditorShell& shell) {
    return shell.sessionCountdownEnd_.has_value();
  }

  static bool RecordedLoupe(const EditorShell& shell) {
    return shell.sessionRecording_.toSvg(std::chrono::milliseconds(1000)).find("#1a1d22f6") !=
           std::string::npos;
  }
  static bool SessionHasFrame(const EditorShell& shell) { return !shell.sessionRecording_.empty(); }

  static void ExportSessionRecording(EditorShell& shell) { shell.requestExportSessionRecording(); }

  static bool PendingViewportExport(const EditorShell& shell) {
    return shell.saveTarget_ == EditorShell::SaveTarget::Viewport ||
           shell.saveTarget_ == EditorShell::SaveTarget::ViewportWithOverlay;
  }

  static bool PendingViewportExportOverlay(const EditorShell& shell) {
    return shell.saveTarget_ == EditorShell::SaveTarget::ViewportWithOverlay;
  }

  static bool OpenFileModalRequested(const EditorShell& shell) {
    return shell.dialogPresenter_.openFileModalRequested();
  }

  static bool SaveFileModalRequested(const EditorShell& shell) {
    return shell.dialogPresenter_.saveFileModalRequested();
  }

  static bool AboutPopupRequested(const EditorShell& shell) {
    return shell.dialogPresenter_.aboutPopupRequested();
  }

  static void MaybeLogResourceDiagnostics(EditorShell& shell, const FrameCostBreakdown& frameCost) {
    shell.maybeLogResourceDiagnostics(frameCost);
  }

  static void MaybeLogFrameMissTelemetry(EditorShell& shell, const FrameCostBreakdown& frameCost) {
    shell.maybeLogFrameMissTelemetry(frameCost);
  }

  static bool HighlightSelectionSourceIfNeeded(EditorShell& shell) {
    return shell.highlightSelectionSourceIfNeeded();
  }

  static void UpdateSourceFocusView(EditorShell& shell, bool scrollToSelection) {
    shell.updateSourceFocusView(scrollToSelection);
  }

  static void SetSourceFocusMode(EditorShell& shell, bool enabled) {
    shell.setSourceFocusMode(enabled);
  }

  static void SetSourcePaneVisible(EditorShell& shell, bool visible) {
    shell.setSourcePaneVisible(visible);
    shell.sourcePaneRevealProgress_ = visible ? 1.0f : 0.0f;
  }

  static void RevealSourceRange(EditorShell& shell, SourceByteRange byteRange) {
    shell.revealSourceRange(byteRange);
  }

  static void StageReadyStyleAnnotationsForCurrentSource(EditorShell& shell) {
    std::promise<DetachedStyleSourceAnnotations> promise;
    promise.set_value(DetachedStyleSourceAnnotations{.valid = true});
    shell.styleSourceAnnotationsFuture_ = promise.get_future();
    shell.styleSourceAnnotationPendingDocumentGeneration_ =
        shell.app_.document().documentGeneration();
    shell.styleSourceAnnotationPendingSourceVersion_ =
        shell.app_.document().document().sourceVersion();
    shell.styleSourceDecorationsValid_ = false;
  }

  static void UpdateSourceStyleDecorations(EditorShell& shell) {
    shell.updateSourceStyleDecorations();
  }

  static void UpdateSourceHoverPreview(EditorShell& shell) { shell.updateSourceHoverPreview(); }

  static void RefreshReferenceHighlightSummaryIfNeeded(EditorShell& shell) {
    shell.refreshReferenceHighlightSummaryIfNeeded();
  }

  static void ApplyReferenceHighlightPreview(EditorShell& shell) {
    shell.applyReferenceHighlightPreview();
  }

  static void SetReferenceHighlightChipHovered(EditorShell& shell, bool hovered) {
    shell.setReferenceHighlightChipHovered(hovered);
  }

  static void SetReferenceHighlightActive(EditorShell& shell, bool active) {
    shell.referenceHighlightActive_ = active;
  }

  static Box2d CanvasZoomControlRect(const EditorShell& shell) {
    return shell.canvasZoomControlScreenRect();
  }

  static void ConfigureViewport(EditorShell& shell, const Box2d& documentViewBox) {
    shell.interactionController_.updatePaneLayout(Vector2d(20.0, 30.0), Vector2d(400.0, 260.0),
                                                  documentViewBox);
    (void)shell.interactionController_.resetToActualSize();
  }

  static RenderWorker& Renderer(EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker();
  }
  static RenderWorker& BeginDelayedRender(EditorShell& shell, std::chrono::milliseconds delay) {
    RenderWorker& renderer = shell.renderCoordinator_.renderWorker();
    renderer.setReplayRenderDelayForTesting(delay);
    shell.renderCoordinator_.maybeRequestRender(
        shell.app_, shell.selectTool_, shell.interactionController_.viewport(), &shell.textures_);
    return renderer;
  }

  /// Start a render that holds before it takes the document, so the renderer stays busy until
  /// `ReleaseHeldRender`.
  static RenderWorker& BeginHeldRender(EditorShell& shell) {
    RenderWorker& renderer = shell.renderCoordinator_.renderWorker();
    renderer.setReplayDocumentAccessBlockedForTesting(true);
    shell.renderCoordinator_.maybeRequestRender(
        shell.app_, shell.selectTool_, shell.interactionController_.viewport(), &shell.textures_);
    return renderer;
  }

  /// Run @p edit as a popup edit of control @p valueControl, deferred while the popup cannot edit.
  static void RunPaintPopupEdit(EditorShell& shell, std::function<void()> edit,
                                ImGuiID valueControl) {
    shell.runPaintPopupEdit(std::move(edit), valueControl);
  }

  static void FlushPaintPopupEdit(EditorShell& shell) { shell.flushPaintPopupEdit(); }

  /// Set how many flush rounds a forced popup run gives queued edits before it leaves them.
  static void SetForcedPaintPopupFlushRounds(EditorShell& shell, int rounds) {
    shell.forcedPaintPopupFlushRounds_ = rounds;
  }

  static const std::string& PaintPopupNotice(const EditorShell& shell) {
    return shell.paintPopupNotice_;
  }

  static void RefreshSelectionBoundsCache(EditorShell& shell) {
    shell.renderCoordinator_.refreshSelectionBoundsCache(shell.app_);
  }

  static bool FlushQueuedMutationAndRefreshOverlay(EditorShell& shell) {
    return shell.flushQueuedMutationAndRefreshOverlay();
  }

  static std::size_t DisplayedSelectionBoundsCount(const EditorShell& shell) {
    return shell.renderCoordinator_.selectionBoundsCache().displayedBoundsDoc.size();
  }

  static bool ImmediateChromePlanProduced(const EditorShell& shell) {
    return shell.immediateChromePlanProduced_;
  }

  static std::size_t SelectionChromePathCount(const EditorShell& shell) {
    const std::optional<SelectionChromeSnapshot>& snapshot =
        shell.renderCoordinator_.immediateOverlaySnapshot();
    return snapshot.has_value() ? snapshot->paths.size() : 0u;
  }

  static std::optional<Box2d> SelectionChromeFirstBoundsDoc(const EditorShell& shell) {
    const std::optional<SelectionChromeSnapshot>& snapshot =
        shell.renderCoordinator_.immediateOverlaySnapshot();
    return snapshot.has_value() && !snapshot->aabbsDoc.empty()
               ? std::optional<Box2d>(snapshot->aabbsDoc.front())
               : std::nullopt;
  }

  static std::uint64_t DisplayedDocVersion(const EditorShell& shell) {
    return shell.renderCoordinator_.displayedDocVersion();
  }

  static bool SamplePresentationPending(const EditorShell& shell) {
    return shell.samplePresentationPending_;
  }

  static std::string_view ActiveSampleId(const EditorShell& shell) { return shell.activeSampleId_; }

  static std::optional<std::uint64_t> ImmediateOverlayDocumentVersion(const EditorShell& shell) {
    return shell.renderCoordinator_.immediateOverlayDocumentVersionForDiagnostics();
  }

  static RenderCoordinator& Coordinator(EditorShell& shell) { return shell.renderCoordinator_; }

  static void HoldRenderResultsForPolls(EditorShell& shell, int polls) {
    shell.renderCoordinator_.renderWorker().setReplayResultHoldFramesForTesting(polls);
  }

  static std::vector<svg::SVGElement> ReferenceHighlightElements(const EditorShell& shell) {
    return shell.referenceHighlightElements();
  }

  static std::vector<svg::SVGElement> CombinedSourcePreviewElements(const EditorShell& shell) {
    return shell.combinedSourcePreviewElements();
  }

  static std::optional<StyleFocus> StyleFocusAtSourceOffset(EditorShell& shell,
                                                            std::size_t sourceOffset) {
    return shell.styleFocusAtSourceOffset(sourceOffset);
  }

  static std::optional<StyleFocus> StyleFocusAtSourceCursor(EditorShell& shell) {
    return shell.styleFocusAtSourceCursor();
  }

  static void ApplyPendingDocumentSpaceReplayInput(EditorShell& shell) {
    shell.applyPendingDocumentSpaceReplayInputForTesting();
  }

  static void ApplyReplayAction(EditorShell& shell, const repro::ReproAction& action) {
    shell.applyReplayActionForTesting(action);
  }

  static void ApplyStyleFocus(EditorShell& shell, StyleFocus styleFocus) {
    shell.applyStyleFocus(std::move(styleFocus));
  }

  static void ApplySourcePartition(EditorShell& shell, FocusPartition partition) {
    shell.applySourcePartition(std::move(partition));
  }

  static void OpenRenderPaneContextMenu(EditorShell& shell, const Vector2d& documentPoint) {
    shell.openRenderPaneContextMenu(documentPoint);
  }

  static void RenderRenderPaneContextMenu(EditorShell& shell) {
    shell.renderRenderPaneContextMenu();
  }

  static std::vector<SourceByteRange> SourceHoverRangesForElements(
      const EditorShell& shell, const std::vector<svg::SVGElement>& elements) {
    return shell.sourceHoverRangesForElements(elements);
  }

  static std::optional<Box2d> SelectionSizeChipScreenRect(EditorShell& shell,
                                                          std::string_view label,
                                                          const Vector2d& anchor) {
    return shell.selectionSizeChipScreenRect(
        label, anchor, shell.interactionController_.viewport().imageScreenRect());
  }

  static ImFont* SelectionChipFont(EditorShell& shell) {
    return shell.uiFontBold_ != nullptr ? shell.uiFontBold_ : ImGui::GetFont();
  }

  static std::optional<Box2d> ReferenceHighlightChipScreenRect(EditorShell& shell,
                                                               std::string_view label) {
    return shell.referenceHighlightChipScreenRect(label);
  }

  static std::optional<Vector2d> SelectionChipAnchorScreen(
      EditorShell& shell,
      std::optional<SelectTool::ActiveGesturePreview> activeGesturePreview = std::nullopt) {
    const std::optional<EditorShell::SelectionChipBounds> bounds =
        shell.selectionChipBounds(activeGesturePreview);
    if (!bounds.has_value()) {
      return std::nullopt;
    }

    return bounds->chipAnchorScreen;
  }

  static std::optional<Box2d> SelectionChipScreenBounds(
      EditorShell& shell,
      std::optional<SelectTool::ActiveGesturePreview> activeGesturePreview = std::nullopt) {
    const std::optional<EditorShell::SelectionChipBounds> bounds =
        shell.selectionChipBounds(activeGesturePreview);
    if (!bounds.has_value()) {
      return std::nullopt;
    }

    return bounds->screenBounds;
  }

  static Box2d ToolPaletteScreenRect(EditorShell& shell, const ImVec2& paneOrigin,
                                     const ImVec2& contentRegion) {
    return shell.toolPaletteScreenRect(paneOrigin, contentRegion);
  }

  static bool CanvasHasSelectableElements(EditorShell& shell) {
    return shell.canvasHasSelectableElements();
  }

  static void SelectAllCanvasElements(EditorShell& shell) { shell.selectAllCanvasElements(); }

  static bool SelectionIsAllText(const EditorShell& shell) { return shell.selectionIsAllText(); }

  static void ConvertSelectedTextToOutlines(EditorShell& shell) {
    shell.convertSelectedTextToOutlines();
  }

  static const std::string& LastConvertTextError(const EditorShell& shell) {
    return shell.lastConvertTextError_;
  }

  static void RenderStructuredCssInspector(EditorShell& shell) {
    shell.renderStructuredCssInspector();
  }

  static void UndoStructuredCss(EditorShell& shell) {
    shell.applyMenuHistoryActions(MenuBarActions{.undo = true}, /*sourcePaneFocused=*/false);
    std::ignore = shell.app_.flushFrame();
    shell.documentSyncController_.applyPendingWritebacks(shell.app_, shell.selectTool_,
                                                         shell.textEditor_);
  }

  static ImVec2 SourceLinePoint(const EditorShell& shell, int line, bool gutter) {
    const auto& source = shell.textEditor_;
    return {source.uiCursorPos_.x + source.textStart_ +
                (gutter ? -8.0f * source.uiScale_ : source.charAdvance_.x),
            source.uiCursorPos_.y + (static_cast<float>(line) + 0.5f) * source.charAdvance_.y};
  }

  static void RenderSourcePane(EditorShell& shell, float paneOriginY, float paneHeight,
                               float paneWidth, ImFont* codeFont) {
    shell.renderSourcePane(/*paneOriginX=*/0.0f, paneOriginY, paneHeight, paneWidth, codeFont);
  }

  static void RenderRenderPane(EditorShell& shell, const Vector2d& renderPaneOrigin,
                               const Vector2d& renderPaneSize, ImGuiWindowFlags paneFlags) {
    // INVARIANT: Position the standalone Render window explicitly because this test has no
    // DockSpace.
    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(renderPaneOrigin.x), static_cast<float>(renderPaneOrigin.y)),
        ImGuiCond_Always);
    ImGui::SetNextWindowSize(
        ImVec2(static_cast<float>(renderPaneSize.x), static_cast<float>(renderPaneSize.y)),
        ImGuiCond_Always);
    shell.renderRenderPane(paneFlags | ImGuiWindowFlags_NoSavedSettings);
  }

  static void RenderFillStrokeToolbarWidget(EditorShell& shell) {
    shell.renderFillStrokeToolbarWidget();
  }
  static const PaintPopupController& PaintPopup(const EditorShell& shell) {
    return shell.paintPopup_;
  }
  static Box2d PaintRampRect(const EditorShell& shell) { return shell.paintRampRect_; }
  static void PollAuxiliaryPreviewResult(EditorShell& shell) { shell.pollAuxiliaryPreviewResult(); }
  static bool GradientRampPreviewSettled(const EditorShell& shell) {
    return shell.gradientRampPreview_.has_value() && !shell.gradientRampInFlight_.has_value();
  }
  static bool GradientRampPreviewInFlight(const EditorShell& shell) {
    return shell.gradientRampInFlight_.has_value();
  }
  /// Texture of the landed ramp preview, uploading it if needed.
  static ImTextureID GradientRampPreviewTexture(EditorShell& shell) {
    if (!shell.gradientRampPreview_.has_value()) {
      return ImTextureID{};
    }
    return shell.gradientRampTextures_
        .uploadThumbnail(shell.gradientRampPreview_->key, shell.gradientRampPreview_->bitmap)
        .texture;
  }
  /// Answer the ramp preview on the auxiliary lane with a render error.
  static void FailGradientRampPreview(EditorShell& shell) {
    ASSERT_TRUE(shell.gradientRampInFlight_.has_value());
    SampleThumbnailRenderResult result;
    result.kind = AuxiliaryPreviewKind::GradientRamp;
    result.key = *shell.gradientRampInFlight_;
    result.taskGeneration = shell.previewTaskGeneration_;
    result.outcome = SampleThumbnailRenderOutcome::RenderError;
    shell.handleAuxiliaryPreviewResult(std::move(result));
  }

  static std::uint64_t ToolbarLiveSelectionIdentityReads(const EditorShell& shell) {
    return shell.toolbarLiveSelectionIdentityReadsForTesting_;
  }

  static void RenderToolPalette(EditorShell& shell, const ImVec2& paneOrigin,
                                const ImVec2& contentRegion) {
    shell.renderToolPalette(paneOrigin, contentRegion);
  }

  static void RenderSourcePaneSplitter(EditorShell& shell, float windowWidth, float paneOriginY,
                                       float paneHeight, float sourcePaneWidth) {
    shell.renderSourcePaneSplitter(windowWidth, paneOriginY, paneHeight, sourcePaneWidth);
  }

  static void RenderLayerPanelContents(EditorShell& shell) { shell.renderLayerPanelContents(); }

  static void RenderEditingScopeBreadcrumb(EditorShell& shell) {
    shell.renderEditingScopeBreadcrumb();
  }

  static bool ExitEditingScope(EditorShell& shell) { return shell.exitEditingScope(); }

  static bool EditPaintDefinition(EditorShell& shell) { return shell.editPaintDefinition(); }

  static void RefreshPaintPopup(EditorShell& shell, PaintProperty property) {
    shell.paintPopup_.refresh(shell.app_, property);
  }

  static void RenderReferenceHighlightChip(EditorShell& shell) {
    shell.renderReferenceHighlightChip();
  }

  static void RenderSelectionSizeChip(
      EditorShell& shell, const SelectionTransformHandleIntent& hoverTransformIntent,
      const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview) {
    shell.renderSelectionSizeChip(hoverTransformIntent, activeGesturePreview);
  }

  static void ApplyMenuActions(EditorShell& shell, const MenuBarActions& actions) {
    shell.applyMenuActions(actions);
  }

  static void ApplyMenuHistoryActions(EditorShell& shell, const MenuBarActions& actions,
                                      bool sourcePaneFocused) {
    shell.applyMenuHistoryActions(actions, sourcePaneFocused);
  }

  static void UseInMemoryShapeClipboard(EditorShell& shell) {
    shell.shapeClipboard_ = std::make_unique<InMemoryClipboard>();
  }

  static void ClearShapeClipboard(EditorShell& shell) { shell.shapeClipboard_.reset(); }

  static void SetShapeClipboardText(EditorShell& shell, std::string_view text) {
    ASSERT_NE(shell.shapeClipboard_, nullptr);
    shell.shapeClipboard_->setText(text);
  }

  static std::string ShapeClipboardText(const EditorShell& shell) {
    return shell.shapeClipboard_ != nullptr ? shell.shapeClipboard_->getText() : std::string();
  }

  static bool ShapeClipboardHasText(const EditorShell& shell) {
    return shell.shapeClipboard_ != nullptr && shell.shapeClipboard_->hasText();
  }

  static void CopySelectedShapesToClipboard(EditorShell& shell) {
    shell.copySelectedShapesToClipboard();
  }

  static void CutSelectedShapesToClipboard(EditorShell& shell) {
    shell.cutSelectedShapesToClipboard();
  }

  static void PasteShapesFromClipboard(EditorShell& shell, bool inFront) {
    shell.pasteShapesFromClipboard(inFront);
  }

  static void HandleGlobalShortcuts(EditorShell& shell) {
    // INVARIANT: Direct shortcut-dispatch tests must populate the same idle-frame snapshots that
    // runFrame establishes before dispatch.
    shell.cachedCanvasHasSelectableElements_ = shell.canvasHasSelectableElements();
    shell.cachedSelectionIsAllText_ = shell.selectionIsAllText();
    shell.handleGlobalShortcuts();
  }

  static std::size_t XrayCandidateCount(const EditorShell& shell) {
    return shell.xray_.candidates.size();
  }

  static bool XrayMatchesIdentityOffset(const EditorShell& shell, std::uint64_t generationOffset,
                                        std::uint64_t versionOffset) {
    const PresentationIdentity identity{
        .documentGeneration = shell.xray_.generation + generationOffset,
        .version = shell.xray_.version + versionOffset,
    };
    return shell.xrayPresentationMatches(identity);
  }

  static bool ActiveToolIsDirectSelect(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::DirectSelect;
  }

  static bool ActiveToolIsSelect(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Select;
  }

  static bool ActiveToolIsPen(const EditorShell& shell) { return shell.activeTool_ == ToolId::Pen; }

  static bool ActiveToolIsText(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Text;
  }

  static bool ActiveToolIsEyedropper(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Eyedropper;
  }

  static ToolId ActiveTool(const EditorShell& shell) { return shell.activeTool_; }

  static bool ToolDragActive(const EditorShell& shell) { return shell.dragTool() != nullptr; }

  static bool PenIsDrafting(const EditorShell& shell) { return shell.penTool_.isDrafting(); }

  static std::optional<svg::SVGElement> LockedRejectionFlashElement(const EditorShell& shell) {
    const std::optional<SelectTool::LockedRejectionFlash> flash =
        shell.selectTool_.lockedRejectionFlash();
    return flash.has_value() ? std::make_optional(flash->element) : std::nullopt;
  }

  static bool ActiveToolIsBone(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Bone;
  }

  static void SeedBoneRigDraft(EditorShell& shell) {
    shell.boneRigDraft_ = BoneRigDraft{
        .startDoc = Vector2d(10.0, 10.0), .endDoc = Vector2d(30.0, 10.0), .active = true};
  }

  static bool HasBoneRigDraft(const EditorShell& shell) { return shell.boneRigDraft_.has_value(); }

  static RotateCursorSet& CursorSet(EditorShell& shell) { return shell.rotateCursorSet_; }

  static bool ArmEyedropper(EditorShell& shell, bool stroke) {
    return shell.armEyedropper(stroke ? EditorShell::PaintTarget::Stroke
                                      : EditorShell::PaintTarget::Fill);
  }

  static void CancelEyedropper(EditorShell& shell, bool restorePreviousTool) {
    shell.cancelEyedropper(restorePreviousTool);
  }

  static void ApplySampledColor(EditorShell& shell, bool stroke, const css::RGBA& color) {
    shell.applyPaintColor(
        stroke ? EditorShell::PaintTarget::Stroke : EditorShell::PaintTarget::Fill, color,
        /*recordUndo=*/true);
  }

  static bool EyedropperTargetsStroke(const EditorShell& shell) {
    return shell.eyedropperTarget_ == EditorShell::PaintTarget::Stroke;
  }

  static bool ActivePaintTargetIsStroke(const EditorShell& shell) {
    return shell.activePaintTarget_ == EditorShell::PaintTarget::Stroke;
  }

  static bool EyedropperCaptureEnabled(const EditorShell& shell) {
    return shell.renderCoordinator_.documentPixelCaptureEnabled();
  }

  static void RestartEyedropperCapture(EditorShell& shell) {
    shell.renderCoordinator_.setDocumentPixelCaptureEnabled(false);
    shell.renderCoordinator_.setDocumentPixelCaptureEnabled(true);
  }

  static bool EyedropperCaptureRequestPending(const EditorShell& shell) {
    return shell.renderCoordinator_.requestedPixelCapture_.has_value();
  }

  static void SetExpiredEyedropperCanvasCommitWake(EditorShell& shell) {
    shell.renderCoordinator_.pixelCaptureCanvasCommitDue_ =
        shell.renderCoordinator_.schedulingNow() - std::chrono::milliseconds(1);
  }

  static void ExpireViewportSettleWake(EditorShell& shell) {
    shell.viewportInitialized_ = true;
    shell.showSamplePicker_ = false;
    shell.samplePresentationPending_ = false;
    shell.renderCoordinator_.viewportSettleDue_ =
        shell.renderCoordinator_.schedulingNow() - std::chrono::milliseconds(1);
  }

  static void QueueIdleRenderRefresh(EditorShell& shell) { shell.queueIdleRenderRefreshIfNeeded(); }

  static void PrepareZoomedOverviewInfillWithoutOverview(EditorShell& shell) {
    shell.viewportInitialized_ = true;
    shell.showSamplePicker_ = false;
    shell.samplePresentationPending_ = false;
    shell.interactionController_.updatePaneLayout(Vector2d(20.0, 30.0), Vector2d(400.0, 260.0),
                                                  Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0));
    shell.interactionController_.viewport().zoom = 8.0;
  }

  static bool NeedsOverviewInfill(EditorShell& shell) {
    return shell.renderCoordinator_.needsOverviewInfillForViewport(
        shell.app_, shell.interactionController_.viewport().rasterViewport(),
        shell.selectTool_.activeDragPreview().has_value(), &shell.textures_);
  }

  static std::optional<float> ViewportRenderWake(EditorShell& shell) {
    return shell.nextViewportRenderWakeSeconds();
  }

  static bool EyedropperCanvasCommitWakePending(const EditorShell& shell) {
    return shell.renderCoordinator_.pixelCaptureCanvasCommitDue_.has_value();
  }

  static const DocumentPixelCapture* PixelCapture(const EditorShell& shell) {
    return shell.renderCoordinator_.documentPixelCaptureFor(shell.app_,
                                                            shell.viewportForReadback());
  }

  static bool TextToolIsEditing(const EditorShell& shell) { return shell.textTool_.isEditing(); }

  static bool FormatBarShouldShow(const EditorShell& shell) { return shell.formatBarShouldShow(); }

  static FormatBarState ComputeFormatBarState(EditorShell& shell) {
    return shell.computeFormatBarState();
  }

  static void ApplyFormatBarActions(EditorShell& shell, const FormatBarState& state,
                                    const FormatBarActions& actions) {
    shell.applyFormatBarActions(state, actions);
  }

  static bool CommitTextEditing(EditorShell& shell) { return shell.textTool_.commit(shell.app_); }

  static void ToggleTextBold(EditorShell& shell) { shell.textTool_.toggleBold(shell.app_); }
  static void ToggleTextItalic(EditorShell& shell) { shell.textTool_.toggleItalic(shell.app_); }
  static void ToggleTextUnderline(EditorShell& shell) {
    shell.textTool_.toggleUnderline(shell.app_);
  }

  static std::size_t TextToolCaretIndex(const EditorShell& shell) {
    return shell.textTool_.caretIndex();
  }

  static SelectionChromeDetail SelectionChromeDetailForActiveTool(const EditorShell& shell) {
    return shell.selectionChromeDetailForActiveTool();
  }

  static bool PenToolIsDrafting(const EditorShell& shell) { return shell.penTool_.isDrafting(); }

  static std::shared_ptr<const Path> PenPreviewPath(const EditorShell& shell) {
    return shell.penTool_.previewPath();
  }

  static bool PenToolIsDraggingAnchor(const EditorShell& shell) {
    return shell.penTool_.isDraggingAnchor();
  }

  static const std::string& PenToolActivePathData(const EditorShell& shell) {
    return shell.penTool_.activePathData();
  }

  static bool PenDragFlushedThisFrame(const EditorShell& shell) {
    return shell.penDragFlushedThisFrame_;
  }

  static bool SelectToolIsDragging(const EditorShell& shell) {
    return shell.selectTool_.isDragging();
  }

  static bool SelectToolIsMarqueeing(const EditorShell& shell) {
    return shell.selectTool_.isMarqueeing();
  }

  static bool BeginSelectedShapeDrag(EditorShell& shell, const Vector2d& documentPoint,
                                     const Box2d& selectionBounds) {
    const std::array<Box2d, 1> bounds = {selectionBounds};
    return shell.selectTool_.tryStartRedragOnSelected(shell.app_, documentPoint, MouseModifiers{},
                                                      bounds);
  }

  static bool MoveSelectedShapeDrag(EditorShell& shell, const Vector2d& documentPoint) {
    shell.selectTool_.onMouseMove(shell.app_, documentPoint, /*buttonHeld=*/true);
    return shell.flushInteractiveDragMutationAndRequestRender();
  }

  static void UpdateSelectionDrag(EditorShell& shell) {
    shell.updateRenderPaneSelectionDrag(false,
                                        shell.interactionController_.viewport().pixelsPerDocUnit());
  }

  static void EndSelectedShapeDrag(EditorShell& shell, const Vector2d& documentPoint) {
    shell.selectTool_.onMouseUp(shell.app_, documentPoint);
  }

  static void BufferPendingClick(EditorShell& shell, const Vector2d& documentPoint,
                                 MouseModifiers modifiers = MouseModifiers{}) {
    shell.interactionController_.bufferPendingClick(documentPoint, modifiers);
  }

  static bool HasPendingClick(const EditorShell& shell) {
    return shell.interactionController_.pendingClick().has_value();
  }

  static bool RendererBusy(const EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker().isBusy();
  }

  static int RenderRequestsPosted(const EditorShell& shell) {
    return shell.renderCoordinator_.lastFrameCostBreakdown().renderRequestsPosted;
  }

  static std::optional<RenderAttemptIdentity> LastPostedAttempt(const EditorShell& shell) {
    return RenderCoordinatorTestAccess::lastPostedAttempt(shell.renderCoordinator_);
  }

  static void SetPendingSelectClickStartSeconds(EditorShell& shell, double seconds) {
    shell.pendingSelectClickStartSeconds_ = seconds;
  }

  static bool RequestRenderAtEndOfFrame(const EditorShell& shell) {
    return shell.requestRenderAtEndOfFrame_;
  }

  static void ClearRequestRenderAtEndOfFrame(EditorShell& shell) {
    shell.requestRenderAtEndOfFrame_ = false;
  }

  static void ApplyDeferredRenderRequest(EditorShell& shell) { shell.applyDeferredRenderRequest(); }

  static void SetRequestRenderAtEndOfFrame(EditorShell& shell) {
    shell.requestRenderAtEndOfFrame_ = true;
  }

  static void RequestPresentationRefresh(EditorShell& shell) {
    shell.renderCoordinator_.requestPresentationRefresh();
  }

  static void RenderSidebars(EditorShell& shell) { shell.renderSidebars(); }

  static std::size_t VisibleLayerRowCount(const EditorShell& shell) {
    return shell.layersPanel_.visibleRowCount();
  }

  static const std::optional<LayersPanel::FooterLayout>& LayersFooterLayout(
      const EditorShell& shell) {
    return shell.layersPanel_.footerLayout();
  }

  static LayersPanel& Layers(EditorShell& shell) { return shell.layersPanel_; }

  static CompositorDebugPanel& DiagnosticPanel(EditorShell& shell) {
    return shell.compositorDebugPanel_;
  }

  static void SetShowCompositorDebugPanel(EditorShell& shell, bool value) {
    shell.showCompositorDebugPanel_ = value;
  }

  static bool ShowCompositorDebugPanel(const EditorShell& shell) {
    return shell.showCompositorDebugPanel_;
  }

  static PerfOverlayMode GetPerfOverlayMode(const EditorShell& shell) {
    return shell.perfOverlayMode_;
  }

  static void SetDockLayoutLocked(EditorShell& shell, bool value) {
    shell.dockLayoutLocked_ = value;
  }

  static bool DockLayoutLocked(const EditorShell& shell) { return shell.dockLayoutLocked_; }

  static void RequestDockLayoutReset(EditorShell& shell) { shell.dockLayoutResetRequested_ = true; }

  static bool DockLayoutResetRequested(const EditorShell& shell) {
    return shell.dockLayoutResetRequested_;
  }

  static const EditorAdaptiveUiLayout& AdaptiveUiLayout(const EditorShell& shell) {
    return shell.adaptiveUiLayout_;
  }

  static void SetAdaptiveUiLayout(EditorShell& shell, const EditorAdaptiveUiLayout& layout) {
    shell.adaptiveUiLayout_ = layout;
  }

  static void SetCompactPanelVisible(EditorShell& shell, bool visible) {
    shell.compactPanelVisible_ = visible;
  }

  static bool CompactPanelVisible(const EditorShell& shell) { return shell.compactPanelVisible_; }

  static bool CompactInspectorSheet(const EditorShell& shell) {
    return shell.compactInspectorSheet_;
  }

  static bool SourcePaneVisible(const EditorShell& shell) { return shell.sourcePaneVisible_; }
  static std::optional<Box2d> LoadFailureRevealButtonRect(const EditorShell& shell) {
    return shell.loadFailureRevealButtonRect_;
  }
  static float SourcePaneWidth(const EditorShell& shell) { return shell.sourcePaneWidth_; }
  static void SetSourcePaneWidth(EditorShell& shell, float value) {
    shell.sourcePaneWidth_ = value;
  }
  static bool SourceFocusMode(const EditorShell& shell) { return shell.sourceFocusMode_; }
  static bool SourceFocusOriginatedInStyle(const EditorShell& shell) {
    return shell.sourceFocusOriginatedInStyle_;
  }
  static bool SourceSelectionOriginatedInText(const EditorShell& shell) {
    return shell.sourceSelectionOriginatedInText_;
  }
  static void SetSourceSelectionOriginatedInText(EditorShell& shell, bool value) {
    shell.sourceSelectionOriginatedInText_ = value;
  }
  static bool PreserveSourceEditFocusCursor(const EditorShell& shell) {
    return shell.preserveSourceEditFocusCursor_;
  }
  static void SetPreserveSourceEditFocusCursor(EditorShell& shell, bool value) {
    shell.preserveSourceEditFocusCursor_ = value;
  }
  static const ReferenceHighlightSummary& ReferenceSummary(const EditorShell& shell) {
    return shell.referenceHighlightSummary_;
  }
  static bool ReferenceHighlightActive(const EditorShell& shell) {
    return shell.referenceHighlightActive_;
  }
  static bool ReferenceHighlightChipHovered(const EditorShell& shell) {
    return shell.referenceHighlightChipHovered_;
  }
  static bool StyleSourceDecorationsValid(const EditorShell& shell) {
    return shell.styleSourceDecorationsValid_;
  }
  static std::size_t StyleSourceContributionCount(const EditorShell& shell) {
    return shell.styleSourceContributions_.size();
  }
  static std::uint64_t StyleSourceDecorationDocumentGeneration(const EditorShell& shell) {
    return shell.styleSourceDecorationDocumentGeneration_;
  }
  static std::optional<Vector2d> RenderContextMenuDocumentPoint(const EditorShell& shell) {
    return shell.renderContextMenuDocumentPoint_;
  }
  static bool RenderContextMenuOpenRequested(const EditorShell& shell) {
    return shell.renderContextMenuOpenRequested_;
  }
  static bool RenderContextMenuHasHitElement(const EditorShell& shell) {
    return shell.renderContextMenuHitElement_.has_value();
  }
  static std::size_t LastReferenceHighlightSelectionSize(const EditorShell& shell) {
    return shell.lastReferenceHighlightSelection_.size();
  }
  static void NoteFrameDelta(EditorShell& shell, float deltaMs) {
    shell.interactionController_.noteFrameDelta(deltaMs);
  }
  static std::uint64_t ResourceDiagnosticsFrame(const EditorShell& shell) {
    return shell.resourceDiagnosticsFrame_;
  }
  static bool FrameMissTelemetryWriteErrorLogged(const EditorShell& shell) {
    return shell.frameMissTelemetryWriteErrorLogged_;
  }

  static std::uint64_t UploadPresentationBitmapDeviceId(EditorShell& shell) {
    svg::RendererBitmap bitmap;
    bitmap.dimensions = Vector2i(1, 1);
    bitmap.rowBytes = 4u;
    bitmap.pixels = {0x11u, 0x22u, 0x33u, 0xFFu};
    RenderResult::CompositedTile tile;
    tile.id = "ui-device-probe";
    tile.kind = RenderResult::CompositedTile::Kind::Immediate;
    tile.generation = 1;
    tile.bitmapDimsPx = bitmap.dimensions;
    tile.rasterCanvasSize = bitmap.dimensions;
    tile.bitmapDimsDoc = Vector2d(1.0, 1.0);
    tile.bitmap = std::move(bitmap);
    RenderResult::CompositedPreview preview;
    preview.tiles.push_back(std::move(tile));
    shell.textures_.uploadComposited(preview);
    if (shell.textures_.tiles().size() != 1u ||
        shell.textures_.tiles().front().textureSnapshot == nullptr) {
      return 0;
    }
    const auto* snapshot = static_cast<const svg::RendererGeodeTextureSnapshot*>(
        shell.textures_.tiles().front().textureSnapshot.get());
    return snapshot->deviceId();
  }

  static GlTextureCache& ThumbnailTextures(EditorShell& shell) { return shell.thumbnailTextures_; }
  static GlTextureCache& SampleThumbnailTextures(EditorShell& shell) {
    return shell.sampleThumbnailTextures_;
  }

  static std::shared_ptr<const svg::RendererTextureSnapshot> RenderProbeThumbnail(
      EditorShell& shell) {
    const auto element = shell.app_.document().document().querySelector("#background");
    return element ? shell.layerThumbnailRenderer_.renderElement(*element, Vector2i(8, 8))
                         .textureSnapshot()
                   : nullptr;
  }

  static std::uint64_t RenderLayerThumbnailDeviceId(EditorShell& shell) {
    const std::optional<svg::SVGElement> element =
        shell.app_.document().document().querySelector("#background");
    if (!element.has_value()) {
      return 0;
    }
    const svg::RendererImage image =
        shell.layerThumbnailRenderer_.renderElement(*element, Vector2i(8, 8));
    if (image.textureSnapshot() == nullptr) {
      return 0;
    }
    const auto* snapshot =
        static_cast<const svg::RendererGeodeTextureSnapshot*>(image.textureSnapshot().get());
    return snapshot->deviceId();
  }
};

struct EditingScopeBreadcrumbItem {
  ImRect rect;
  ImGuiID id;
  ImGuiID expectedLabelId;
  bool hovered;
};

svg::RendererBitmap CropDocumentRect(const svg::RendererBitmap& bitmap,
                                     const ViewportState& viewport, double framebufferScale,
                                     const Box2d& documentRect);
gui::EditorWindowOptions TestWindowOptions(gui::EditorWindowOptions options,
                                           double contentScale = kTestContentScale);
void ExpectTestWindowScale(const gui::EditorWindow& window, const Vector2i& logicalSize,
                           double contentScale);
/// Keyed window configuration for \ref AcquireReusableHiddenWindow.
struct ReusableHiddenWindowOptions {
  int width = 640;                          //!< Logical window width.
  int height = 480;                         //!< Logical window height.
  double contentScale = kTestContentScale;  //!< Emulated offscreen content scale.
  bool forceOffscreenRenderTarget = false;  //!< Force offscreen target on windowed platforms.
  bool enableFramebufferReadback = false;   //!< Enable CPU framebuffer readback.

  /// Compare all fields for exact cache reuse matching.
  /// @param other Options to compare against.
  bool operator==(const ReusableHiddenWindowOptions& other) const = default;
};

/// Returns a process-scoped hidden window matching @p options, recreating it on option mismatch or
/// device loss and resetting callbacks and ImGui transient state between callers.
/// @param options Window geometry, scale, and offscreen/readback flags.
/// @return Borrowed hidden window; callers must destroy any attached \ref EditorShell before
///   another test acquires the window.
gui::EditorWindow& AcquireReusableHiddenWindow(const ReusableHiddenWindowOptions& options = {});
gui::EditorWindow MakeHiddenWindow(double contentScale = kTestContentScale);
std::filesystem::path TempPathForTest(std::string_view suffix);
void WriteTextFile(const std::filesystem::path& path, std::string_view text);
std::string ReadTextFile(const std::filesystem::path& path);
EditorShellOptions OptionsWithSource(std::string_view source, std::string_view path = "memory.svg");
void RunShellFrame(gui::EditorWindow& window, EditorShell& shell);
gui::EditorWindow::PresentationProgress WaitForPresentationSlot(gui::EditorWindow& window);
void ExpectPresentationSlot(gui::EditorWindow& window);
svg::RendererBitmap CaptureShellFrame(gui::EditorWindow& window, EditorShell& shell,
                                      bool contentOnly = false);
void RunIdleFramesToQuiescence(gui::EditorWindow& window, EditorShell& shell, int frames = 4);
void RunFramesUntilDisplayedSelectionBounds(gui::EditorWindow& window, EditorShell& shell);
std::uint64_t HoldRasterWhileLiveDocumentAdvances(gui::EditorWindow& window, EditorShell& shell);
bool WaitForStyleSourceDecorations(EditorShell& shell);
ImGuiWindow* FindSourceEditorWindow();
float SourceEditorContentHeight();
void DriveGlobalShortcut(EditorShell& shell, const std::vector<ImGuiKey>& keys, bool ctrl = false,
                         bool shift = false, bool super = false, bool textInputActive = false,
                         const std::function<void()>& renderUi = {});
void RenderToolbarFrame(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                        const ImVec2& mouse, bool mouseDown);
bool DrawDataContainsColor(ImU32 color);
void ClickToolbar(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                  const ImVec2& mouse);
std::optional<ImVec2> CurrentPopupFirstButtonCenter();
void RenderToolPaletteFrame(gui::EditorWindow& window, EditorShell& shell, const ImVec2& paneOrigin,
                            const ImVec2& contentRegion, const ImVec2& mouse, bool mouseDown,
                            const char* capture = nullptr);
ImVec2 ToolbarSlotCenter(EditorShell& shell, const ImVec2& paneOrigin, const ImVec2& contentRegion,
                         ToolbarSlot slot);
void RenderPaneMouseFrame(gui::EditorWindow& window, EditorShell& shell,
                          const Vector2d& documentPoint, bool mouseDown,
                          const Vector2d& renderPaneOrigin = Vector2d(20.0, 30.0),
                          const Vector2d& renderPaneSize = Vector2d(400.0, 260.0),
                          bool shift = false, bool option = false, bool command = false,
                          bool doubleClick = false);
void RenderContextMenuFrame(gui::EditorWindow& window, EditorShell& shell);
Box2d RenderSourcePaneSplitterFrame(gui::EditorWindow& window, EditorShell& shell,
                                    float sourcePaneWidth, const ImVec2& mouse, bool mouseDown,
                                    float windowWidth = 640.0f);
void RenderReferenceHighlightChipFrame(gui::EditorWindow& window, EditorShell& shell,
                                       const ImVec2& mouse, bool mouseDown);
std::optional<EditingScopeBreadcrumbItem> RenderEditingScopeBreadcrumbFrame(
    gui::EditorWindow& window, EditorShell& shell, const char* expectedLabel,
    const ImVec2& mouse = ImVec2(-100.0f, -100.0f), bool mouseDown = false);
void RenderSelectionSizeChipFrame(
    gui::EditorWindow& window, EditorShell& shell,
    const SelectionTransformHandleIntent& hoverTransformIntent,
    const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview);
void RunHiddenWindowShellConstructsAndRunsFrames(double contentScale);
double PreviewSteadyClockSeconds();
bool OpenAndLatchInitialView(gui::EditorWindow& window, EditorShell& shell);
void RunFrameWithMouse(gui::EditorWindow& window, EditorShell& shell, const ImVec2& mouse,
                       bool mouseDown);
const DocumentPixelCapture* WaitForDocumentPixelCapture(gui::EditorWindow& window,
                                                        EditorShell& shell);
svg::RendererBitmap CaptureFrameWithMouse(gui::EditorWindow& window, EditorShell& shell,
                                          const ImVec2& mouse);
void WriteEditorScreenshot(const svg::RendererBitmap& bitmap, std::string_view name);
svg::RendererBitmap CapturePaintWidgetFrame(gui::EditorWindow& window, EditorShell& shell,
                                            const ImVec2& cursor);
void ClickAt(gui::EditorWindow& window, EditorShell& shell, const ImVec2& pos);

}  // namespace donner::editor
