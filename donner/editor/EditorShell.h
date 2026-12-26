#pragma once
/// @file

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "donner/base/Mutex.h"
#include "donner/base/ThreadingConfig.h"
#if DONNER_THREADING_ENABLED
#include <future>
#endif

#include "donner/base/VectorMap.h"
#include "donner/base/VectorSet.h"
#ifdef __EMSCRIPTEN__
#include "donner/base/tasks/TaskScheduler.h"
#endif
#include "donner/editor/BrowserFileDialog.h"
#include "donner/editor/CanvasScrollbars.h"
#include "donner/editor/ClipboardInterface.h"
#include "donner/editor/CompositorDebugPanel.h"
#include "donner/editor/DialogPresenter.h"
#include "donner/editor/DocumentPresenter.h"
#include "donner/editor/DocumentSyncController.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorInputBridge.h"
#include "donner/editor/EditorShellLayout.h"
#include "donner/editor/EditorShellPresentation.h"
#include "donner/editor/ToolbarIconSet.h"
#ifndef __EMSCRIPTEN__
#include "donner/editor/FontPreviewCache.h"
#endif
#include "donner/editor/FrameCostBreakdown.h"
#include "donner/editor/GlTextureCache.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/LayerInspectorDiagnostics.h"
#include "donner/editor/LayersPanel.h"
#include "donner/editor/MenuBarPresenter.h"
#include "donner/editor/MotionTrack.h"
#include "donner/editor/NativeDialogCoordinator.h"
#include "donner/editor/PaintPopupController.h"
#include "donner/editor/PenTool.h"
#include "donner/editor/RenderCoordinator.h"
#include "donner/editor/RenderPanePresenter.h"
#include "donner/editor/RotateCursorSet.h"
#include "donner/editor/SamplePickerController.h"
#include "donner/editor/SamplePickerPresenter.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/SessionSvgRecording.h"
#include "donner/editor/SessionUiShapes.h"
#include "donner/editor/ShapeTool.h"
#include "donner/editor/SidebarPresenter.h"
#include "donner/editor/SourceDiagnosticsPanel.h"
#include "donner/editor/SourceStructuralMove.h"
#include "donner/editor/StructuredCssEdit.h"
#include "donner/editor/StyleSourceAnnotations.h"
#include "donner/editor/TextEditor.h"
#include "donner/editor/TextFormatBarPresenter.h"
#include "donner/editor/TextInspectorPanel.h"
#include "donner/editor/TextTool.h"
#include "donner/editor/Tool.h"
#include "donner/editor/ToolDescriptor.h"
#include "donner/editor/ViewportInteractionController.h"
#include "donner/svg/SVGDocumentHandle.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/resources/FontCatalog.h"

namespace donner::editor::gui {
class EditorWindow;
}

#ifdef DONNER_EDITOR_WGPU
namespace donner::svg {
class RendererGeode;
}
#endif

#ifndef __EMSCRIPTEN__
namespace donner::editor::repro {
class ReproRecorder;
struct ReproAction;
struct ReproFrame;
struct ReplayInputFrameCost;
struct ReplaySemanticActionCost;
}  // namespace donner::editor::repro
#endif

namespace donner::editor {

std::vector<Box2d> ComposeEditingFocusBounds(std::span<const std::optional<Box2d>> stationary,
                                             std::span<const Box2d> selection);

/// Handle envelope for the active focused-use occurrence. Other entries are replica outlines.
std::optional<Box2d> FocusedUseHandleBounds(std::span<const Box2d> idleSelectionBounds,
                                            std::span<const Box2d> projectedOccurrenceBounds);

/// The containing artwork or instance and the currently isolated subject.
struct IsolationTrail {
  std::string context;
  std::string subject;
};

class DocumentPresentationCompositor;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
class NativeMenuMac;
#endif
enum class ToolbarIcon : std::uint8_t;

namespace internal {
struct DocumentLoadFailureNotice;
struct ToolbarPaintState;
struct ToolbarPaintSlotState;
enum class FillStrokeWidgetRegion;
}  // namespace internal

#ifdef DONNER_EDITOR_WGPU
class FramebufferCheckerboardRenderer;
#endif

/// Initial document and host-capability settings for the editor shell.
struct EditorShellOptions {
  std::string svgPath;  //!< SVG file path requested at startup.
  std::optional<std::string>
      initialSource;  //!< Optional initial XML source supplied directly by the host.
  std::optional<std::string> initialPath;  //!< Optional path associated with the initial source.

  /// Permit open, save, save-as, and export actions to access the host filesystem.
  bool allowFileSystemActions = true;
  /// Optional host-selected diagnostic destination; UI input cannot replace it.
  std::optional<std::string> diagnosticTelemetryOutputPath;
  /// Permit source and shape clipboard actions to access the host clipboard.
  bool allowHostClipboardAccess = true;
  /// Show the in-workspace welcome and sample picker on the first frame.
  bool showWelcome = false;
  /// Open the bottom motion dock when the initial document is ready.
  bool showTimeline = false;
  std::string editorNoticeText;  //!< Host-provided notice displayed in the editor.

  /// Open a document larger than the canvas fitted to it, rather than at 100%. Replays of
  /// recordings made before the editor did this turn it off, so their screen coordinates still
  /// land where they were recorded.
  bool fitLargeDocumentsOnOpen = true;
  /// Preserve canvas shortcuts and percentage-control clicks from recordings made before Zoom to
  /// Fit.
  bool useLegacyCanvasZoomControls = false;

  /// Have the filter programs ready before the first filter needs them. The window's GPU context,
  /// which draws layer thumbnails on the UI thread, builds them while the shell is constructed. The
  /// render worker's context builds them one at a time while the worker is idle after its first
  /// render. A build without threads has no idle worker and never prepares that context, so its
  /// first filter waits for the programs. When false, the first filter on each context builds them.
  /// Native Geode builds only; the browser editor builds its pipelines at startup.
  bool prepareFilterPrograms = false;

  /// Embedded "<version>\n<commit>\n" build metadata displayed in the About
  /// dialog. May be empty when the build did not embed it.
  std::string editorBuildInfo;
  /// Per-user preview cache directory; empty disables disk persistence.
  std::string fontPreviewCachePath;
#ifndef __EMSCRIPTEN__
  /// Optional destination path for a `.donner-repro` recording of the
  /// user's UI interactions. When set, the shell constructs a
  /// `ReproRecorder` and snapshots ImGui input state at the start of
  /// every frame. Written to disk in the destructor.
  std::optional<std::string> reproOutputPath;
#endif
};

#ifndef __EMSCRIPTEN__
/// Document-space replay input consumed by the editor shell test harness.
struct EditorShellDocumentReplayInput {
  /// Current pointer position in SVG document coordinates.
  Vector2d documentPoint = Vector2d::Zero();
  /// True while the left mouse button is held.
  bool leftMouseDown = false;
  /// True on the frame where the left mouse button was pressed.
  bool leftMousePressed = false;
  /// True on the frame where the left mouse button was released.
  bool leftMouseReleased = false;
  /// Mouse modifiers to pass to the active canvas tool.
  MouseModifiers modifiers;
  /// Optional element id captured by the replay hit-test checkpoint.
  std::optional<std::string> hitElementId;
};
#endif

/// Layer-inspector freshness status exposed to replay/readback harnesses.
struct LayerInspectorStatusReadback {
  /// One paint-order composited tile exposed to replay diagnostics.
  struct Tile {
    /// Object owning this independently rasterized layer.
    Entity layerEntity = entt::null;
    /// Stable texture-cache tile id.
    std::string id;
    /// Segment/layer tile kind.
    RenderResult::CompositedTile::Kind kind = RenderResult::CompositedTile::Kind::Segment;
    /// Raster payload generation.
    std::uint64_t generation = 0;
    /// Texture dimensions in pixels.
    Vector2i bitmapDimsPx = Vector2i::Zero();
    /// Raster canvas size that produced the texture payload.
    Vector2i rasterCanvasSize = Vector2i::Zero();
    /// Tile origin in document/canvas coordinates.
    Vector2d canvasOffsetDoc = Vector2d::Zero();
    /// Tile dimensions in document/canvas units.
    Vector2d bitmapDimsDoc = Vector2d::Zero();
    /// Drag translation represented by the presented tile.
    Vector2d dragTranslationDoc = Vector2d::Zero();
    /// Effective drag translation used by the render-pane presenter this frame.
    Vector2d presentedDragTranslationDoc = Vector2d::Zero();
    /// Affine transform represented by the presented tile.
    Transform2d documentFromCachedDocument = Transform2d();
    /// Effective affine transform used by the render-pane presenter this frame.
    Transform2d presentedDocumentFromCachedDocument = Transform2d();
    /// Backend texture/view handle, represented as an integer for diagnostics.
    std::uint64_t textureHandle = 0;
    /// Renderer-owned texture snapshot retained by the presentation cache, if any.
    std::shared_ptr<const svg::RendererTextureSnapshot> textureSnapshot;
    /// True when the tile reused an existing texture with metadata-only geometry.
    bool metadataOnly = false;
    /// True when this tile represents the active drag target.
    bool isDragTarget = false;
  };

  /// One Layers-panel row thumbnail exposed to replay diagnostics.
  struct RowThumbnail {
    /// Visible row label.
    std::string displayName;
    /// Stable row id used for thumbnail texture cache keys.
    std::uint64_t stableId = 0;
    /// Cached thumbnail bitmap dimensions, or zero when the row has no raster thumbnail.
    Vector2i bitmapDimsPx = Vector2i::Zero();
  };

  /// Layers-panel thumbnail refresh diagnostics.
  struct ThumbnailRefreshStats {
    /// Document frame version observed during the refresh.
    std::uint64_t documentFrameVersion = 0;
    /// Visible row count after refreshing the model.
    std::size_t rowCount = 0;
    /// Number of row thumbnails rasterized through Donner during this refresh.
    std::size_t renderedCount = 0;
    /// Number of cached row thumbnails reused during this refresh.
    std::size_t reusedCount = 0;
    /// Number of rows skipped because the canvas render tree had pending invalidation.
    std::size_t skippedForCanvasInvalidationCount = 0;
    /// Wall time spent in thumbnail rasterization work.
    double renderMs = 0.0;
  };

  /// Canvas freshness classification used by the layer inspector.
  CanvasFreshness canvasFreshness = CanvasFreshness::Current;
  /// Status suffix rendered beside document canvas diagnostics.
  std::string statusSuffix;
  /// Canvas size implied by the current viewport.
  Vector2i viewportDesiredCanvas = Vector2i::Zero();
  /// Canvas size committed to the document path used by the editor shell.
  Vector2i documentCanvas = Vector2i::Zero();
  /// Canvas size last rasterized by the compositor.
  Vector2i compositorCanvas = Vector2i::Zero();
  /// Metadata-only composited tiles skipped during the last upload.
  int metadataOnlyMissCount = 0;
  /// Duplicate live texture handles found across different tile ids.
  int duplicateLiveTextureCount = 0;
  /// Current live document frame version.
  std::uint64_t documentFrameVersion = 0;
  /// Last document frame version published to the presentation.
  std::uint64_t displayedDocVersion = 0;
  /// Presentation proof missing on this frame, if any.
  FramePresentationFailure frameRepairFailure = FramePresentationFailure::None;
  /// Document version represented by the current immediate overlay snapshot, if any.
  std::optional<std::uint64_t> immediateOverlayDocumentVersion;
  /// Identity of the sealed frame installed in both drawing passes.
  std::uint64_t presentationFrameId = 0;
  /// Immutable raster/geometry source used by the installed frame.
  PresentationIdentity presentationIdentity;
  /// Whether independently owned pixels and geometry followed this frame's pointer intent.
  bool presentationFollowsPointer = false;
  /// Absolute selected-object poses chosen by the installed frame.
  std::vector<PresentationPose> presentedPoses;
  /// Selected entity eligible for composited presentation, or entt::null.
  Entity selectedCompositedEntity = entt::null;
  /// Whether the last document flush applied commands.
  bool lastFlushAppliedCommands = false;
  /// Whether the last document flush replaced the document.
  bool lastFlushReplacedDocument = false;
  /// Whether the last document flush removed any element.
  bool lastFlushRemovedElements = false;
  /// Entities whose cached composited pixels were invalidated by the last flush.
  std::vector<Entity> lastFlushCacheInvalidatedElements;
  /// True when the shell is carrying a render request into a later frame.
  bool requestRenderAtEndOfFrame = false;
  /// Selected entity whose promoted pixels are known stale, or entt::null.
  Entity pendingSelectedLayerRasterizationEntity = entt::null;
  /// Document version at which the selected-layer rasterization was requested.
  std::uint64_t pendingSelectedLayerRasterizationVersion = 0;
  /// Selected element's raw `style` attribute, if present.
  std::optional<std::string> selectedStyleAttribute;
  /// Selected element's parsed local style fill, if the StyleComponent exists.
  std::optional<std::string> selectedLocalStyleFill;
  /// Selected element's existing computed fill, if a ComputedStyleComponent exists.
  std::optional<std::string> selectedComputedFill;
  /// Selected element's renderer-instance resolved fill, if a RenderingInstanceComponent exists.
  std::optional<std::string> selectedRenderingInstanceFill;
  /// Selected element's raw `d` attribute, if present.
  std::optional<std::string> selectedPathDataAttribute;
  /// Selected element's text content, if it is a `<text>` element.
  std::optional<std::string> selectedTextContent;
  /// Presentation-cache resource counters captured after the frame.
  PresentationResourceStats presentationResources;
  /// Presentation coverage (bounded raster + overview infill) after the frame.
  PresentationCoverageDiagnostics presentationCoverage;
  /// Number of retained overview tiles available as zoom/pan infill.
  std::size_t overviewTileCount = 0;
  /// Render-pane ImGui window scroll state. The canvas pane must never
  /// window-scroll (that would move the overlay chrome instead of the
  /// document), so a non-zero max is a layout bug.
  float renderPaneScrollY = 0.0f;
  float renderPaneScrollMaxY =
      0.0f;  //!< Maximum render-pane vertical scroll offset in logical pixels.

  /// Latest editor rendering cost counters.
  FrameCostBreakdown frameCost;
  /// Active drag transform driving the presenter, if any.
  std::optional<SelectTool::ActiveDragPreview> activeDragPreview;
  /// Whether the Select tool still has a live pointer drag, independent of retained release poses.
  bool selectionDragging = false;

  /// Drag transform represented by the displayed cached content, if any.
  std::optional<SelectTool::ActiveDragPreview> displayedDragPreview;
  /// Paint-order texture state currently visible to the presenter.
  std::vector<Tile> tiles;
  /// Layers-panel row thumbnail bitmaps currently cached by the shell.
  std::vector<RowThumbnail> rowThumbnails;
  /// Layers-panel thumbnail refresh diagnostics.
  ThumbnailRefreshStats thumbnailRefreshStats;
};

/// Whether the host scheduled this frame for animation or to service an asynchronous event.
enum class EditorFrameKind { Scheduled, Event };

/// Stateful advanced editor frontend shell. Owns all long-lived GUI/editor orchestration state.
class EditorShell {
  friend class EditorShellTestAccess;

public:
  /// Create the editor UI and application state over an existing host window.
  /// @param window Host window, which must outlive the shell.
  /// @param options Initial document and host-capability settings.
  EditorShell(gui::EditorWindow& window, EditorShellOptions options);
  ~EditorShell();

  /// Return whether editor-shell initialization succeeded.
  [[nodiscard]] bool valid() const { return valid_; }
  /// Perform bounded work that may yield and must run before ImGui::NewFrame().
  void prepareFrame();

  /// Set the cause consumed by the next runFrame call; subsequent frames default to Scheduled.
  /// @param frameKind Event frames service input/reset and presentation without ordinary ticks.
  void setNextFrameKind(EditorFrameKind frameKind) { nextFrameKind_ = frameKind; }

  /// Process one editor UI frame using the host's active ImGui frame.
  void runFrame();

  /// Font catalog (embedded Google Fonts + macOS system fonts) backing document font resolution
  /// and the font picker.
  [[nodiscard]] svg::FontCatalog& fontCatalog() { return fontCatalog_; }
  /// Return the next idle-loop wake interval needed for throttled UI work.
  /// Registers worker-completion wakes for deferred viewport work before the host parks.
  [[nodiscard]] std::optional<float> nextIdleWakeSeconds();

  /// Return the delay until the next ImGui key-repeat tick for any currently held non-modifier key.
  [[nodiscard]] std::optional<float> nextKeyRepeatWakeSeconds() const;

  /// Current render-pane viewport. Exposed for replay/readback harnesses
  /// that need to crop the presented framebuffer to the canvas region.
  [[nodiscard]] const ViewportState& viewportForReadback() const {
    return interactionController_.viewport();
  }
#ifndef __EMSCRIPTEN__
  /// Override the viewport from a recorded replay frame before rendering.
  ///
  /// @param viewport Recorded viewport snapshot to install for the next frame.
  void overrideViewportForReplay(const ViewportState& viewport);
  /**
   * Queue document-space pointer input for the next replay frame.
   *
   * This bypasses GUI-coordinate hit testing while keeping the frame rendered through the real
   * editor shell and presentation stack.
   *
   * @param input Replay pointer input for the next frame.
   */
  void queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput input);
  /// Queue one scroll event for the next replay frame.
  ///
  /// @param event Recorded scroll event to feed through the render-pane gesture bridge.
  void queueScrollEventForReplayForTesting(RenderPaneScrollEvent event);
  /// Apply one semantic `.rnr` replay action before the next frame.
  ///
  /// @param action Tool or paint action decoded from a replay frame.
  void applyReplayActionForTesting(const repro::ReproAction& action);
  /// Set the source-pane target visibility before deterministic replay frames.
  ///
  /// @param visible True to open the source pane.
  void setSourcePaneVisibleForReplay(bool visible) { setSourcePaneVisible(visible); }
  /// Model a frame where document contention prevents measuring text-editing chrome.
  /// @param blocked True to retain the last measurement until a later replay frame.
  void setTextChromeMeasurementBlockedForReplay(bool blocked) {
    textChromeMeasurementBlockedForReplay_ = blocked;
  }
  /// Estimate source and selection work before applying one semantic replay action.
  [[nodiscard]] repro::ReplaySemanticActionCost estimateReplayActionCostForTesting(
      const repro::ReproAction& action) const;
  /// Estimate source-mutation work reachable through raw replay input for one frame.
  [[nodiscard]] repro::ReplayInputFrameCost estimateReplayInputCostForTesting(
      const repro::ReproFrame& frame, std::size_t heldRepeatSourceRewriteUnits = 0) const;
#endif
  /// Current selection label for replay/readback harnesses.
  [[nodiscard]] std::optional<std::string> selectedElementLabelForReadback() const;

  /// Current document source text, for replay/readback harness assertions
  /// about gesture writebacks (nullopt without a document/source store).
  [[nodiscard]] std::optional<std::string> documentSourceForReadback() const;
  /// Current layer-inspector freshness status for replay/readback harnesses.
  [[nodiscard]] LayerInspectorStatusReadback layerInspectorStatusForReadback() const;

#ifndef __EMSCRIPTEN__
  /// Render worker access for replay harnesses.
  [[nodiscard]] RenderWorker& renderWorkerForReplay() { return renderCoordinator_.renderWorker(); }

  /**
   * Drive the render coordinator's scheduling windows from a replay clock instead of the steady
   * clock, so a deterministic replay crosses them on the same frame on every run.
   *
   * @param clock Replay clock to read, or an empty function to restore the steady clock.
   */
  void setSchedulingClockForReplay(std::function<std::chrono::steady_clock::time_point()> clock) {
    renderCoordinator_.setSchedulingClockForTesting(std::move(clock));
  }

  /**
   * Suppress non-document render-pane presentation on the next frame.
   *
   * @param enabled True to make the next frame's readback content-only.
   */
  void setContentOnlyCaptureForNextFrameForReplay(bool enabled) {
    contentOnlyCaptureForNextFrame_ = enabled;
  }
#endif

private:
  void configureClipboardCapability();
  void assignInitialFilePathIfAllowed();
  [[nodiscard]] bool discardDisabledFileDialogRequests();
  enum class HistoryAction : std::uint8_t {
    Undo,
    Redo,
  };

  bool tryOpenPath(std::string_view path, std::string* error);
  bool tryLoadSource(std::string_view source, std::optional<std::string> path, std::string* error);
  /// Start creating a blank document, deferring the replacement to a safe
  /// frame (mirrors \ref queuePendingSampleLoad).
  void requestNewDocument();
  void queuePendingSampleLoad(std::string sampleId);
  void cancelPendingSampleLoad();
  void confirmPendingSampleLoadDiscard();
  bool pendingSampleResourceReady();
  void createPendingNewDocument();
  void applyPendingSampleDocument();
  void processPendingSampleLoad();
  /// Apply Group or Ungroup only while the render worker releases DOM ownership.
  bool tryApplyGroupOperation(bool ungroup);
  bool trySavePath(std::string_view path, std::string* error, bool* retryWhenReady = nullptr);
#ifndef __EMSCRIPTEN__
  void applyPendingDocumentSpaceReplayInputForTesting();
  void applyReplayHitSelection(const EditorShellDocumentReplayInput& input);
  void applyReplayPointerPress(const EditorShellDocumentReplayInput& input);
  void applyReplayPointerMove(const EditorShellDocumentReplayInput& input);
  void moveReplayTextPointer(const EditorShellDocumentReplayInput& input);
  void applyReplayPointerRelease(const EditorShellDocumentReplayInput& input);
  void releaseReplaySelectionPointer(const EditorShellDocumentReplayInput& input);
  void updateReplayToolPreview(const EditorShellDocumentReplayInput& input);
  void updateReplayTextChrome();

#endif

  // Shape clipboard. These run when the canvas selection - not the source pane -
  // owns Cut/Copy/Paste. Cut copies, then deletes the selection as one undo step;
  // Paste routes a single PasteShapes reparse so it is one undo step and the
  // source pane stays coherent.
  void copySelectedShapesToClipboard();
  void cutSelectedShapesToClipboard();
  void pasteShapesFromClipboard(bool inFront);
  // Convert Text to Outlines. Runs
  // when the selection is exactly one or more `<text>` elements. Builds the
  // outline group via `convertTextToOutlines`, applies it as structural DOM
  // edits (insert group + paths, delete the `<text>`), records one undo step,
  // and selects the new outline group(s). Abandoned without mutating if any
  // selected `<text>` fails outline generation.
  void convertSelectedTextToOutlines();
  // True when the canvas selection is non-empty and every selected element is a
  // `<text>` element - the precondition for "Convert Text to Outlines".
  [[nodiscard]] bool selectionIsAllText() const;
  void resetPresentationForLoadedDocument(std::string_view canonicalSource);
  void requestRevert();
  /// When native OS file dialogs are available (macOS), consume any pending
  /// open/save request and service it with a native `NSOpenPanel` /
  /// `NSSavePanel` instead of the in-editor ImGui modal. No-op on other
  /// platforms, where the ImGui modal renders as before. Called each frame
  /// just before the ImGui dialog render pass, so headless callers that only
  /// drive the request/try-path methods never present native UI.
  /// Discard host-dialog input and finish the prior selection gesture without a new move.
  void resetFileDialogInput();
  void serviceNativeDialogs();
  bool serviceBrowserDialogs();
  void consumeBrowserFileResult(BrowserFileDialog::Result result);
  void finishBrowserSave(const BrowserFileDialog::Result& result);
  void servicePendingBrowserSave();
  std::optional<std::string> prepareBrowserSaveSource(std::string* error, bool* retry);
  void requestBrowserSave(bool saveAs);
  std::optional<std::string> prepareViewportExportSource(std::string* error, bool* retryWhenReady);
  /// Result of writing a path chosen in a native save panel.
  enum class NativeSaveOutcome { Saved, Deferred, Failed };
  /// Retain the chosen path while rendering or fonts settle after the OS panel closes.
  void queueNativeSaveSelection(std::string path);
  /// Attempt the retained save without presenting a dialog; deferred attempts keep the path.
  NativeSaveOutcome tryPendingNativeSave(std::string* error);
  /// Retry a deferred native save and show permanent failures through AppKit.
  void servicePendingNativeSave();
  void requestSave();
  void requestSaveAs(std::string error = std::string());
  /// Open the save dialog to export the current viewport as a cropped SVG.
  /// When \p includeOverlay is true, the export also serializes the current
  /// editor selection overlay; otherwise it is content-only.
  void requestExportViewportSvg(bool includeOverlay = false, std::string error = std::string());
  /// Write the document or export requested by the save dialog.
  bool trySaveDialogPath(std::string_view path, std::string* error, bool* retryWhenReady = nullptr);
  [[nodiscard]] bool supportsSessionRecordingControls() const;
  [[nodiscard]] bool canStartSessionRecording() const;
  void openSessionRecordingToolbar();
  void applyTextFrameCursor(const SelectionTransformHandleIntent& textFrameIntent);
  void applySessionRecordingToolbarAction(const MenuBarActions& menuActions);
  void renderCompactRecordingButton(float targetSize, float gap);
  void startSessionRecording();
  /// Close the timeline at \p now while retaining captured frames for export.
  void stopSessionRecording(std::chrono::steady_clock::time_point now);
  void requestExportSessionRecording();
  /// Sample the vector artwork and editor overlays at the recording cadence.
  void requestSessionFrame();
  void appendSessionVectorFrame(SessionSvgRecording::Time elapsed, const FramePresentation& frame);
  std::shared_ptr<const std::string> sessionArtworkFor(const FramePresentation& frame);
  [[nodiscard]] bool sessionArtworkMatches(std::uint64_t version, const Box2d& bounds,
                                           std::span<const PresentationPose> poses) const;
  void stopSessionRecordingForPreview(bool enabled);
  void registerSessionUiTexture(std::uint64_t stableId, ImTextureID texture);
  [[nodiscard]] bool sessionUiCaptureDue() const;
  void captureCanvasControls(unsigned firstIndex);
  void renderSessionRecordingNotice();
  /// Shows why a paste was refused until the user confirms the message. Waits for other popups.
  void renderPasteError();
  /// Asks for a frame at once when the message for a refused paste can be shown but is not yet.
  [[nodiscard]] std::optional<float> nextPasteErrorWake() const;
  void renderSessionRecordingToolbar(float menuBottom);
  void renderSessionRecordingControls();
  void advanceSessionCountdown();
  bool takeSessionEscape();
  std::optional<float> nextSessionRecordingWake() const;
  std::optional<float> nextSessionCountdownWake() const;
  bool synchronizeSourceBeforeSave(std::string* error, bool* retryWhenReady = nullptr);
  void updateWindowTitle();
  void requestHistoryAction(HistoryAction action);
  void applyPendingHistoryActions();
  void applyMenuActions(const MenuBarActions& menuActions);
  void applyWorkspacePanelActions(const MenuBarActions& menuActions);
  /// Apply canvas zoom and source font size commands from menus or keyboard shortcuts.
  /// @param actions Commands to apply.
  void applyZoomActions(const MenuBarActions& actions);
  /// Apply source editor font size commands from menus or keyboard shortcuts.
  /// @param actions Commands to apply.
  void applySourceFontSizeActions(const MenuBarActions& actions);
  void applyMenuHistoryActions(const MenuBarActions& menuActions, bool sourcePaneFocused);
  [[nodiscard]] MenuBarState buildMenuBarState(bool compactUi);
  [[gnu::noinline]] void applyOverlayStateChanges(bool compositorTileOverlayBefore,
                                                  bool geometryDebugOverlayBefore);
#ifdef __EMSCRIPTEN__
  void applyBrowserOverlayStateRequest();
#endif
  /// Build the contextual text-formatting bar's state for this frame: whether
  /// it is visible (single `<text>` selected or an active editing session), the
  /// current family/size/B/I/U values read from that element, and the embedded
  /// font faces offered in the family picker.
  [[nodiscard]] FormatBarState computeFormatBarState();
  /// Re-read the format bar's font fields for @p singleSelection when the
  /// document is readable this frame; otherwise keep the last snapshot.
  void refreshFormatBarSnapshot(const std::optional<svg::SVGElement>& singleSelection);

  /// Refresh per-frame font resource state without retaining GPU handles in the DOM snapshot.
  void updateFormatBarFamilyAvailability(FormatBarState& state);
  /// Route the format bar's actions to the existing styling commands: B/I/U
  /// through the `TextTool` toggles while an editing session is active,
  /// otherwise (and always for family/size) through the selection attribute
  /// writes.
  void applyFormatBarActions(const FormatBarState& state, const FormatBarActions& actions);
  bool applyTextEditingFormatToggles(const FormatBarActions& actions);
  /// Whether the contextual text-format bar should participate in this frame's
  /// input and presentation passes.
  [[nodiscard]] bool formatBarShouldShow() const;
  void handleGlobalShortcuts();
  bool handleSelectionTextFormatShortcuts(bool cmd, bool shift, bool anyPopupOpen,
                                          bool sourcePaneFocused);
  void handleHistoryShortcuts(bool pressedZ, bool cmd, bool shift, bool sourcePaneFocused);
  void handleFrameShortcuts(bool compactUi);
  [[nodiscard]] float menuBarHeightForFrame(bool compactUi) const;
  void handleFileShortcuts(bool anyPopupOpen, bool cmd, bool shift);
  /// True when the document has at least one selectable element (the canonical marquee/Select-All
  /// set). Gates whether Cmd+A / the Edit menu's "Select All" act on the canvas.
  [[nodiscard]] bool canvasHasSelectableElements();
  /// Selects every selectable element on the canvas via the shared `setSelection()` path, so the
  /// canvas highlight, source-pane sync, and overlay all update together. No-op without a document.
  void selectAllCanvasElements();
  void renderSourceDiagnosticsPanel(float diagnosticsHeight);
  void renderStructuredCssInspector();
  void renderStructuredCssActions(const StructuredCssTarget& target);
  void renderStructuredCssMoveActions(const StructuredCssTarget& target);
  void renderStructuredCssContextMenu();
  void renderSourcePane(float paneOriginX, float paneOriginY, float paneHeight, float paneWidth,
                        ImFont* codeFont);
  void requestRenderForAcceptedSourceEdit(std::uint64_t documentVersionBeforeTextSync);
  void renderRenderPane(ImGuiWindowFlags paneFlags);
  // Frame stages split out of `runFrame` and `renderRenderPane`, deliberately kept out of line.
  //
  // Those two are the editor's frame-sized functions: everything the shell does in a frame is
  // reachable from them. Folded together they compile to a single Wasm function body large enough
  // to trip the browser tier-compiler complexity budget enforced by
  // `//donner/editor/wasm:wasm_geode_package_size_tests`, and Safari's optimizing compiler then
  // spends gigabytes tiering up that one body. The `noinline` attributes are the source-side guard
  // for that budget, not a performance hint: each stage runs at most once per frame, so the extra
  // call is unmeasurable next to the work it performs.
#ifndef __EMSCRIPTEN__
  [[gnu::noinline]] void snapshotReproFrame();
#endif
  [[gnu::noinline]] void renderMenuBarAndDialogs(bool compactUi);
  [[nodiscard]] std::optional<float> nextViewportRenderWakeSeconds();
  /// Return true when queued document mutations can flush on the next idle frame.
  [[nodiscard]] bool hasPendingMutationIdleWake();
  /// Queue a deferred end-of-frame render when a timer, repair, or overview obligation is due.
  void queueIdleRenderRefreshIfNeeded();
  /// Return true when the active document needs an idle coordinator render refresh.
  [[nodiscard]] bool needsIdleDocumentRenderRefresh();
  /// Return true when coordinator presentation state (refresh, repair, or settling drag) needs
  /// another render while the document viewport is active.
  [[nodiscard]] bool hasPendingCoordinatorPresentationWork() const;
  /// Return true while the background render worker is active or holds an unpolled result.
  [[nodiscard]] bool interactionWorkerBusyForStats() const;
  /// Return true while queued mutations, deferred render requests, or coordinator presentation work
  /// still require a subsequent UI frame or worker render before the editor is idle.
  [[nodiscard]] bool hasPendingRenderWorkForIdleStats() const;
  [[gnu::noinline]] void runFrameEndOfFrameTasks(EditorFrameKind frameKind);
  [[gnu::noinline]] void applyDeferredRenderRequest();
  [[gnu::noinline]] void recordFrameTelemetry(
      const FrameCostBreakdown::MainFrame& mainFrameCost,
      const FrameCostBreakdown::DirectPresentation& directPresentationCost);
  /// Selection transform-handle hit test against the idle-frame bounds cache. Returns an empty
  /// intent when the cache does not describe the current selection.
  [[nodiscard]] SelectionTransformHandleIntent cachedSelectionHandleIntentAt(
      const Vector2d& documentPoint, bool includeRotate, double pointerHitTestPixelsPerDocUnit);
  [[nodiscard]] [[gnu::noinline]] SelectionTransformHandleIntent updateRenderPaneToolCursor(
      bool rotateCursorLocked, bool toolEligible, bool showPanCursor, bool selectToolActive,
      bool penToolActive, bool textToolActive, double pointerHitTestPixelsPerDocUnit);
  void refreshPendingClickSelectionBounds(bool documentWriteAvailable);
  void movePenPointer(const Vector2d& documentPoint, MouseModifiers modifiers);
  void releasePenPointer(const Vector2d& documentPoint);
  void updateToolHoverPreview(bool spaceHeld, double pointerHitTestPixelsPerDocUnit);
  /// Shift, Option and Command as the keyboard holds them now, with the given hit-test scale.
  [[nodiscard]] static MouseModifiers currentPointerModifiers(
      double pointerHitTestPixelsPerDocUnit);
  /// The active tool's `Tool` object when the shell has no dedicated pointer handling for it (the
  /// selection, pen and text tools have their own), or null.
  [[nodiscard]] Tool* genericPointerTool() const;
  /// The active tool's `Tool` object while it reports \ref Tool::hasActiveDrag, or null.
  [[nodiscard]] Tool* dragTool() const;
  /// Whether Space pans the canvas this frame; a tool drag that reports \ref Tool::hasActiveDrag
  /// takes Space for itself.
  [[nodiscard]] bool spacePansCanvas() const;
  /// Deliver a buffered press to @p tool, and its release when the button is already up.
  void dispatchGenericToolPress(Tool& tool, const PendingClick& click, bool leftMouseDown);
  /// Deliver one drag frame to @p tool and flush what it queued. A frame whose pointer and keys
  /// are unchanged asks for no new frame.
  void dragGenericTool(Tool& tool, const Vector2d& documentPoint, const MouseModifiers& modifiers);
  /// Deliver the release frame's pointer and @p modifiers, then the release, to @p tool and flush,
  /// which also records its undo step.
  void releaseGenericTool(Tool& tool, const Vector2d& documentPoint,
                          const MouseModifiers& modifiers);
  /// When a press of a drawing tool (the pen or a shape tool) started nothing because no
  /// container accepts new artwork, flash that container as other refused edits do.
  void flashRefusedInsertion(bool toolStarted);
  /// Settle the document before a drawing tool's press captures it: record an open undo gesture
  /// (one whose end waits for the renderer), then apply source-pane text that the typing throttle
  /// still holds back.
  void settleDocumentBeforeDrawing();
  /// \ref flashRefusedInsertion for a pen press made with \p modifiers.
  void flashRefusedPenInsertion(const MouseModifiers& modifiers);
  /// Whether a canvas drag of any tool (a selection move, an anchor or text-frame drag, or a tool
  /// drag) is in progress, which pauses sidebar refreshes and paint authoring.
  [[nodiscard]] bool canvasInteractionActive() const;
  /// Whether a tool draft (a shape drag or a pen path) is in progress.
  [[nodiscard]] bool toolDraftLive() const;
  /// Live-pointer drag and release for \ref dragTool, every frame of its drag. A frame that finds
  /// the button up releases the drag, even without a release event, unless replayed input drives
  /// it.
  [[gnu::noinline]] void updateRenderPaneToolDrag(double pointerHitTestPixelsPerDocUnit);
  /// The active tool's \ref Tool::hoverCursor over the canvas, when it names one.
  void applyToolHoverCursor(bool rotateCursorLocked, bool toolEligible,
                            double pointerHitTestPixelsPerDocUnit);
  struct FramePaneLayout {
    bool compact;
    float originY;
    float height;
    EditorMainPaneLayout panes;
    float recordingToolbarHeight = 0.0f;
  };
  void adoptPresentedSample();
  void flushIdleDocumentMutations();
  void refreshDocumentViewBoxCache();
  FramePaneLayout computeFramePaneLayout(const Vector2i& windowSize);
  void layoutDockViewport(const FramePaneLayout& layout, const Vector2i& windowSize);
  void refreshSelectionAfterPointerInput();
  bool replayTextPointerIsActive() const;
  struct BufferedClickIntent {
    SelectionTransformHandleIntent handle;
    bool redragEligible;
    bool leftMouseDown;
    bool selectDragIntent;
    bool occludedSelectedPress;
  };
  bool bufferedClickCanStartMarquee(bool selectToolActive,
                                    const SelectionTransformHandleIntent& handle);
  BufferedClickIntent prepareBufferedClickIntent(bool selectToolActive,
                                                 double pointerHitTestPixelsPerDocUnit);
  bool tryBufferedSelectionRedrag(const BufferedClickIntent& intent, bool documentWriteAvailable);
  void finishReleasedSelectionDrag(const PendingClick& click);
  void completeBufferedSelectionRedrag(bool leftMouseDown);
  void dispatchBufferedToolPress(bool selectToolActive, bool penToolActive, bool textToolActive,
                                 bool leftMouseDown);
  /// Deliver a buffered press to the text tool, and its release when the button is already up.
  void dispatchBufferedTextPress(const PendingClick& click, bool leftMouseDown);
  void dispatchIdleBufferedClick(bool selectToolActive, bool penToolActive, bool textToolActive,
                                 const BufferedClickIntent& intent);
  [[gnu::noinline]] void dispatchBufferedRenderPaneClick(bool selectToolActive, bool penToolActive,
                                                         bool textToolActive,
                                                         double pointerHitTestPixelsPerDocUnit);
  [[gnu::noinline]] void updateRenderPaneSelectionDrag(bool spaceHeld,
                                                       double pointerHitTestPixelsPerDocUnit);
  [[gnu::noinline]] void updateRenderPaneTextPointer(bool spaceHeld);
  [[gnu::noinline]] void updateRenderPanePenPointer(bool penToolActive, bool spaceHeld,
                                                    double pointerHitTestPixelsPerDocUnit);
  [[gnu::noinline]] void updateRenderPaneTextChrome(bool textToolActive);
  void measureRenderPaneTextChrome(bool textToolActive);
  [[nodiscard]] bool setActiveGestureCursor(
      const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview);
  void renderRenderPanePresentation(const ImVec2& contentRegion, const ImVec2& paneOriginImGui,
                                    const Box2d& paneRect, const Box2d& toolPaletteRect,
                                    const SelectionTransformHandleIntent& hoverTransformIntent,
                                    bool rotateCursorLocked, bool penToolActive,
                                    bool textToolActive);
  /// Install the same immutable plan for artwork and editor chrome callbacks.
  void recordPresentationIdentity(const FramePresentation* frame);
  void installFramePresentation(std::shared_ptr<const FramePresentation> frame);
  [[nodiscard]] Box2d toolPaletteScreenRect(const ImVec2& paneOrigin,
                                            const ImVec2& contentRegion) const;
  /// Latch a newly opened document's initial view, then apply a requested Zoom to Fit, using the
  /// render pane's laid-out content region.
  /// @param renderPaneSizeStable Whether the pane geometry has settled for the initial view.
  void applyInitialAndPendingViewport(bool renderPaneSizeStable);
  /// Unobstructed canvas area that Zoom to Fit and newly opened documents fit into.
  [[nodiscard]] Box2d canvasFitScreenRect() const;
  [[nodiscard]] Box2d canvasZoomControlScreenRect() const;
  void renderSlotFlyoutPopup(const ToolbarSlotDescriptor& slot, ImVec2 position,
                             const ToolbarIconTextureProvider& icons);
  void handleCanvasPick(bool eligible, const Vector2d& point, double pixelsPerDocUnit);
  bool xraySceneMatches() const;
  void refreshXrayCandidates(const Vector2d& point, bool sameScene);
  void updateXrayHover(bool eligible, const Vector2d& point);
  bool handleXrayPress(bool eligible, const Vector2d& currentPoint, double pixelsPerDocUnit);
  void renderXrayMenu();
  [[nodiscard]] bool xrayPresentationMatches(const PresentationIdentity& identity) const;
  void drawXrayOutlines(const FramePresentation* frame) const;
  void chooseXrayHit(std::size_t index, bool additive);
  void renderSlotFlyout(const ToolbarSlotDescriptor& slot, bool pressed,
                        const ToolbarIconTextureProvider& icons);
  void renderToolbarSlot(const ToolbarSlotDescriptor& slot,
                         const ToolbarIconTextureProvider& icons);
  bool renderToolButton(ToolId tool, const ToolbarSlotDescriptor& slot,
                        const ToolbarIconTextureProvider& icons);
  /// Provider that uploads toolbar icon bitmaps to the persistent icon texture cache.
  [[nodiscard]] ToolbarIconTextureProvider toolbarIconTextureProvider();
  /// Build native GPU-rendered OS cursors after one full document frame has completed.
  void initializeDeferredNativeCursors();
  /// Publish the non-destructive browser readback count at first full presentation.
  void publishEmbeddedIconFirstPresentationStats();
  void renderToolPalette(const ImVec2& paneOrigin, const ImVec2& contentRegion);
  const IsolationTrail& isolationTrail();
  void renderEditingScopeBreadcrumb();
  /// Finish a live pen draft before leaving the current isolation scope.
  /// @return Whether the editing scope changed.
  bool exitEditingScope();
  std::optional<Box2d> renderCanvasEditingFocus(const FramePresentation* frame);
  void renderUseSelectionBadge(const FramePresentation& frame);
  std::optional<Box2d> projectFocusedGroupBounds(const FramePresentation& frame) const;
  std::vector<Box2d> projectFocusedUseBounds(const FramePresentation& frame);
  Box2d renderFocusChip(const Box2d& outline);
  void drawCanvasChip(const Box2d& rect, std::string_view label);
  void captureEditingFocusChrome(const FramePresentation& frame);
  void refreshEditingFocusChrome(const FramePresentation& frame);
  void renderFocusedUseSelection(const ViewportState& viewport);
  void activateCanvasZoomControl();
  void renderCanvasZoomControl();
  /// Explain on the canvas why an opened document did not load, with a button that shows the
  /// problem in the source pane.
  void renderDocumentLoadFailureNotice();
  /// Draw the notice body inside its window.
  /// @param notice Title and detail to show.
  void renderDocumentLoadFailureNoticeContents(const internal::DocumentLoadFailureNotice& notice);
  /// Open the source pane with the first parse error selected and flashed.
  void revealLoadFailureInSource();
  /// Draw the zoom control's menu while it is open and apply the chosen zoom.
  /// @param controlRect Screen rectangle of the zoom control the menu opens from.
  /// @return True while the menu is open.
  bool renderCanvasZoomMenu(const Box2d& controlRect);
  [[nodiscard]] std::optional<Entity> toolbarPaintSelectionIdentity(
      bool rendererBusy, const svg::SVGDocumentHandle& currentPaintDocument);
  void renderFillStrokeToolbarWidget();
  /// Whether a canvas gesture or animation preview suspends paint authoring.
  [[nodiscard]] bool paintAuthoringSuspended() const;
  /// The toolbar paint state for this frame; sets @p canEditPaint when paint edits are allowed.
  [[nodiscard]] internal::ToolbarPaintState currentToolbarPaintState(bool* canEditPaint);
  [[nodiscard]] internal::ToolbarPaintState toolbarPaintStateForFrame(bool rendererBusy,
                                                                      bool authoringSuspended,
                                                                      bool* canEditPaint);
  void swapToolbarPaint(const internal::ToolbarPaintState& paintState, bool canEditPaint);
  /// Set the active paint target to none for new elements and the selection; refused, with
  /// nothing changed, when the selection's paint is read-only.
  void setActivePaintNone();
  /// X: switch the active paint target, or with \p swap (Shift+X) swap fill and stroke.
  void switchOrSwapPaint(bool swap);
  /// Restore a white fill and black stroke for new elements and the selection; refused, with
  /// nothing changed, when the selection's paint is read-only.
  void restoreDefaultPaint();
  /// Set the selection's \p fill or stroke paint to none, removing gradients left unused.
  /// @return False when the paint is read-only and nothing was changed.
  bool clearSelectionPaint(bool fill);
  void revealToolbarPaintChipSource(const internal::ToolbarPaintSlotState& slot);
  void handleFillStrokeWidgetClick(internal::FillStrokeWidgetRegion region,
                                   const internal::ToolbarPaintState& paintState,
                                   bool canEditPaint);
  void showFillStrokeWidgetTooltip(internal::FillStrokeWidgetRegion region,
                                   const internal::ToolbarPaintState& paintState,
                                   bool canSelectPaint, bool canEditPaint);
  void showToolbarPaintChipTooltip(bool isFill, const internal::ToolbarPaintSlotState& slot);
  enum class PaintTarget : std::uint8_t { Fill, Stroke };
  /// Draw the fill or stroke popup: the paint type row, then the solid color picker, the gradient
  /// ramp and its controls, or the reason a read-only paint cannot be edited.
  /// @return True when the popup is open.
  bool renderToolbarPaintPopup(PaintTarget target, const internal::ToolbarPaintSlotState& slot);
  /// Re-read the selection's paint for the popup when the document, selection or target changed.
  void refreshPaintPopup(PaintTarget target);
  /// Draw the None, Solid, Linear and Radial buttons for the popup's paint.
  void renderPaintTypeRow(PaintTarget target, const internal::ToolbarPaintSlotState& slot);
  /// Set the active paint of @p target to @p kind, for the selection and for new elements.
  void applyPaintType(PaintTarget target, PaintKind kind);
  void renderSolidPaintPicker(PaintTarget target, const internal::ToolbarPaintSlotState& slot);
  /// Draw the Donner-rendered ramp preview with its stop markers and handle stop add, drag and
  /// remove.
  void renderGradientRamp();
  void handleGradientRampPointer(bool editable);
  /// Start dragging the stop marker under @p mouseX, or add a stop at @p offset when there is none.
  void pressGradientRamp(double offset, float mouseX);
  void renderGradientStopControls();
  void renderGradientOptions();
  /// Draw the focal point toggle and position for a radial gradient with @p geometry.
  void renderRadialFocalControls(const RadialGradientGeometry& geometry);
  void renderReadOnlyPaint();
  /// Finish a live pen draft before entering the definition named by the paint popup.
  /// @return Whether the editing focus changed.
  bool editPaintDefinition();
  /// Keep an undo gesture open while the last ImGui item is active, apply @p apply when it changed
  /// the value, and close the gesture when the item is released.
  void continuousPaintEdit(std::string_view label, bool changed,
                           const std::function<void()>& apply);
  /// Close the popup's open undo gesture and stop drag, recording their single undo entry. While
  /// the renderer owns the document this waits for the next idle frame.
  void endPaintPopupGestures();
  /**
   * Run @p edit now when the popup may edit the document, otherwise on the next frame that may.
   * Deferred edits run in order, and only against the document, selection and paint they were
   * made on.
   *
   * @param edit The edit.
   * @param valueControl ImGui id of the control whose value the edit sets, so a later value of
   *   that control replaces a pending one; 0 for a discrete edit, which is never replaced.
   */
  void runPaintPopupEdit(std::function<void()> edit, ImGuiID valueControl = 0);
  /// Before a drawing tool's press, run the popup edits and gesture end still waiting for the
  /// renderer, waiting for the document instead, so they finish inside the popup's gesture.
  /// Work that still cannot run, because writebacks keep queueing edits, is dropped with the
  /// popup notice, so the press records the gesture with what landed.
  void finishPaintPopupGesturesBeforeDrawing();
  /// Run the edits and gesture end deferred while the renderer owned the document, re-reading the
  /// popup before each edit. Edits left when the renderer turns busy again stay queued.
  void runDeferredPaintPopupEdits();
  /// Whether the bounded deferred popup edit queue has room for one more edit.
  /// @return False when another edit must be refused.
  [[nodiscard]] bool makeRoomForDeferredPaintPopupEdit();
  /// Apply queued mutations, then report whether a popup edit can run now.
  [[nodiscard]] bool paintPopupReadyForDeferredEdit();
  /// Whether the popup may read the document now: edits are allowed and the renderer is idle.
  [[nodiscard]] bool paintPopupCanReadDocument() const;
  /// Apply the popup's queued edit and re-read its paint.
  void flushPaintPopupEdit();
  /// Surface a queued paint edit whose captured target is no longer editable.
  void notePaintPopupEditRefusal(PaintEditResult result);
  /// Queue the ramp preview of @p gradient on the auxiliary preview lane unless it is current,
  /// already queued, or failed before.
  void requestGradientRampPreview(const GradientDescription& gradient);
  void handleGradientRampResult(SampleThumbnailRenderResult result, bool rendered);
  /// Handle X, Shift+X, D and `/`: switch the active paint target, swap fill and stroke, restore
  /// the default paint, and set the active paint to none.
  void handlePaintShortcuts();
  void showPaintSwatchTooltip(PaintTarget target, bool canSelectPaint, bool canEditPaint);
  [[nodiscard]] bool canArmEyedropper() const;
  void setActivePaintTarget(PaintTarget target);
  void handlePaintSwatchClicked(PaintTarget target, bool canOpenPopup);
  bool armEyedropper(PaintTarget target);
  void cancelEyedropper(bool restorePreviousTool);
  void applyPaintColor(PaintTarget target, const css::RGBA& color, bool recordUndo);
  void renderEyedropperLoupe(const Vector2d& pointerScreen, const Box2d& paneRect);
  bool handleEyedropperEscape(bool anyPopupOpen);
  void commitTextToolIfNeeded();
  /// Make @p tool the active tool, finishing any session of the tool it replaces. Toolbar
  /// clicks, single-key shortcuts and replayed tool switches all activate tools through here.
  void activateTool(ToolId tool);
  void handleToolShortcuts(bool sourcePaneFocused, bool anyPopupOpen, bool commandDown);
  /// The `Tool` object that receives @p tool's pointer events, or null for a tool the shell
  /// implements itself.
  [[nodiscard]] Tool* toolObject(ToolId tool) const;
  /// Offer @p key to the active tool; flushes a mutation the tool queued.
  /// @return true if the tool consumed the key.
  bool dispatchToolKey(ToolKey key);
  /// Whether the active tool has a live session that owns the keyboard (see
  /// \ref Tool::ownsKeyboard).
  [[nodiscard]] bool toolSessionOwnsKeyboard() const;
  /// Whether a live tool session owned the keyboard when this frame's shortcuts ran or owns it
  /// now. Shortcut handling can end the session (Escape, or Delete on a pen draft), so the Layers
  /// panel, drawn later in the frame, still sees the key's owner.
  [[nodiscard]] bool toolSessionOwnedKeyboardThisFrame() const;
  /// End a live pen draft, shape drag or text session through the same finish and commit paths a
  /// tool switch uses. The Layers panel calls this before it deletes.
  void endLiveToolSession();
  /// Finish the creation session (\ref Tool::finishDraft) of every tool but @p keep, flushing
  /// what they queue.
  void finishToolDraftsExcept(std::optional<ToolId> keep);
  /// Finish a pen draft while its original editing-focus transform is still active.
  void finishPenDraftBeforeEditingFocusChange();
  /// Abandon every tool's in-progress gesture, for document replacement.
  void cancelToolGestures();
  [[nodiscard]] bool isSelectionToolActive() const;
  /// Keep where a drag ended, and for a drawing tool its modifiers, when the button goes up
  /// before the buffered press reached the tool.
  void captureReleasedBufferedDrag();
  void cancelEyedropperForSessionChange();
  void handleRenderPaneRightClick(bool canvasHovered, const Vector2d& documentPoint);
  void handleEyedropperCanvasClick(bool toolEligible, bool spaceHeld, bool overCanvasScrollbar);
  void setEyedropperCursorIfEligible(bool toolEligible);
#ifdef __EMSCRIPTEN__
  void publishEyedropperShortcutProbeIfEnabled(bool anyPopupOpen, bool sourcePaneFocused);
  void publishEyedropperTestStateIfEnabled();
#endif
  void renderCompactTopBar();
  void setAnimationPreview(bool enabled);
  void advanceAnimationPreview(double nowSeconds,
                               EditorFrameKind frameKind = EditorFrameKind::Scheduled);
  void tickAnimationPreview(double nowSeconds);
  void tickScheduledAnimationPreview(double nowSeconds,
                                     const AsyncSVGDocument::AnimationFrameSchedule& schedule);
  [[nodiscard]] std::optional<float> nextAnimationPreviewWakeSeconds();
  [[nodiscard]] std::optional<float> discreteAnimationWakeSeconds(double nextBoundary) const;
  [[nodiscard]] std::optional<double> animationPreviewTimeAt(double nowSeconds) const;
  /// Moves the preview clock's start so the wall clock reads `seconds` at `nowSeconds`.
  void rebasePreviewClock(double nowSeconds, double seconds);
  bool applyAnimationPreviewTime(double seconds);
  [[nodiscard]] bool previewAllowsEditing(bool allowed) const;
  void applyPreviewMenuState(MenuBarState& state) const;
  void renderAnimationPreviewControl();
  void openRequestedMotionTimeline();
  bool holdMotionPlayhead(double nowSeconds);
  bool resetAnimationClockIfStale();
  std::optional<float> nextActiveAnimationWakeSeconds();
  float motionTimelineDockHeight(float workspaceHeight) const;
  bool editingMotionTimeline() const { return motionTimelineOpen_ && !animationPreview_; }
  bool motionLoopPlaying() const {
    return editingMotionTimeline() && !motionPaused_ && motionLoop_;
  }
  bool animationClockActive() const { return animationPreview_ || motionTimelineOpen_; }
  bool canToggleMotionTimeline() const;
  void toggleMotionTimeline();
  void clearMotionTimeline();
  void closeMotionTimeline();
  void resetMotionDocument();
  void renderMotionTimeline();
  bool stageSetKeyShortcut() const;
  void discardStaleMotionGesture(std::uint64_t version);
  bool ordinaryCanvasPress(bool eligible, bool selectToolActive);
  bool showStandardCanvasChrome() const;
  bool handleMotionStagePointer(bool eligible);
  void drawMotionStageHandles();
  void drawLegacyBoneOverlay(const Vector2d& baseDoc, const Vector2d& tipDoc, bool active,
                             bool showEndRing) const;
  bool handleBoneRigPointer(bool eligible);
  void drawBoneRigOverlay();
  void clearBoneRigDraft();
  bool commitNewBone(const Vector2d& startDoc, const Vector2d& endDoc,
                     const std::optional<svg::SVGElement>& parentBone);
  bool canBindSelectionToBone(const svg::SVGElement& bone) const;
  bool bindSelectionToBone(const svg::SVGElement& bone);
  void refreshMotionHandles();
  void rebuildMotionHandles();
  void beginMotionGesture(Vector2d point);
  void updateMotionGesture(const Vector2d& point);
  void finishMotionGesture();
  void clearMotionGesture();
  void applyPendingMotionKey();
  void selectMotionTarget(svg::SVGElement target);
  std::optional<MotionHandle> pickMotionHandle(const Vector2d& point);
  void publishMotionGesture(const Vector2d& point);
  void renderFrameSidebars();
  void renderAnimateSelectionAction();
  void updateMotionTransportFrame();
  void handleMotionRowPress(const MotionLayer& row, bool active,
                            const struct MotionSheetGeometry& geometry);
  bool acceptsMotionStageInput() const;
  void toggleSelectedMotionTarget(svg::SVGElement target, bool selected);
  void leaveMotionTarget();
  void syncMotionSelection();
  bool posingMotionTarget() const { return editingMotionTimeline() && motionPoseActive_; }
  bool hitActiveMotionTarget(const Vector2d& point) const;
  void beginMotionDock(float width, float top, float height);
  const MotionLayer* activeMotionLayer();
  void stepMotionKey(const MotionLayer* active, bool forward);
  void renderMotionRecordControl(const MotionLayer* active, float x, float y);
  void renderMotionTransport(float width, float top, const MotionLayer* active);
  void handleMotionTimelineShortcuts(const MotionLayer* active);
  bool consumeMotionTimelineDeleteShortcut();
  bool handleMotionNavigationShortcut(const MotionLayer* active, bool shift);
  void beginMotionRowPress(const MotionLayer& row, bool active,
                           const struct MotionSheetGeometry& geometry, float mouseX);
  bool updateMotionKeyDrag(const MotionLayer& row, const struct MotionSheetGeometry& geometry,
                           float mouseX);
  void finishMotionKeyDrag(const MotionLayer& row);
  void renderMotionLayer(std::size_t index, const struct MotionSheetGeometry& geometry);
  void renderMotionSheet(const struct MotionSheetGeometry& geometry);
  bool hasUncommittedMotionDraft() const;
  bool renderMotionPoseFields(const MotionLayer& layer, float fieldY, bool compact, float& x);
  void renderMotionDraftActions(const MotionLayer& layer, float fieldY, bool compact, float& x);
  void renderMotionBindAction(const MotionLayer& layer, float fieldY, float& x);
  bool renderMotionEase(const MotionLayer& layer, float width, float x, float fieldY,
                        std::optional<int>& targetEaseFrame);
  void commitMotionInspectorAction(const MotionLayer& active, const MotionPose& pose, bool apply,
                                   bool ease, std::optional<int> targetEaseFrame);
  void renderMotionInspector(const MotionLayer* active, float width, float bottom);
  void commitMotionPose(const MotionLayer& layer, MotionPose pose, bool ease,
                        std::optional<int> targetFrame = std::nullopt);
  void commitMotionKeys(const MotionLayer& layer, std::map<int, MotionPose> keys,
                        std::optional<int> seekFrameAfterApply = std::nullopt);
  void commitMotionBatch(std::vector<std::pair<MotionLayer, MotionPose>> updates);
  bool hasMotionSkeleton() const;
  bool hasAuthoredMotionTracks() const;
  [[nodiscard]] std::optional<Box2d> canvasTimelineControlScreenRect() const;
  void renderCanvasTimelineControl();
  void toggleMotionPlayback();
  void seekMotionFrame(int frame);
  void openMotionTimeline();
  void renderAnimationModeSegment(bool preview, const ImVec2& position, float width);
  void renderAnimationModePanel();
  [[nodiscard]] bool animationFramePresented() const;
  [[nodiscard]] Box2d animationPreviewControlScreenRect() const;

  struct PreviewPointerInput {
    std::optional<Vector2d> point;
    std::optional<svg::SVGElement> target;
    std::vector<svg::SVGElement> instancePath;
    std::uint64_t documentGeneration = 0;
    bool pressed = false;
    bool released = false;
    bool doubleClick = false;
  };
  struct PreviewMouseDispatch {
    svg::EventType type;
    svg::SVGElement target;
    std::vector<svg::SVGElement> instancePath = {};
  };
  void capturePreviewPointer(bool canvasHovered, bool spaceHeld, bool overScrollbar);
  void queuePreviewPointerEdge();
  void collectPreviewCancellationEvents(std::vector<PreviewMouseDispatch>& events);
  [[nodiscard]] bool canApplyPreviewPointerInput() const;
  [[nodiscard]] bool hasPreviewPointerChanges() const;
  void applyPreviewPointerInput(double nowSeconds);
  void followPreviewLink(const RcString& href);
  void dispatchPreviewMouseEvent(const PreviewMouseDispatch& event);
  std::optional<std::vector<PreviewMouseDispatch>> collectQueuedPreviewPointerEvents();
  void collectPreviewPointerEvents(const PreviewPointerInput& input,
                                   std::vector<PreviewMouseDispatch>& events);
  void collectPreviewHoverEvents(const std::optional<svg::SVGElement>& target,
                                 std::vector<PreviewMouseDispatch>& events,
                                 const std::vector<svg::SVGElement>& instancePath = {});
  void collectPreviewButtonEvents(const PreviewPointerInput& input,
                                  const std::optional<svg::SVGElement>& target,
                                  std::vector<PreviewMouseDispatch>& events);
  void resetPreviewPointer();
  std::optional<RcString> pendingPreviewWebUrl_;
  PreviewPointerInput previewPointerInput_;
  std::vector<PreviewPointerInput> previewPointerEdges_;
  std::optional<svg::SVGElement> previewHoveredElement_;
  std::vector<svg::SVGElement> previewHoveredPath_;
  std::vector<svg::SVGElement> previewHoveredInstancePath_;
  std::optional<svg::SVGElement> previewPressedElement_;
  std::vector<svg::SVGElement> previewPressedInstancePath_;
  std::optional<Vector2d> previewPreviousPointerPosition_;
  bool previewPressedDoubleClick_ = false;
  bool previewPointerOverflow_ = false;

  Box2d animationPreviewControlRect_;
  /// One-shot host context; every frame consumes it before any early return.
  EditorFrameKind nextFrameKind_ = EditorFrameKind::Scheduled;
  bool animationPreview_ = false;
  float motionDockHeight_ = 224.0f;
  float motionDockTop_ = 0.0f;
  bool motionTracksDirty_ = true;
  std::uint64_t motionSourceVersion_ = 0;
  std::optional<svg::SVGElement> motionCanvasSelection_;
  std::vector<MotionLayer> motionLayers_;
  std::vector<MotionHandle> motionHandles_;
  std::optional<svg::SVGElement> motionHandleTarget_;
  std::uint64_t motionHandleVersion_ = 0;
  std::uint64_t motionHandleCapture_ = 0;
  std::optional<MotionStageGesture> motionGesture_;
  std::optional<Vector2d> motionPress_;
  std::optional<BoneRigDraft> boneRigDraft_;
  std::optional<svg::SVGElement> boneRigHoverParent_;
  Vector2d boneRigHoverTipDoc_ = Vector2d::Zero();
  std::optional<PendingMotionKey> pendingMotionKey_;
  std::optional<MotionKeyDragState> motionKeyDrag_;
  std::shared_ptr<const svg::DonnerController::HitTestSnapshot> motionHits_;
  std::string motionEditNotice_;
  mutable std::uint64_t motionAuthoredProbeGeneration_ = 0;
  mutable std::uint64_t motionAuthoredProbeVersion_ = 0;
  mutable bool hasAuthoredMotionTracksCache_ = false;
  bool motionTimelineOpen_ = false;
  bool motionTimelineDismissed_ = false;
  bool motionTimelineFocused_ = false;
  bool motionPoseActive_ = false;
  bool motionSelectionToSync_ = false;
  Box2d motionActionRect_;
  bool motionPaused_ = false;
  bool motionLoop_ = true;
  bool motionRecording_ = false;
  bool showMotionRig_ = true;
  std::optional<double> motionSeek_;
  std::optional<svg::SVGElement> motionTarget_;
  int motionFrame_ = 0;
  int motionDraftFrame_ = -1;
  float motionOffset_[2] = {};
  std::array<double, 4> motionCurveDraft_{};
  bool animationResetPending_ = false;
  double animationPreviewStartSeconds_ = 0.0;
  bool previewPaused_ = false;
  bool previewDragging_ = false;
  std::optional<double> pendingPreviewSeek_;
  std::optional<AsyncSVGDocument::PreviewRange> previewRange_;
  AsyncSVGDocument::AnimationFrameSchedule previewSchedule_;
  std::uint64_t previewScheduleVersion_ = 0;
  AsyncSVGDocument::AnimationFrameSchedule previewFrameSchedule();
  void restartPreviewClock(double nowSeconds);
  bool holdPreviewTransport(double nowSeconds);
  std::optional<float> nextPlayingWakeSeconds();
  void renderPreviewTransport();
  double displayedPreviewTime(double nowSeconds) const;
  void renderPreviewPlayhead(double nowSeconds, bool showTimes);
  void togglePreviewPlayback(double now);
  bool servicePreviewSeek(double now);
  double animationPreviewLastTime_ = -1.0;
  std::uint64_t animationPreviewDocumentGeneration_ = 0;

  void renderSidebars();
  /// Poll every auxiliary result through one lifetime/generation-aware handler.
  void pollAuxiliaryPreviewResult();
  void handleAuxiliaryPreviewResult(SampleThumbnailRenderResult result);
  void handleFontPreviewResult(SampleThumbnailRenderResult result, bool pending, bool rendered);
  void persistFontPreview(const std::string& family, std::string_view outlinedSvg) const;
  void handleSamplePreviewResult(SampleThumbnailRenderResult result, bool pending, bool rendered);
  void invalidateChangedFontPreviews();
  /// Whether playback or time-zero restoration suspends auxiliary preview work.
  [[nodiscard]] bool auxiliaryPreviewWorkPaused() const;
  void advanceVisiblePreviews();
  /// Cancel auxiliary raster work while preserving its obligation for return to Edit.
  void suspendAuxiliaryPreviewGeneration();
  void installCatalogFonts();
  void initializeFontPreviewCache();
  void queueBackgroundFontPreviews();
  void configureSourceAutocomplete();
  void configureEditorFonts();
  void initializePresentationRenderers();
  void retryPendingFontPreviews();
  void updateVisiblePreviewTasks();
  void adoptCatalogFontResources();
  void requestCatalogFonts(std::span<const svg::FontFaceDependency> dependencies, int priority,
                           bool explicitRetry = false);
  bool requireCatalogFontsForSelection();
  bool requireCatalogFontsForElement(const svg::SVGElement& element, std::string* error,
                                     bool* retryWhenReady = nullptr);
  void retryCatalogFont(std::string_view family);
  void rememberOutputFontDemand(std::span<const svg::FontFaceDependency> dependencies);
  void drainOutputFontDemand();
  void initializeSampleThumbnailSlots(std::size_t sampleCount);
  [[nodiscard]] bool sampleThumbnailPresentationPending();
  [[nodiscard]] SampleThumbnailRenderRequest makeSampleThumbnailRequest(const EditorSample& sample,
                                                                        std::size_t index);
  std::optional<std::size_t> nextEligibleSampleThumbnail(std::span<const EditorSample> samples);
  void ensureSampleThumbnails();
  void publishSampleThumbnailStats() const;
  [[nodiscard]] bool sampleThumbnailLaneDrained(const SampleThumbnailRenderStats& stats) const;
  void cancelSampleThumbnailGeneration();
  void requestFontPreviews(const std::vector<std::string>& families);
  void advanceFontPreviewGeneration();
  [[nodiscard]] Vector2i sampleThumbnailDimensions(std::size_t index) const;
  [[nodiscard]] SamplePickerThumbnail sampleThumbnailForCard(std::size_t index);
  [[nodiscard]] SamplePickerThumbnail sampleThumbnailForCard(std::size_t index,
                                                             bool& registrationAvailable);
  [[nodiscard]] bool sampleThumbnailIndexValid(std::size_t index) const;
  [[nodiscard]] bool sampleThumbnailHasPayload(std::size_t index) const;
  [[nodiscard]] bool sampleThumbnailRegistrationSettled(std::size_t index,
                                                        bool snapshotNeedsRegistration) const;
  [[nodiscard]] bool sampleThumbnailContentNeedsRegistration(std::size_t index,
                                                             bool snapshotNeedsRegistration) const;
  void deferSampleThumbnailRegistration(std::size_t index);
  void resetSampleThumbnailRegistration(std::size_t index);
  [[nodiscard]] GlTextureCache::ThumbnailTextureView registerSampleThumbnailContent(
      std::size_t index, std::uint64_t thumbnailKey);
  void applySampleThumbnailRegistration(std::size_t index,
                                        const GlTextureCache::ThumbnailTextureView& texture);
  [[nodiscard]] bool& sampleThumbnailRegistrationAvailableForCurrentFrame();
  [[nodiscard]] bool foregroundPresentationAcknowledged() const;
  void requestForegroundPresentationWake();
  /**
   * Keep the loop scheduled for sidebar preview work that has not been consumed yet.
   *
   * @param foregroundAcknowledged Whether the current foreground document has been presented.
   * @param compactSheet Whether the compact sheet, which renders no raster rows, is showing.
   * @param thumbnailDemand Whether layer thumbnails still need a raster pass.
   * @param refreshPending Whether a sidebar snapshot refresh is still owed.
   * @param rendererWakeArmed Whether a busy renderer will wake the loop when its gate opens, so
   *   the owed refresh needs no frame request of its own.
   */
  void noteSidebarPreviewDemand(bool foregroundAcknowledged, bool compactSheet,
                                bool thumbnailDemand, bool refreshPending, bool rendererWakeArmed);
  /**
   * Keep an owed sidebar snapshot refresh scheduled on a frame that cannot take it.
   *
   * @param rendererBusy Whether the render worker was busy when the sidebars began drawing.
   * @param interactionActive Whether an active canvas drag/edit gesture defers sidebar refreshes.
   * @param compactSheet Whether the compact sheet, which renders no raster rows, is showing.
   */
  void keepOwedSidebarRefreshScheduled(bool rendererBusy, bool interactionActive,
                                       bool compactSheet);
  void trimFontPreviewMemory();
  [[nodiscard]] FormatBarFontPreview fontPreviewForFamily(std::string_view family);
  void renderSamplePicker(const ImVec2& paneOrigin, const ImVec2& contentRegion);
  void renderSourcePaneSplitter(float windowWidth, float paneOriginY, float paneHeight,
                                float sourcePaneEdgeX);
  /// Submit the host window and DockSpace that own the canvas (central node) and
  /// the right-column dockable panels, (re)building the default locked layout on
  /// first frame, after a reset, or when the docked-panel set changes.
  void renderDockSpaceHost(float hostX, float hostY, float hostWidth, float hostHeight);
  [[nodiscard]] std::optional<Box2d> compactPanelScreenRect() const;
  void renderLayerPanelContents();
  void maybeLogResourceDiagnostics(const FrameCostBreakdown& frameCost);
  void maybeLogFrameMissTelemetry(const FrameCostBreakdown& frameCost);
  [[nodiscard]] bool highlightSelectionSourceIfNeeded();
  /// Reset reference highlights and refocus the source pane for a changed canvas selection.
  void highlightChangedSelectionSource(bool preserveSourceEditCursor);
  /// Apply a deferred selection focus once the source pane mirrors pending document edits.
  /// @return True when the focus partition was recomputed.
  bool applyDeferredSourceFocusIfReady();
  /// Recompute selection focus when a document edit rewrote the source under an unchanged
  /// selection (a z-order move, or an edit to a sibling), once the source pane matches the document
  /// source.
  /// @param preserveSourceEditCursor True while the edit came from typing inside the focus range;
  /// the source caret and scroll position are then left alone.
  /// @return True when the focus partition was recomputed.
  bool refreshSourceFocusAfterDocumentEdit(bool preserveSourceEditCursor);
  /// True while text typed in the source pane has not reached the document source yet.
  [[nodiscard]] bool sourcePaneTextAheadOfDocument() const;
  /// First source-pane line of the primary selected element, if it has a source location.
  [[nodiscard]] std::optional<int> selectedElementSourceLine() const;
  [[nodiscard]] std::vector<svg::SVGElement> sourceHoverElements() const;
  [[nodiscard]] std::vector<SourceByteRange> sourceHoverRangesForElements(
      const std::vector<svg::SVGElement>& elements) const;
  [[nodiscard]] std::vector<svg::SVGElement> referenceHighlightElements() const;
  [[nodiscard]] std::vector<svg::SVGElement> combinedSourcePreviewElements() const;
  void beginSourceStructuralDrag(std::string_view source, int startedLine);
  void evaluateXmlSourceStructuralDragTarget(std::string_view source, const Coordinates& target);
  void updateCssSourceStructuralDrag(std::string_view source);
  void updateSourceStructuralDrag();
  void clearSourceStructuralDrag();
  void updateSourceHoverPreview();
  void refreshReferenceHighlightSummaryIfNeeded();
  void applyReferenceHighlightPreview();
  void setReferenceHighlightChipHovered(bool hovered);
  struct SelectionChipBounds {
    Box2d documentBounds;
    Box2d screenBounds;
    Vector2d chipAnchorScreen = Vector2d::Zero();
    Box2d imageScreenRect;
  };
  [[nodiscard]] std::optional<Box2d> referenceHighlightChipScreenRect(std::string_view label) const;
  [[nodiscard]] std::optional<SelectionChipBounds> selectionChipBounds(
      const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview) const;
  [[nodiscard]] std::optional<Box2d> selectionSizeChipScreenRect(std::string_view label,
                                                                 const Vector2d& chipAnchorScreen,
                                                                 const Box2d& imageRect) const;
  void renderSelectionSizeChip(
      const SelectionTransformHandleIntent& hoverTransformIntent,
      const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview,
      const std::optional<Box2d>& focusChip = std::nullopt);
  void renderReferenceHighlightChip();
  /// Discoverability hint while the text tool is idle: double-click places
  /// point text, drag draws a text box. Bottom-center of the render pane.
  void renderTextToolHint();
  [[nodiscard]] SelectionChromeDetail selectionChromeDetailForActiveTool() const;
  bool flushQueuedMutationAndRefreshOverlay();
  void applyPendingWritebacksWhenRendererIdle(bool rendererBusy);
  bool flushInteractiveDragMutationAndRequestRender();
  /// Re-run the post-flush presentation refresh after a tool that flushes the
  /// document internally (the text tool's wrap measurement).
  void refreshAfterToolDrivenFlush();
  /// Low-latency post-flush path for ordinary text entry. Source mirroring and
  /// selection-bounds refresh are deferred to the next frame; caret/session
  /// chrome is already driven directly by TextTool state.
  void refreshAfterTextTypingFlush();
  /// Keyboard handling while the in-canvas text editing session is active:
  /// typing, caret movement, Cmd+B/I/U style toggles, Escape commit.
  void handleTextEditingKeyboard();
  /// On a Select-tool double-click, hand an unlocked text hit directly to
  /// TextTool so the same press opens editing and places the caret.
  bool tryBeginTextEditingFromSelectDoubleClick(const Vector2d& documentPoint,
                                                MouseModifiers modifiers);
  /// Emulated canvas scrollbars along the pane edges: they represent the
  /// document extent relative to the viewport and pan the canvas when
  /// dragged. The pane window itself never scrolls.
  void renderCanvasScrollbars();
  /// Point the render coordinator's live-geometry preview at the element the active tool is
  /// shaping (see \ref Tool::drawsLivePreview), or keep it alive after the session ends until the
  /// async raster of the final geometry lands, clearing it otherwise. Called before every overlay
  /// capture.
  void updateToolLivePreviewTarget();
  void openRenderPaneContextMenu(const Vector2d& documentPoint);
  /// Pixels per document unit for pointer hit tests. Lower than the visual scale on touch layouts,
  /// so that a finger gets a larger hit region.
  [[nodiscard]] double pointerHitTestScale() const;
  void renderRenderPaneContextMenu();
  [[nodiscard]] bool beginRenderPaneContextMenu();
  [[nodiscard]] std::optional<StyleFocus> styleFocusAtSourceOffset(std::size_t sourceOffset) const;
  [[nodiscard]] std::optional<StyleFocus> styleFocusAtSourceCursor();
  void applyStyleFocus(StyleFocus styleFocus);
  void syncSelectionFromSourceCursorIfNeeded();
  void applySourcePartition(FocusPartition partition);
  void updateSourceFocusView(bool scrollToSelection = false);
  /// True while document edits have not reached the source pane: queued mutations or flushed source
  /// deltas that the source writeback has not mirrored yet.
  [[nodiscard]] bool sourcePaneAwaitsDocumentEdits() const;
  void clearSourceStyleDecorations(bool pending);
  void updateSourceStyleDecorations();
  [[nodiscard]] bool ensureStyleSourceAnnotationsReady(const std::string& documentSource,
                                                       std::uint64_t documentGeneration,
                                                       std::uint64_t sourceVersion);
  [[nodiscard]] DetachedStyleSourceAnnotations takeReadyStyleSourceAnnotations();
  /// Adopt a ready annotation result only when document access is immediately available.
  void adoptReadySourceStyleAnnotations();
  void applySourceStyleDecorationChipClick();
  void setSourceFocusMode(bool enabled);
  void toggleSourceFocusMode();
  void setSourcePaneVisible(bool visible);
  void revealSourceRange(SourceByteRange byteRange);

  gui::EditorWindow& window_;
  /// Holds \ref window_'s one-shell claim (\ref gui::EditorWindow::attachShell) for this shell's
  /// lifetime. Declared right after \ref window_ so the claim is taken before any member starts
  /// the render worker and released only after every member is destroyed.
  struct WindowClaim {
    /// Takes \p host's claim, aborting if another live shell holds it.
    explicit WindowClaim(gui::EditorWindow& host);
    ~WindowClaim();

    WindowClaim(const WindowClaim&) = delete;
    WindowClaim& operator=(const WindowClaim&) = delete;

    gui::EditorWindow& window;  //!< Claimed window.
  };
  WindowClaim windowClaim_;
  EditorShellOptions options_;
  bool valid_ = false;

  EditorApp app_;
  SelectTool selectTool_;
  PenTool penTool_;
  TextTool textTool_;
  ShapeTool rectangleTool_{ShapeKind::Rectangle};
  ShapeTool ellipseTool_{ShapeKind::Ellipse};
  ShapeTool lineTool_{ShapeKind::Line};
  /// `Tool` objects indexed by \ref ToolId; null for tools the shell implements itself.
  std::array<Tool*, kToolCount> toolObjects_ = {&selectTool_,    &selectTool_,  &penTool_,
                                                &textTool_,      nullptr,       nullptr,
                                                &rectangleTool_, &ellipseTool_, &lineTool_};
  ToolId activeTool_ = ToolId::Select;
  /// Tool whose session last drew the live preview, which keeps it until the raster catches up.
  std::optional<ToolId> livePreviewTool_;
  /// Tool each palette slot shows, indexed by \ref ToolbarSlot: the slot's most recently active
  /// tool.
  std::array<ToolId, kToolbarSlotCount> slotTools_ = kToolbarTools;
  std::optional<float> selectionFlyoutWakeSeconds_;
  struct XrayCandidate {
    svg::SVGElement element;
    std::string label;
    Path outline;
  };
  struct XraySnapshot {
    std::optional<Vector2d> point;
    std::uint64_t generation = 0;
    std::uint64_t version = 0;
    std::optional<svg::SVGElement> scope;
    std::optional<svg::SVGElement> instance;
    std::vector<XrayCandidate> candidates;
  };
  XraySnapshot xray_;
  std::size_t xrayEmphasis_ = 0;
  bool xrayAdditive_ = false;
  ToolId previousEyedropperTool_ = ToolId::Select;
  PaintTarget activePaintTarget_ = PaintTarget::Fill;
  PaintTarget eyedropperTarget_ = PaintTarget::Fill;
  std::uint64_t eyedropperDocumentGeneration_ = 0;
  std::vector<svg::SVGElement> eyedropperSelection_;
  TextEditor textEditor_;
  int sourceFontSizePercent_ = 100;
  SourceDiagnosticsPanel sourceDiagnosticsPanel_;
  std::optional<StructuredCssTarget> sourceCssDragTarget_;
  std::optional<StructuredCssTarget> markedCssMoveSource_;
  std::optional<svg::SVGElement> sourceStructuralDragElement_;
  std::optional<svg::SVGElement> sourceStructuralMoveTarget_;
  std::optional<SourceStructuralMovePlan> sourceStructuralMovePlan_;
  std::optional<bool> sourceFocusModeBeforeStructuralDrag_;
  /// Backing store for shape Cut/Copy/Paste. Holds the headered
  /// `# donner-shape-clipboard v1` payload (see `ShapeClipboardPayload`).
  std::unique_ptr<ClipboardInterface> shapeClipboard_;
  /// Ids of just-pasted elements to select once the PasteShapes reparse lands.
  /// Resolved against the new document in the next `flushFrame()` and cleared.
  std::vector<std::string> pendingPasteSelectionIds_;
  /// Most recent "Convert Text to Outlines" failure reason, surfaced to the user
  /// (the command reports the blocking element rather than partially mutating).
  std::string lastConvertTextError_;
  GlTextureCache textures_;
  /// Layers-panel thumbnail texture cache. Uploads each row's Donner-rendered
  /// preview bitmap to a GL/WGPU texture (same path as the render pane) keyed by
  /// row stable id, so ImGui can blit the real thumbnail instead of a swatch.
  GlTextureCache thumbnailTextures_;
  /// Dedicated cache for the bounded welcome catalog. It is intentionally
  /// separate from row thumbnails, whose retention sweep follows live layers.
  GlTextureCache sampleThumbnailTextures_;
  /// Lazily rendered family-name previews. Only visible dropdown rows enter
  /// this dedicated cache, so desktop system-font enumeration stays cheap.
  GlTextureCache fontPreviewTextures_;
  /// Toolbar tool-icon texture cache. Holds the Donner-rendered white-mask
  /// bitmaps for the palette icons, keyed by a stable per-icon id. Never
  /// retention-swept (unlike `thumbnailTextures_`), so the four icons upload
  /// once and persist for the process lifetime.
  GlTextureCache toolbarIconTextures_;
  /// Texture of the paint popup's ramp preview.
  GlTextureCache gradientRampTextures_;
  /// Clean offscreen renderer used only for Layers-panel thumbnails. This
  /// shares the editor's Geode device but is never bound to the live framebuffer,
  /// so row previews cannot inherit presentation state from the main renderer.
  svg::Renderer layerThumbnailRenderer_;
  /// Owned CPU fallbacks and GPU snapshots for built-in sample cards. Their offscreen renderer
  /// lives on the existing asynchronous render worker and shares its production renderer/device.
  std::vector<std::optional<svg::RendererBitmap>> sampleThumbnailBitmaps_;
  std::vector<std::shared_ptr<const svg::RendererTextureSnapshot>> sampleThumbnailTextureSnapshots_;
  std::vector<GlTextureCache::ThumbnailTextureView> sampleThumbnailViews_;
  std::vector<bool> sampleThumbnailReady_;
  std::vector<bool> sampleThumbnailRegistrationPending_;
  std::vector<bool> sampleThumbnailRegistrationFailed_;
  int sampleThumbnailRegistrationFrame_ = -1;  ///< ImGui frame owning the registration token.
  bool sampleThumbnailRegistrationAvailable_ =
      true;  ///< Whether that frame may attempt another card registration.
  /// Cards whose packaged source was requested once; a pending source wakes the loop on arrival.
  VectorSet<std::size_t> sampleThumbnailSourceRequests_;
  /// Presentation admission that must complete on the GPU before the next preview is submitted.
  std::optional<std::uint64_t> sampleThumbnailPresentationAdmission_;
  bool captureSampleThumbnailPixelsForTesting_ = false;
  std::size_t sampleThumbnailGenerationCursor_ = 0;
  std::optional<std::size_t> sampleThumbnailInFlightIndex_;
  bool samplePickerHasPresentedFrame_ = false;
  /// Set when the worker refused a thumbnail request because its runtime was
  /// still initializing, a source or registration is still pending, or an input
  /// frame deferred owed previews. Nothing else wakes the on-demand loop for
  /// those, so the picker arms its own short idle retry. @see nextIdleWakeSeconds
  bool sampleThumbnailRetryPending_ = false;
  VectorMap<std::string, std::optional<svg::RendererBitmap>> fontPreviewBitmaps_;
#ifndef __EMSCRIPTEN__
  std::unique_ptr<FontPreviewCache> fontPreviewCache_;
#endif
  std::deque<std::string> fontPreviewOrder_;
  std::deque<std::string> pendingFontPreviews_;
  std::vector<std::string> backgroundFontPreviewFamilies_;
  std::optional<std::string> fontPreviewInFlight_;
  /// Pending attempts survive their temporary preview document and FontManager.
  struct PendingPreviewFonts {
    std::vector<svg::FontFaceDependency> dependencies;
    std::uint64_t wakeRevision = 0;
    std::uint64_t taskGeneration = 0;
  };
  struct PreviewFontIdentity {
    std::uint64_t resourceRevision = 0;
    std::vector<svg::FontFaceDependency> dependencies;
  };
  VectorMap<std::string, PendingPreviewFonts> waitingFontPreviews_;
  VectorMap<std::size_t, PendingPreviewFonts> waitingSamplePreviews_;
  VectorMap<std::string, PreviewFontIdentity> fontPreviewIdentities_;
  VectorMap<std::size_t, PreviewFontIdentity> samplePreviewIdentities_;
  std::unordered_set<std::string> visibleFontPreviewFamilies_;
  VectorSet<std::size_t> visibleSamplePreviewIndices_;
  VectorSet<std::size_t> finishedSamplePreviewIndices_;
  std::uint64_t previewTaskGeneration_ = 1;
  /// Only immutable asset IDs survive an output preflight; no output action is retained.
  VectorMap<std::string, svg::FontFaceDependency> outputFontDemand_;
  VectorSet<std::string> explicitFontRetries_;
  std::uint64_t outputFontDocumentGeneration_ = 0;
  std::uint64_t outputFontSourceVersion_ = 0;
  std::uint64_t outputFontAuthoredFrameVersion_ = 0;
  /// The mutex synchronizes copied store callbacks against shell teardown.
  struct CatalogFontWakeTarget {
    donner::Mutex mutex;
    gui::EditorWindow* window = nullptr;
  };
  std::shared_ptr<CatalogFontWakeTarget> catalogFontWakeTarget_;
  std::uint32_t catalogFontSession_ = 0;
  /// Bundled + system font catalog. It is declared before the render coordinator so it outlives
  /// every worker-side FontManager and offscreen renderer during reverse-order destruction.
  svg::FontCatalog fontCatalog_;
#ifdef __EMSCRIPTEN__
  /// Editor task scheduler created on the application pthread. Declared before `renderCoordinator_`
  /// so the render worker joins and releases its adopted slot before the scheduler shuts down.
  tasks::TaskScheduler taskScheduler_;
#endif
  RenderCoordinator renderCoordinator_;
  RotateCursorSet rotateCursorSet_;
#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
  bool nativeCursorInitializationPending_ = false;
  bool nativeCursorFirstPresentationObserved_ = false;
#endif
#ifdef __EMSCRIPTEN__
  bool embeddedIconFirstPresentationStatsPublished_ = false;
#endif
  DocumentSyncController documentSyncController_;
  ViewportInteractionController interactionController_;
  svg::SVGDocumentHandle documentViewBoxCacheDocument_;
  std::optional<Box2d> documentViewBoxCache_;
#ifndef __EMSCRIPTEN__
  std::optional<ViewportState> pendingViewportReplayOverride_;
  std::optional<EditorShellDocumentReplayInput> pendingDocumentSpaceReplayInput_;
  bool textChromeMeasurementBlockedForReplay_ = false;
#endif
  /// Selects what the current save dialog writes.
  enum class SaveTarget { Document, Viewport, ViewportWithOverlay, Session };
  SaveTarget saveTarget_ = SaveTarget::Document;
  SessionSvgRecording sessionRecording_;
  SessionArtworkCapture sessionArtworkCapture_;
  bool sessionTrailingCapture_ = false;
  bool sessionSavedTexturedLines_ = true;
  bool sessionRecordingToolbarOpen_ = false;
  bool sessionStopRequested_ = false;
  std::optional<std::chrono::steady_clock::time_point> sessionCountdownEnd_;
  std::optional<std::chrono::steady_clock::time_point> sessionRecordingStart_;
  std::chrono::steady_clock::time_point nextSessionCapture_;
  SessionSvgRecording::Time sessionRecordingEnd_{0};
  std::shared_ptr<const std::string> sessionArtwork_;
  std::uint64_t sessionArtworkVersion_ = 0;
  Box2d sessionArtworkBounds_;
  std::vector<PresentationPose> sessionArtworkPoses_;
  std::map<ImTextureID, std::string> sessionUiTextures_;
  SessionUiShapeCache sessionUiCache_;
  std::string sessionControlsSvg_;
  std::map<std::pair<std::uintptr_t, double>, SessionSvgRecording::Pointer> nativeCursorCache_;
  std::optional<SessionSvgRecording::Pointer> captureSessionPointer(const Box2d& region);
  std::optional<SessionSvgRecording::Pointer> installedSessionCursor();
  std::string sessionRecordingPath_;
  std::string sessionRecordingNotice_;
  /// True in the first frame of the paste message, which ImGui uses only to measure it.
  bool pasteErrorAppearing_ = false;
  /// Chosen native save path awaiting a render/font readiness retry.
  std::optional<std::string> pendingNativeSavePath_;
  /// The document selected in the native panel; a later document must not inherit its path.
  std::uint64_t pendingNativeSaveDocumentGeneration_ = 0;
  /// A stalled renderer or font load must eventually end the native save with an actionable error.
  std::chrono::steady_clock::time_point pendingNativeSaveDeadline_;
#ifdef __EMSCRIPTEN__
  static constexpr bool contentOnlyCaptureThisFrame_ = false;
  static constexpr bool previousFrameWasContentOnlyCapture_ = false;
#else
  bool contentOnlyCaptureForNextFrame_ = false;
  bool contentOnlyCaptureThisFrame_ = false;
  bool previousFrameWasContentOnlyCapture_ = false;
#endif
  /// History commands waiting for the render worker to release document read access.
  std::deque<HistoryAction> pendingHistoryActions_;
  bool requestRenderAtEndOfFrame_ = false;
  /// True when `maybeRequestRender` explicitly declined to post a render on the latest frame.
  bool deferredRenderDeclinedThisFrame_ = false;
  /// Render-pane ImGui scroll state sampled each frame for diagnostics.
  float renderPaneScrollYForDiagnostics_ = 0.0f;
  float renderPaneScrollMaxYForDiagnostics_ = 0.0f;
  /// True when an actively-moving pen drag flushed new path geometry this UI
  /// frame. The end-of-frame render request is skipped for such frames so the
  /// async worker stays idle during continuous pen drags: the live preview
  /// presents the geometry, and an idle worker guarantees the next drag
  /// frame's flush is never deferred behind a busy render.
  bool penDragFlushedThisFrame_ = false;
  EditorInputBridge inputBridge_;
  MenuBarPresenter menuBarPresenter_;
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  std::unique_ptr<NativeMenuMac> nativeMenu_;
#endif
  SamplePickerController samplePickerController_;
  SamplePickerPresenter samplePickerPresenter_;
  TextFormatBarPresenter textFormatBarPresenter_;
  std::optional<svg::SVGElement> formatBarSnapshotSelection_;
  /// Document-derived fields only; font previews and live UI handles are rebuilt per frame.
  FormatBarState formatBarSelectionSnapshot_;
  SidebarPresenter sidebarPresenter_{[this] { renderStructuredCssInspector(); },
                                     [this] { renderAnimateSelectionAction(); }};
  /// A loaded sample has replaced the welcome document, but Layers and Inspector have not yet
  /// captured an idle snapshot of it. Kept until refresh succeeds so a busy renderer or a
  /// trickled input transition cannot consume the only follow-up frame.
  bool sidebarSnapshotRefreshPending_ = false;
  /// Last paint presentation read while the document was idle. The renderer
  /// owns the document registry while busy, so worker frames replay this
  /// value instead of substituting the unrelated authoring paint. The owner
  /// fields prevent a drag that changes selection from replaying the previous
  /// element's paint.
  std::unique_ptr<internal::ToolbarPaintState> toolbarPaintSnapshot_;
  /// State and actions of the fill and stroke popup.
  PaintPopupController paintPopup_;
  /// Identity of the document, selection and target the popup last read, to skip unchanged reads.
  struct PaintPopupReadKey {
    std::uint64_t documentGeneration = 0;    ///< Loaded document.
    std::uint64_t frameVersion = 0;          ///< Document frame version.
    std::vector<svg::SVGElement> selection;  ///< Selected elements.
    PaintTarget target = PaintTarget::Fill;  ///< Popup target.
    bool operator==(const PaintPopupReadKey&) const = default;
  };
  std::optional<PaintPopupReadKey> paintPopupReadKey_;
  /// Whether the popup may edit this frame: the renderer is idle and authoring is not suspended.
  bool paintPopupCanEdit_ = false;
  /// Set while \ref finishPaintPopupGesturesBeforeDrawing runs deferred popup work, which waits
  /// for the document rather than for an idle frame.
  bool forcePaintPopupEdits_ = false;
  /// Flush rounds a forced popup run gives writebacks that queue further edits before it leaves
  /// the rest for a later frame. Tests lower it to model work that does not drain.
  int forcedPaintPopupFlushRounds_ = 4;
  /// A popup edit made while the popup could not edit, with what it was made on.
  struct DeferredPaintPopupEdit {
    std::function<void()> edit;                    ///< The edit.
    std::uint64_t documentGeneration = 0;          ///< Loaded document.
    std::vector<svg::SVGElement> selection;        ///< Selected elements.
    PaintProperty property = PaintProperty::Fill;  ///< Property the popup showed.
    ImGuiID valueControl = 0;  ///< Control whose value the edit sets, or 0 for a discrete edit.
  };
  /// Popup edits waiting for a frame that can edit, oldest first. Closing the popup drops them.
  std::vector<DeferredPaintPopupEdit> deferredPaintPopupEdits_;
  /// Notice shown at the bottom of the popup until it closes, for an edit it refused.
  std::string paintPopupNotice_;
  /// Whether a gesture ended while the popup could not edit, to be ended on the next frame that
  /// can.
  bool paintPopupGestureEndDeferred_ = false;
  /// Screen rectangle of the ramp preview, for mapping pointer positions to stop offsets.
  Box2d paintRampRect_;
  /// Whether the active ramp press targeted a visible stop marker, even before a deferred press.
  bool paintRampStopDragIntended_ = false;
  /// Latest Donner-rendered ramp preview and the key of the SVG it shows.
  struct GradientRampPreview {
    std::uint64_t key = 0;       ///< Hash of the preview SVG source.
    svg::RendererBitmap bitmap;  ///< Rendered preview.
  };
  std::optional<GradientRampPreview> gradientRampPreview_;
  /// Key of the ramp preview on the auxiliary lane.
  std::optional<std::uint64_t> gradientRampInFlight_;
  /// Key of the last ramp preview that failed to render, which is not requested again.
  std::optional<std::uint64_t> gradientRampFailedKey_;
  svg::SVGDocumentHandle toolbarPaintSnapshotDocument_;
  std::optional<Entity> toolbarPaintSnapshotSelection_;
  /// Number of live selection-identity reads performed by the paint toolbar. Test-only
  /// observability for the document-handoff boundary.
  std::uint64_t toolbarLiveSelectionIdentityReadsForTesting_ = 0;
  /// Document-derived menu/shortcut state from the last idle UI epoch. Busy frames must replay
  /// these values instead of traversing the live registry behind the worker's write guard.
  bool cachedCanvasHasSelectableElements_ = false;
  bool cachedSelectionIsAllText_ = false;
  TextInspectorPanel textInspectorPanel_;
  LayersPanel layersPanel_;
  /// Element hovered in the Layers panel as of the last frame, fed into the
  /// source-hover preview so the canvas and source pane highlight the element
  /// under the cursor - mirroring source-pane hover. Reset when no row is
  /// hovered.
  std::optional<svg::SVGElement> layersPanelHoverElement_;
  /// ImGui frame in which \ref handleFrameShortcuts saw a tool session owning the keyboard, or -1.
  int toolSessionKeyboardFrame_ = -1;
  CompositorDebugPanel compositorDebugPanel_;
  RenderPanePresenter renderPanePresenter_;
  DialogPresenter dialogPresenter_;
  NativeDialogCoordinator nativeDialogs_;
  BrowserFileDialog browserDialogs_;
  bool browserSavePending_ = false;
  /// Logical document lifetime; source reparse and Revert keep the same file session.
  std::uint64_t documentSessionId_ = 0;
  std::uint64_t browserSaveSessionId_ = 0;
  std::uint64_t browserSavedFrameVersion_ = 0;
  std::chrono::steady_clock::time_point browserSaveDeadline_;
  std::optional<std::string> browserSavedSource_;
  /// Owns where this frame's document pixels land. Constructed once for the
  /// session's presentation target, so the per-frame path carries no platform
  /// fork. Never null after construction.
  std::unique_ptr<DocumentPresenter> documentPresenter_;
  std::optional<gui::EditorWindow::PresentedDocumentFrameIdentity>
      foregroundPresentationObligation_;
#ifdef DONNER_EDITOR_WGPU
  std::unique_ptr<FramebufferCheckerboardRenderer> directCheckerboardRenderer_;
  std::unique_ptr<svg::RendererGeode> directDocumentRenderer_;
  std::unique_ptr<svg::RendererGeode> directOverlayRenderer_;
#else
  std::unique_ptr<DocumentPresentationCompositor> documentPresentationCompositor_;
#endif

  std::string lastWindowTitle_;
  bool viewportInitialized_ = false;
  /// Screen rectangle of the load-failure notice's Show in Source button, while it is shown.
  std::optional<Box2d> loadFailureRevealButtonRect_;
  /// Zoom to Fit was requested and is applied once the render pane has laid out this frame.
  bool zoomToFitPending_ = false;
  /// Window framebuffer size the last full UI frame laid out against.
  Vector2i lastFullFrameWindowSize_ = Vector2i(-1, -1);
  /// Previous frame's canvas (render pane) content-region size. The fallback half of
  /// `RenderPaneViewportLatchReady`, for dock trees its geometry policy does not describe.
  Vector2d lastRenderPaneContentSize_ = Vector2d(-1.0, -1.0);
  /// Size of the DockSpace central node as of this frame's dock-host pass, or zero before the
  /// DockSpace has built one.
  Vector2d dockCentralNodeSize_ = Vector2d::Zero();
  /// Screen origin of the DockSpace central node as of this frame's dock-host pass.
  Vector2d dockCentralNodeOrigin_ = Vector2d::Zero();
  /// Dock host rect the shell itself submitted this frame, in screen pixels, and the same rect
  /// from the previous frame. Both are computed from the window size and the shell's own pane
  /// state rather than read back from ImGui, so comparing them detects a moving layout that no
  /// amount of ImGui introspection could.
  LayoutRect dockHostRect_;
  LayoutRect previousDockHostRect_;
  /// Requested width (in pixels) of the right-side panel column. Seeds the
  /// initial DockSpace right-column split; after the layout is built the
  /// DockSpace owns panel sizing.
  float rightPaneWidth_ = 420.0f;
  /// Whether the DockSpace panel layout is locked (default). While locked the
  /// layout structure is fixed: no new splits and no tear-off, but the existing
  /// splitters stay resizable so the right column width and panel heights can
  /// be adjusted; an unlock toggle lives in the View menu.
  bool dockLayoutLocked_ = true;
  /// Set for one frame by the View menu's "Reset Layout" item to rebuild the
  /// default layout, discarding any persisted/rearranged state.
  bool dockLayoutResetRequested_ = false;
  /// Whether the DockSpace layout has been built (or adopted from the persisted
  /// .ini) at least once this session.
  bool dockLayoutBuilt_ = false;
  /// Whether the canvas-only compact DockSpace has been built this session.
  bool compactDockLayoutBuilt_ = false;
  /// Whether the active DockSpace includes persistent sidebars. Used to rebind
  /// the canvas between separate desktop and compact roots on profile changes.
  bool dockSidebarsIncludedInLayout_ = true;
  /// Whether the currently built layout reserves a node for the Compositor
  /// Debug Info panel in the inspector area. Tracks \ref showCompositorDebugPanel_
  /// so toggling the panel rebuilds the layout to add or reclaim its slot.
  bool dockCompositorIncludedInLayout_ = false;
  std::vector<svg::SVGElement> lastHighlightedSelection_;
  std::optional<svg::SVGElement> lastHighlightedEditingScope_;
  std::optional<svg::SVGElement> useBadgeSelection_;
  IsolationTrail cachedTrail_;
  std::optional<svg::SVGElement> trailScope_;
  std::optional<svg::SVGElement> trailInstance_;
  std::uint64_t trailSourceVersion_ = 0;
  std::optional<svg::SVGElement> focusChromeScope_;
  std::optional<svg::SVGElement> focusChromeUse_;
  std::vector<Box2d> focusChromeBounds_;
  std::optional<Box2d> focusChromeStationaryBounds_;
  std::string focusChromeLabel_;
  std::uint64_t focusChromeGeometryRevision_ = 0;
  std::vector<Box2d> focusChromeSelectionBounds_;
  std::vector<Transform2d> focusChromeInstanceTransforms_;
  std::vector<std::optional<Box2d>> focusChromeStationaryOccurrenceBounds_;
  std::vector<Box2d> focusChromePresentedSelectionBounds_;
  std::vector<svg::SVGElement> focusChromeSelection_;
  std::uint64_t focusChromeVersion_ = 0;
  std::optional<svg::SVGElement> lastTreeSelection_;
  std::optional<ImVec2> lastPostedScreenPoint_;
  /// The last drag frame's input to \ref dragTool, to skip frame requests when it is unchanged.
  std::optional<std::pair<Vector2d, MouseModifiers>> lastToolDragInput_;
  /// True while replayed document-space input drives \ref dragTool, whose live button stays up.
  bool toolDragReplayDriven_ = false;
  bool treeviewPendingScroll_ = false;
  std::uint64_t resourceDiagnosticsFrame_ = 0;
  std::uint64_t frameTelemetryFrame_ = 0;
  std::uint64_t lastLoggedPresentationPeakBytes_ = 0;
  std::uint64_t lastLoggedWgpuTextureCreates_ = 0;
  std::uint64_t lastLoggedWgpuBufferCreates_ = 0;
  bool frameMissTelemetryWriteErrorLogged_ = false;
  /// Full UI-frame cost most recently published to diagnostics/readback.
  FrameCostBreakdown latestFrameCostForReadback_;
  /// Direct document presentation cost completed after the last shell frame.
  FrameCostBreakdown::DirectPresentation lastDirectPresentationCost_;
  /// Wall time the last immediate chrome pass spent drawing, in milliseconds.
  double lastImmediateChromeDrawMs_ = 0.0;
  /// Whether a chrome plan was produced for the most recent frame.
  ///
  /// This records the coordinator-side half of the chrome pass: the shell had a selection chrome
  /// snapshot to draw and handed a plan down for it. It is not a claim that a pass was installed or
  /// that anything was drawn, because whether the plan reaches a draw also depends on the build
  /// configuration and on a direct overlay renderer existing.
  ///
  /// False means the frame had no chrome to draw at all, which is correct only for the content-only
  /// capture and the sample picker. Any other false is the selection outline dropping out for a
  /// frame, so this is the invariant the presentation tests assert on.
  bool immediateChromePlanProduced_ = false;
  bool treeSelectionOriginatedInTree_ = false;
  bool sourceSelectionOriginatedInText_ = false;
  bool sourceFocusOriginatedInStyle_ = false;
  ReferenceHighlightSummary referenceHighlightSummary_;
  std::vector<svg::SVGElement> lastReferenceHighlightSelection_;
  bool referenceHighlightActive_ = false;
  bool referenceHighlightChipHovered_ = false;
  std::vector<StyleSourceContribution> styleSourceContributions_;
#if DONNER_THREADING_ENABLED
  std::future<DetachedStyleSourceAnnotations> styleSourceAnnotationsFuture_;
#else
  std::optional<DetachedStyleSourceAnnotations> pendingStyleSourceAnnotations_;
#endif
  std::uint64_t styleSourceAnnotationPendingDocumentGeneration_ = 0;
  std::uint64_t styleSourceAnnotationPendingSourceVersion_ = 0;
  bool styleSourceDecorationsValid_ = false;
  std::uint64_t styleSourceDecorationDocumentGeneration_ = 0;
  std::uint64_t styleSourceDecorationSourceVersion_ = 0;
  std::optional<Vector2d> renderContextMenuDocumentPoint_;
  std::optional<svg::SVGElement> renderContextMenuHitElement_;
  bool renderContextMenuOpenRequested_ = false;
  /// Suppress source-pane reselection/scrolling when a source edit remaps the same selection while
  /// the cursor remains inside the active focus partition.
  bool preserveSourceEditFocusCursor_ = false;
  /// Scroll request of a selection focus update deferred until the source pane mirrors pending
  /// document edits. Focus line ranges are document-source lines: applied to a lagging source pane
  /// they fold the wrong lines, and mirroring the edits afterwards shifts them again.
  std::optional<bool> deferredSourceFocusScroll_;
  /// Document source version the selection focus was last computed against. The source pane remaps
  /// focus line ranges through each edit, which cannot follow an element that moved: a structural
  /// move is a delete plus an insert, so the remapped ranges keep the element's old lines.
  std::uint64_t sourceFocusSourceVersion_ = 0;
  /// \ref selectedElementSourceLine when the selection focus was last computed.
  std::optional<int> sourceFocusSelectionLine_;
  /// Set when a fast-path click consumed the
  /// pending click without going through the `!isBusy()`-gated post-
  /// onMouseDown cache refresh. The follow-up fires on the next idle
  /// frame so re-drag hit testing catches up without posting a
  /// pre-move render ahead of the drag update.
  bool pendingClickFollowupAfterIdle_ = false;
  std::optional<double> pendingSelectClickStartSeconds_;
  bool sourceFocusMode_ = true;
  /// Preferred width for the source pane when it is visible.
  float sourcePaneWidth_ = 560.0f;
  /// Linear progress for the source-pane slide animation.
  float sourcePaneRevealProgress_ = 0.0f;
  bool sourcePaneVisible_ = false;
  bool showSamplePicker_ = false;
  bool welcomePlaceholderActive_ = false;
  /// Keep the picker covering the render pane until the selected sample has a current-viewport
  /// presentation. This prevents the startup placeholder surface from becoming user-visible.
  bool samplePresentationPending_ = false;
  std::string activeSampleId_;
  std::string pendingSampleLoadId_;
  std::string sampleLoadError_;
  bool pendingNewDocument_ = false;
  bool pendingSampleLoadNeedsConfirmation_ = false;
  bool pendingSampleLoadDiscardConfirmed_ = false;
  /// Current compact sheet state. Desktop keeps the source/sidebar preferences
  /// above intact so switching profiles does not rewrite user layout choices.
  bool compactPanelVisible_ = false;
  bool compactInspectorSheet_ = false;
  EditorAdaptiveUiLayout adaptiveUiLayout_;
  /// Whether the Compositor Debug Info panel window renders. Off by default: it is a
  /// developer-facing composite-tile diagnostics view, toggled on via the View
  /// menu. The user-facing Layers panel is unrelated and always visible.
  bool showCompositorDebugPanel_ = false;
  /// Draw compositor tile geometry and identity directly over the canvas.
  bool compositorTileOverlay_ = false;
  /// Render-pane frame-timing/perf overlay mode. Off by default; set via the
  /// View menu's Performance Overlay submenu.
  PerfOverlayMode perfOverlayMode_ = PerfOverlayMode::Off;
  /// How the render worker uses the compositor (full / filters only / not at
  /// all). Full compositing by default; set via the View menu's Composited
  /// Rendering submenu and applied to the render worker through
  /// `RenderWorker::setCompositedRenderingMode`.
  CompositedRenderingMode compositedRenderingMode_ = CompositedRenderingMode::On;
  /// Whether the Geode geometry debug overlay is enabled on the document
  /// renderer. It shows the dynamically-dilated post-vertex Slug quad
  /// triangles in one frame-final root-target pass. While enabled, the editor
  /// forces flat full-document compositor presentation so retained tiles
  /// cannot crop or cover the wireframe.
  /// Off by default; toggled via the View menu and applied to the render worker
  /// through `RenderWorker::setGeometryDebugOverlayEnabled`.
  bool geometryDebugOverlay_ = false;

  ImFont* uiFontBold_ = nullptr;
  ImFont* codeFont_ = nullptr;

#ifndef __EMSCRIPTEN__
  /// Optional UI-input recorder. Populated when `options_.reproOutputPath`
  /// is set. Snapshots ImGui state at the start of each frame and
  /// flushes to disk in the destructor. See
  /// `donner/editor/repro/ReproRecorder.h`.
  std::unique_ptr<repro::ReproRecorder> reproRecorder_;
#endif
};

}  // namespace donner::editor
