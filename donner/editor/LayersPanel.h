#pragma once
/// @file
///
/// `LayersPanel` is the user-facing Layers panel UI. It renders the flat
/// `LayerTreeModel` row list as an ImGui tree with disclosure chevrons, per-row
/// preview thumbnails, and selection that stays synchronized with the canvas and
/// source panes.
///
/// Selection requests flow out through the live `EditorApp` (`setSelection`,
/// `toggleInSelection`), mirroring `SidebarPresenter`'s discipline: when the
/// render worker owns the document, clicks are dropped rather than racing the
/// worker.
///
/// A footer below the rows holds New Layer and Delete buttons. The row context
/// menu adds Delete, Duplicate, Group and Ungroup for the selection. Delete and
/// Backspace delete the selection while the panel has keyboard focus. Each of
/// these edits is one undo step.
///
/// The panel deliberately exposes non-ImGui testing seams (`rows`,
/// `handleRowClick`, `requestDeleteSelection`, `handleAddLayer`,
/// `hasThumbnailOrSwatch`, `rowFallbackSwatch`, `rowThumbnail`) so the
/// selection and editing logic and preview guarantees can be exercised without
/// an ImGui frame.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Vector2.h"
#include "donner/css/Color.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/ElementDependents.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/LayerTreeModel.h"
#include "donner/svg/renderer/RendererInterface.h"

namespace donner::svg {
class Renderer;
}

namespace donner::editor {

/// Current "this element is locked, you can't select it" flash fed into the
/// Layers panel so the rejected element's row flashes red in sync with the
/// canvas outline flash. Mirrors `OverlayRenderer.h`'s `LockedRejectionFlashInput`
/// but is kept local so `LayersPanel` stays decoupled from `SelectTool` /
/// `OverlayRenderer`; `EditorShell` maps the tool's flash into this struct.
struct LayersLockedRejectionFlash {
  /// The element whose selection was rejected because it (or an ancestor group) is locked.
  svg::SVGElement element;
  /// Fade intensity in (0, 1]; scales the red row-highlight alpha at draw time.
  float intensity = 0.0f;
};

/// Every affordance icon (row visible/hidden and locked/unlocked, footer New
/// Layer and Delete) the panel can draw, for the shell's startup prewarm batch. The visible and
/// unlocked masks are on screen from the first frame; the toggled states cost nothing extra to
/// rasterize in the same batch and keep the first toggle from stalling on a
/// readback.
[[nodiscard]] std::vector<EmbeddedSvgIconRequest> LayersPanelIconPrewarmRequests();

/// ImGui Layers panel backed by a `LayerTreeModel` snapshot.
class LayersPanel {
public:
  /// Controls whether a snapshot refresh rasterizes thumbnails or only refreshes swatches.
  enum class ThumbnailRefreshMode {
    Render,
    RenderIncremental,
    SwatchesOnly,
  };

  LayersPanel() = default;

  /// Maps a per-row rendered thumbnail bitmap to an ImGui texture handle for
  /// display. The editor shell supplies an implementation backed by
  /// `GlTextureCache` (the same Donner-bitmap -> GL/WGPU texture path the render
  /// pane uses); when null (e.g. in headless unit tests) the panel falls back to
  /// the deterministic swatch. Donner renders the thumbnail pixels; ImGui only
  /// blits the resulting texture - see CLAUDE.md "No Rendering Vector Graphics
  /// With ImGui".
  ///
  /// @param stableId Stable id of the row whose thumbnail is being uploaded.
  /// @param bitmap The Donner-rendered RGBA thumbnail bitmap.
  /// @return An ImGui texture handle plus the valid payload UV range, or an
  ///   empty texture if upload failed.
  struct ThumbnailTexture {
    ImTextureID texture = 0;                      ///< ImGui texture handle.
    Vector2d uvBottomRight = Vector2d(1.0, 1.0);  ///< Bottom-right valid payload UV.
  };

  /// Callback that uploads a rendered CPU thumbnail for UI display.
  using ThumbnailTextureProvider =
      std::function<ThumbnailTexture(std::uint64_t stableId, const svg::RendererBitmap& bitmap)>;

  /// Callback that registers a GPU thumbnail snapshot for UI display.
  using ThumbnailTextureSnapshotProvider = std::function<ThumbnailTexture(
      std::uint64_t stableId,
      const std::shared_ptr<const svg::RendererTextureSnapshot>& textureSnapshot)>;

  /// Maps a static layer-affordance icon bitmap to an ImGui texture handle for
  /// display. The icon bitmaps are rendered from embedded Bootstrap SVG resources
  /// through Donner; ImGui only receives the final raster texture for the image
  /// button.
  ///
  /// @param stableId Stable id of the static icon resource being uploaded.
  /// @param bitmap The Donner-rendered RGBA icon bitmap.
  /// @return An ImGui texture handle plus the valid payload UV range, or an
  ///   empty texture if upload failed.
  struct IconTexture {
    ImTextureID texture = 0;                      ///< ImGui texture handle.
    Vector2d uvBottomRight = Vector2d(1.0, 1.0);  ///< Bottom-right valid payload UV.
  };

  /// Callback that uploads a static layer icon for UI display.
  using IconTextureProvider =
      std::function<IconTexture(std::uint64_t stableId, const svg::RendererBitmap& bitmap)>;

  /// Diagnostics for the most recent thumbnail refresh.
  struct ThumbnailRefreshStats {
    /// Document frame version observed during the refresh.
    std::uint64_t documentFrameVersion = 0;
    /// Visible row count after refreshing the model.
    std::size_t rowCount = 0;
    /// Number of row thumbnails rasterized through Donner during this refresh.
    std::size_t renderedCount = 0;
    /// Number of cached row thumbnails reused during this refresh.
    std::size_t reusedCount = 0;
    /// Number of stale row thumbnails deferred to a later refresh.
    std::size_t deferredCount = 0;
    /// Number of rows skipped because the canvas render tree had pending invalidation.
    std::size_t skippedForCanvasInvalidationCount = 0;
    /// Number of full model/swatch snapshots rebuilt during this refresh.
    /// Incremental thumbnail follow-up frames keep this at zero.
    std::size_t snapshotRebuildCount = 0;
    /// Wall time spent in thumbnail rasterization work.
    double renderMs = 0.0;
  };

  /// Modifier state for a row click. Mirrors the ImGui click path so tests can
  /// drive selection without a live ImGui frame.
  struct ClickModifiers {
    bool shift = false;  ///< Shift extends selection in visible row order.
    bool ctrl = false;   ///< Ctrl/Cmd toggles the clicked row in the selection.
  };

  /// Rebuild the row snapshot, per-row preview swatches, and per-row rendered
  /// thumbnails from live editor state. Safe to call only when the async
  /// renderer is idle (delegates to `LayerTreeModel::refresh` and renders each
  /// row's element subtree through `svg::Renderer::renderElement`, which takes
  /// document write access).
  ///
  /// @param app Live editor app to snapshot.
  /// @param renderer Optional renderer to use for thumbnail rasterization.
  /// @param mode Whether to render thumbnails or refresh only the row swatches.
  /// @param canvasPresentationCurrent True only when the canvas has already
  ///   presented this exact document version. In that state thumbnail rendering
  ///   may preserve and work through live render invalidation that belongs to
  ///   the already-consumed async snapshot.
  void refreshSnapshot(const EditorApp& app, svg::Renderer* renderer = nullptr,
                       ThumbnailRefreshMode mode = ThumbnailRefreshMode::Render,
                       bool canvasPresentationCurrent = false);

  /// Render the panel into the current ImGui window. Must be called inside an
  /// `ImGui::Begin(...) / End()` pair. When @p liveApp is null (the worker owns
  /// the document) mutating clicks are dropped.
  ///
  /// @param liveApp Live editor app for selection/mutation, or null.
  /// @param textureProvider Uploads a row's rendered thumbnail bitmap to an
  ///   ImGui texture for display, or null to fall back to the swatch.
  /// @param iconTextureProvider Uploads the static Donner-rendered layer icon
  ///   bitmaps to ImGui textures for display, or null to keep a blank hit area
  ///   in headless tests.
  /// @param minimumInteractionHeight Minimum row and icon-button target height.
  ///   Compact touch sheets pass 44 logical pixels; desktop keeps the dense
  ///   default by passing zero.
  /// @param textureSnapshotProvider Optional registration callback for GPU thumbnail snapshots.
  void render(EditorApp* liveApp, const ThumbnailTextureProvider& textureProvider = {},
              const IconTextureProvider& iconTextureProvider = {},
              float minimumInteractionHeight = 0.0f,
              const ThumbnailTextureSnapshotProvider& textureSnapshotProvider = {});

  /// Set the current locked-rejection flash (or clear it with `std::nullopt`).
  /// When set with a positive intensity and the flashed element matches a
  /// visible row, `render` paints that row's background red with alpha scaled by
  /// `intensity`, in sync with the canvas outline flash. `EditorShell` calls this
  /// each frame with `SelectTool::lockedRejectionFlash()` mapped into the input
  /// struct, before `render`.
  void setLockedRejectionFlash(std::optional<LayersLockedRejectionFlash> flash);

  /// The visible row index that the active locked-rejection flash maps to (an
  /// exact element match against a visible row), or `std::nullopt` when no flash
  /// is active, its intensity is non-positive, or its element is not a visible
  /// row. The non-ImGui seam the row-flash test asserts on.
  [[nodiscard]] std::optional<std::size_t> flashedRowIndex() const;

  /// The fade intensity of the active locked-rejection flash, or 0 when none is
  /// set. Testing/diagnostics accessor paired with `flashedRowIndex`.
  [[nodiscard]] float lockedRejectionFlashIntensity() const {
    return lockedRejectionFlash_.has_value() ? lockedRejectionFlash_->intensity : 0.0f;
  }

  /// The current flat row list (testing/diagnostics accessor).
  [[nodiscard]] const std::vector<LayerTreeRow>& rows() const { return model_.rows(); }

  /// Diagnostics for the most recent thumbnail refresh.
  [[nodiscard]] const ThumbnailRefreshStats& thumbnailRefreshStats() const {
    return thumbnailRefreshStats_;
  }

  /// Number of snapshot refresh passes across this panel's lifetime.
  [[nodiscard]] std::size_t thumbnailRefreshCount() const { return thumbnailRefreshCount_; }

  /// Number of actual thumbnail render calls across this panel's lifetime.
  [[nodiscard]] std::size_t thumbnailRenderAttemptCount() const {
    return thumbnailRenderAttemptCount_;
  }

  /// Whether at least one visible row lacks a thumbnail for the current snapshot version.
  [[nodiscard]] bool hasThumbnailRenderDemand() const;

  /// Number of visible-row cache entries inspected while preparing thumbnail queues.
  [[nodiscard]] std::size_t thumbnailCacheInspectionCountForTesting() const {
    return thumbnailCacheInspectionCountForTesting_;
  }

  /// Number of currently-visible rows (rows in the flat list).
  [[nodiscard]] std::size_t visibleRowCount() const { return model_.rows().size(); }

  /// The muted message the panel shows in place of rows, or an empty string when the snapshot has
  /// rows to show.
  [[nodiscard]] std::string_view emptyStateMessage() const;

  /// Apply the selection logic for a click on the visible row at @p rowIndex.
  /// This is the exact logic the ImGui click path uses, factored out so it is
  /// unit-testable without an ImGui context.
  ///
  /// @param app Live editor app the selection request is applied to.
  /// @param rowIndex Index into `rows()`.
  /// @param mods Modifier-key state for the click.
  void handleRowClick(EditorApp& app, std::size_t rowIndex, ClickModifiers mods);

  /// Toggle the visibility of the row at @p rowIndex via the shared
  /// `EditorApp::setElementVisible` path (the same path the context-menu
  /// Hide/Show items use). Factored out so the eye-button affordance is
  /// unit-testable without an ImGui frame. No-op for an out-of-range index.
  ///
  /// The request inverts the row's `LayerTreeRow::isVisible` eye state and is
  /// carried out by writing the element's own `display` attribute, so it
  /// cannot reveal an element that computed `visibility` hides.
  ///
  /// @param app Live editor app the mutation is applied to.
  /// @param rowIndex Index into `rows()`.
  void handleEyeClick(EditorApp& app, std::size_t rowIndex);

  /// Toggle the lock state of the row at @p rowIndex via the shared
  /// `EditorApp::setElementLocked` path (the same path the context-menu
  /// Lock/Unlock items use). Factored out so the lock-button affordance is
  /// unit-testable without an ImGui frame. No-op for an out-of-range index.
  ///
  /// @param app Live editor app the mutation is applied to.
  /// @param rowIndex Index into `rows()`.
  void handleLockClick(EditorApp& app, std::size_t rowIndex);

  /// Rename the element at @p rowIndex to @p newId via the shared
  /// `EditorApp::renameSelectedElement` path - a DOM-level id change that also
  /// repoints `url(#...)` / `href` references and `<style>` selectors. The row's
  /// element is selected first (renaming the thing you double-clicked), then the
  /// engine runs. Factored out so the inline-edit affordance is unit-testable
  /// without an ImGui frame.
  ///
  /// @param app Live editor app the mutation is applied to.
  /// @param rowIndex Index into `rows()`.
  /// @param newId The requested new element id.
  /// @return True if the rename was applied; false on out-of-range index or when
  ///   the engine rejects it (locked, empty, unchanged, or duplicate id).
  bool handleRowRename(EditorApp& app, std::size_t rowIndex, std::string_view newId);

  /// Move the element at @p fromIndex so it sits at the @p toIndex row's
  /// position, among the same parent's children, via the shared
  /// `EditorApp::reorderElementBeforeSibling` DOM move. Cross-parent drops and
  /// locked elements are rejected. Factored out so drag-to-reorder is
  /// unit-testable without an ImGui frame.
  ///
  /// @param app Live editor app the mutation is applied to.
  /// @param fromIndex Index of the dragged row.
  /// @param toIndex Index of the drop-target row.
  /// @return True if a move was applied; false on out-of-range/no-op/rejected.
  bool handleRowReorder(EditorApp& app, std::size_t fromIndex, std::size_t toIndex);

  /// Reorder the element at @p rowIndex in paint order (z-order) via the shared
  /// `EditorApp::reorderSelectedElement` engine - the same path as the canvas
  /// Arrange menu and the Cmd+[ / Cmd+] shortcuts. The row's element is selected
  /// first, then the move runs. Factored out so the Layers context-menu Arrange
  /// items are unit-testable without an ImGui frame.
  ///
  /// @param app Live editor app the mutation is applied to.
  /// @param rowIndex Index into `rows()`.
  /// @param direction Which way to move the element in paint order.
  /// @return True if the element moved; false on out-of-range index or when the
  ///   engine rejects it (root element, locked, or already at the extreme).
  bool handleRowZOrder(EditorApp& app, std::size_t rowIndex, EditorApp::ZOrder direction);

  /// Whether an action applies, with the reason shown when it does not.
  using ActionAvailability = GroupOperationAvailability;

  /// Whether New Layer applies to @p app: it needs a document with an editable source. Drives the
  /// footer button's enabled state and its tooltip.
  [[nodiscard]] static ActionAvailability addLayerAvailability(const EditorApp& app);

  /// Result of \ref requestDeleteSelection.
  enum class DeleteRequestResult : std::uint8_t {
    Deleted,            ///< The selection was queued for deletion as one undo step.
    NeedsConfirmation,  ///< Other elements reference the selection; see \ref pendingDeletePrompt.
    RefusedLocked,      ///< A selected element is locked; nothing changed and its row flashes.
    /// The selection is empty or holds only the document root, or ending a live tool session
    /// changed the selection (see \ref finishDeferredDelete).
    NothingToDelete,
    /// A live tool session must end first; \ref finishDeferredDelete ends it and then deletes.
    DeferredUntilToolSessionEnds,
  };

  /// Confirmation shown before deleting elements that other elements reference.
  struct DeletePrompt {
    /// How many elements outside the selection reference it, and whether the count finished.
    ElementDependents dependents;
    /// Text the confirmation dialog shows, naming the count or saying it could not be finished.
    std::string message;
  };

  /// Which selection actions the footer and row context menu offer right now.
  struct SelectionActions {
    /// Delete is offered: the selection holds an element other than the document root.
    bool canDelete = false;
    /// Whether Duplicate applies: the selection is non-empty, does not hold the document root,
    /// and holds only element types that can be copied on their own. Carries the reason when not.
    ActionAvailability duplicate;
    /// Whether Group applies, with the reason when it does not.
    GroupOperationAvailability group;
    /// Whether Ungroup applies, with the reason when it does not.
    GroupOperationAvailability ungroup;
  };

  /// ImGui id of the scrolling child window that holds the rows. Row draw commands go to that
  /// child's draw list, so tests that inspect row drawing re-enter it by this id.
  static constexpr const char* kRowsChildId = "##layers_rows";

  /// Screen-space layout of the footer buttons from the most recent \ref render.
  struct FooterLayout {
    Box2d addLayerButton;          ///< Bounds of the New Layer button.
    Box2d deleteButton;            ///< Bounds of the Delete button.
    bool addLayerEnabled = false;  ///< Whether New Layer was enabled.
    bool deleteEnabled = false;    ///< Whether Delete was enabled.
  };

  /// The actions available for @p app's current selection. The footer buttons and context menu
  /// items are enabled from this.
  [[nodiscard]] static SelectionActions selectionActions(const EditorApp& app);

  /**
   * Delete the selection through `EditorApp::deleteSelectionWithUndo`, the same path as the canvas
   * Delete key, so one undo restores the elements and the selection.
   *
   * Nothing is deleted when any selected element is locked (directly or through an ancestor): the
   * request is refused and the first locked element is reported through
   * \ref consumeLockedRejectionRequest so the shell can flash it. When elements outside the
   * selection reference it (see `EditorApp::deletionDependents`), the delete waits for
   * \ref confirmPendingDelete or \ref cancelPendingDelete and the panel shows a confirmation.
   *
   * When a live tool session holds the keyboard (see \ref setToolSessionHooks), the delete is
   * deferred after the locked and empty-selection checks pass: \ref finishDeferredDelete, run
   * after the panel renders, ends the session and then deletes. A refused delete never ends the
   * session.
   *
   * @param app Live editor app.
   */
  DeleteRequestResult requestDeleteSelection(EditorApp& app);

  /**
   * Finish a delete that \ref requestDeleteSelection deferred for a live tool session: end the
   * session through its own commit or finish path, then delete the selection, unless ending the
   * session changed it (a pen draft too short to keep is discarded). Ending a session that changed
   * the document is its own undo step, before the delete's. Call it after the panel renders, not
   * from inside its row loop.
   *
   * @param app Live editor app.
   * @return The delete's result, or \c std::nullopt when no delete was deferred.
   */
  std::optional<DeleteRequestResult> finishDeferredDelete(EditorApp& app);

  /// Delete the selection held by the pending confirmation. Returns false, and only clears the
  /// prompt, when there is no prompt or the selection changed since it was raised.
  bool confirmPendingDelete(EditorApp& app);

  /// Dismiss the pending delete confirmation without deleting anything.
  void cancelPendingDelete();

  /// Set the work limits for the dependent count a delete runs before deleting. Defaults to
  /// \ref DependentScanLimits' defaults.
  void setDependentScanLimits(const DependentScanLimits& limits) { dependentScanLimits_ = limits; }

  /// Whether the most recent \ref render drew the delete confirmation dialog.
  [[nodiscard]] bool deletePromptShown() const { return deletePromptShown_; }

  /// The pending delete confirmation, or `std::nullopt` when none is waiting.
  [[nodiscard]] const std::optional<DeletePrompt>& pendingDeletePrompt() const {
    return pendingDeletePrompt_;
  }

  /// Add an empty layer through `EditorApp::addLayer`. The new layer is selected once the edit
  /// applies, and its inline rename starts as soon as its row appears in a refreshed snapshot.
  /// Returns false when the layer could not be added; a refusal with a reason (an incomplete
  /// reference scan) is shown as \ref refusalNotice.
  bool handleAddLayer(EditorApp& app);

  /// Duplicate the selection through `EditorApp::duplicateSelection`. Refuses, like
  /// \ref requestDeleteSelection, when a selected element is locked; a refusal with a reason is
  /// shown as \ref refusalNotice.
  bool handleDuplicateSelection(EditorApp& app);

  /// Why the last New Layer or Duplicate was refused, shown in the footer; empty when the last one
  /// applied or no reason was given. Cleared by the next New Layer, Duplicate or delete request,
  /// and by \ref refreshSnapshot once the document (a new document, an edit, an undo) or the
  /// selection has changed; playback and preview mouse events do not clear it.
  [[nodiscard]] const std::string& refusalNotice() const { return refusalNotice_; }

  /// Group (or, with @p ungroup, ungroup) the selection through the editor's group commands when
  /// their availability check allows it.
  bool handleGroupSelection(EditorApp& app, bool ungroup);

  /// Open the row context menu for the row identified by @p stableId on the next \ref render.
  /// Right-clicking a row calls this after selecting the row if it was not already selected.
  void openRowContextMenu(std::uint64_t stableId);

  /// The row whose context menu was drawn in the most recent \ref render, or `std::nullopt`.
  [[nodiscard]] std::optional<std::uint64_t> contextMenuStableId() const {
    return contextMenuStableId_;
  }

  /// Footer button layout from the most recent \ref render, or `std::nullopt` before the first.
  [[nodiscard]] const std::optional<FooterLayout>& footerLayout() const { return footerLayout_; }

  /// Whether ImGui's focused window is the panel's window or one of its children or popups, as of
  /// now rather than the last render, so a click that moves focus counts in the same frame. A panel
  /// not drawn in this ImGui frame or the one before (for example behind another compact sheet)
  /// never reports focus. The shell skips its own Delete shortcut while this is true, because the
  /// panel handles the key itself.
  [[nodiscard]] bool hasKeyboardFocus() const;

  /// Tell the panel whether a live tool session (a text edit or a pen draft) owns the keyboard
  /// this frame. While one does, the panel's Delete, Backspace and row navigation keys stand down,
  /// so each key press has one owner.
  void setToolSessionOwnsKeyboard(bool owns) { toolSessionOwnsKeyboard_ = owns; }

  /// Hooks into the live tool session (a text edit or a pen draft) of whoever owns the tools.
  struct ToolSessionHooks {
    /// Whether a session is live now.
    std::function<bool()> isLive;
    /// End the live session through its own commit or finish path.
    std::function<void()> end;
  };

  /// Set the hooks a delete uses so it never removes an element a live session still holds: while
  /// \ref ToolSessionHooks::isLive is true, \ref requestDeleteSelection defers and
  /// \ref finishDeferredDelete ends the session before deleting.
  void setToolSessionHooks(ToolSessionHooks hooks) { toolSessionHooks_ = std::move(hooks); }

  /// The locked element a refused panel edit wants flashed, if any. Consumes the request. The
  /// shell forwards it to the canvas rejection flash, which also flashes the row.
  [[nodiscard]] std::optional<svg::SVGElement> consumeLockedRejectionRequest();

  /// Call @p flash with the locked element a refused panel edit wants flashed, if any, consuming
  /// the request. The shell passes the canvas rejection flash.
  void forwardLockedRejectionRequest(const std::function<void(const svg::SVGElement&)>& flash);

  /// Begin an inline rename of the row identified by @p stableId (the render
  /// loop draws an edit field in place of the row label). No-op if the row is
  /// not present. Exposed so the context-menu "Rename" item and tests can start
  /// an edit; the double-click path calls it internally.
  void beginRename(std::uint64_t stableId);

  /// The stable id of the row currently being inline-renamed, or `std::nullopt`.
  [[nodiscard]] std::optional<std::uint64_t> renamingStableId() const { return renamingStableId_; }

  /// Whether the row identified by @p stableId has a non-null thumbnail handle
  /// or a deterministic fallback swatch. Always true for every visible row.
  [[nodiscard]] bool hasThumbnailOrSwatch(std::uint64_t stableId) const;

  /// The fallback preview swatch color for the row identified by @p stableId,
  /// or `std::nullopt` if the row is not present.
  [[nodiscard]] std::optional<css::RGBA> rowFallbackSwatch(std::uint64_t stableId) const;

  /// The Donner-rendered preview thumbnail for the row identified by @p stableId, or `nullptr`
  /// when the row has no real raster preview (it then uses the fallback swatch). The image is
  /// GPU-resident on backends that render into a sampleable texture and CPU pixels otherwise; see
  /// \ref svg::RendererImage. This is the non-ImGui data seam: tests assert on the rendered pixels
  /// here without needing a GL context or an ImGui frame.
  ///
  /// @param stableId Stable id of the row.
  [[nodiscard]] const svg::RendererImage* rowThumbnail(std::uint64_t stableId) const;

  /// Whether the most recent `render` / `handleRowClick` changed the editor
  /// selection. Consumes the flag. Used by `EditorShell` to fire the existing
  /// canvas/source selection-sync plumbing when a Layers row drives selection.
  [[nodiscard]] bool consumeSelectionChanged();

  /// Whether the most recent `render` queued a DOM mutation (show/hide, lock,
  /// rename, reorder, z-order) that is not reflected by a selection change.
  /// Consumes the flag. `EditorShell` flushes the queued mutation and
  /// re-renders when this is set; without it a show/hide toggle would leave the
  /// canvas showing the pre-mutation frame (the "hidden layer ghost" report).
  [[nodiscard]] bool consumeQueuedMutation();

  /// Record which visible row (if any) is under the mouse cursor. Called from
  /// `render` with the hovered row index, and directly by tests. Drives the
  /// canvas hover-highlight chrome the same way the source pane does. Passing
  /// `std::nullopt` (or an out-of-range index) clears the hover.
  void noteRowHovered(std::optional<std::size_t> rowIndex);

  /// The element under the mouse cursor as of the most recent `render` /
  /// `noteRowHovered`, or `std::nullopt` when no row is hovered.
  [[nodiscard]] std::optional<svg::SVGElement> hoveredElement() const { return hoveredElement_; }

  /// Access the underlying model (testing/diagnostics).
  [[nodiscard]] const LayerTreeModel& model() const { return model_; }

private:
  struct PendingThumbnail {
    std::uint64_t stableId = 0;
    svg::SVGElement element;
  };

  struct CachedThumbnail {
    svg::RendererImage image;
    std::uint64_t documentFrameVersion = 0;
    Vector2i maxSizePx = Vector2i::Zero();
  };

  /// Refuse an edit when any element of @p app's selection is locked, recording the flash request.
  /// Returns true when the edit was refused.
  bool refuseIfSelectionLocked(const EditorApp& app);

  /// Delete @p app's selection, which passed the empty and locked checks: ask first when other
  /// elements reference it, otherwise queue the delete.
  DeleteRequestResult deleteCheckedSelection(EditorApp& app);

  /// Handle Delete, Backspace and row navigation keys while the panel has keyboard focus and no
  /// tool session owns the keyboard, and record the window the panel renders into.
  void handlePanelKeys(EditorApp* liveApp);

  /// Handle the arrow keys and Enter for the active row.
  void handleRowNavigationKeys(EditorApp& app);

  /// Expand (or collapse) the row at @p rowIndex. Collapsing a row that is a leaf or already
  /// collapsed moves the active row to its parent's row instead.
  void setRowExpandedOrMoveToParent(std::size_t rowIndex, bool expand);

  /// Start the inline rename requested by \ref handleAddLayer once its row exists.
  void startPendingRename(std::uint64_t documentFrameVersion);

  /// Draw the footer with the New Layer and Delete buttons and record \ref footerLayout_.
  void renderFooter(EditorApp* liveApp, const IconTextureProvider& iconTextureProvider,
                    float minimumInteractionHeight);

  /// Draw the delete confirmation dialog while a prompt is pending.
  void renderDeletePrompt(EditorApp* liveApp);
  /// The selected elements' layer-tree stable ids, sorted.
  static std::vector<std::uint64_t> SortedSelectionStableIds(const EditorApp& app);

  /// Set \ref refusalNotice to @p refusal, recording the current document and selection state
  /// with a non-empty notice so only a later change clears it.
  void setRefusalNotice(const EditorApp& app, std::string refusal);

  /// Clear \ref refusalNotice when the document generation, the source version or the selection
  /// (@p selectionStableIds) has changed since the last snapshot refresh.
  void discardStaleRefusalNotice(const EditorApp& app,
                                 const std::vector<std::uint64_t>& selectionStableIds);

  /// Draw \ref refusalNotice beside the footer buttons, with the full text as its tooltip.
  void renderRefusalNotice();

  /// Draw the row context menu body for the row at @p rowIndex.
  void renderRowContextMenu(EditorApp* liveApp, std::size_t rowIndex);

  /// Row context menu sections: Select and Select Group; Hide/Show, Lock/Unlock, Rename and
  /// Arrange; the Arrange submenu; and the selection edits (Duplicate, Group, Ungroup, Delete).
  void renderRowSelectItems(EditorApp* liveApp, std::size_t rowIndex);
  void renderRowStateItems(EditorApp* liveApp, std::size_t rowIndex);
  void renderArrangeItems(EditorApp* liveApp, std::size_t rowIndex);
  void renderSelectionEditItems(EditorApp* liveApp);

  /// Find the model index of the row with @p stableId, or std::nullopt.
  [[nodiscard]] std::optional<std::size_t> rowIndexForStableId(std::uint64_t stableId) const;

  LayerTreeModel model_;
  /// Per-row fallback swatch colors keyed by stable id. Rebuilt on every
  /// refresh so it tracks the current document and styles.
  std::unordered_map<std::uint64_t, css::RGBA> swatchByStableId_;
  /// Per-row Donner-rendered preview thumbnails keyed by stable id. Each entry
  /// is the element's subtree rasterized through `svg::Renderer::renderElement`
  /// into the preview cell size - a real render of the user's artwork, not an
  /// ImGui-synthesized silhouette. Rows whose subtree has no boundable geometry
  /// (empty groups, text, image, use) have no entry and fall back to the swatch.
  std::unordered_map<std::uint64_t, CachedThumbnail> thumbnailByStableId_;
  /// Diagnostics for the most recent thumbnail refresh.
  ThumbnailRefreshStats thumbnailRefreshStats_;
  std::size_t thumbnailRefreshCount_ = 0;
  std::size_t thumbnailRenderAttemptCount_ = 0;
  /// Snapshot identity used to avoid repeating the O(N) model/style walk while
  /// an incremental thumbnail batch drains one row per host frame.
  bool snapshotPrepared_ = false;
  /// Whether the app had a document at the last snapshot refresh, which tells an empty document's
  /// Layers panel apart from no document at all.
  bool snapshotHasDocument_ = false;
  bool modelRefreshRequested_ = true;
  std::uint64_t snapshotDocumentGeneration_ = 0;
  std::uint64_t snapshotDocumentFrameVersion_ = 0;
  std::vector<std::uint64_t> snapshotSelectionStableIds_;
  /// Stable, per-snapshot thumbnail work queue. Building it once turns an N-row
  /// incremental refresh from N full scans into one scan plus N O(1) tasks.
  bool thumbnailQueuePrepared_ = false;
  std::vector<PendingThumbnail> pendingThumbnails_;
  std::size_t pendingThumbnailCursor_ = 0;
  std::size_t thumbnailQueueBaseReusedCount_ = 0;
  std::size_t thumbnailCacheInspectionCountForTesting_ = 0;
  /// Visible-row index of the most recent plain/ctrl click; the anchor for
  /// shift-range selection.
  std::optional<std::size_t> anchorRowIndex_;
  /// Active keyboard-navigation row index within the visible list.
  std::optional<std::size_t> activeRowIndex_;
  /// Set when render/handleRowClick changed selection; cleared by
  /// `consumeSelectionChanged`.
  bool selectionChanged_ = false;
  /// Set when a handler queued a DOM mutation (show/hide, lock, rename, reorder,
  /// z-order); cleared by `consumeQueuedMutation`.
  bool mutationQueued_ = false;
  /// Element under the mouse cursor as of the most recent render, or nullopt.
  std::optional<svg::SVGElement> hoveredElement_;
  /// Active locked-rejection flash (the rejected element + fade intensity), or
  /// nullopt when no locked click is being rejected. `render` paints a red
  /// background behind the matching row with alpha scaled by `intensity`.
  std::optional<LayersLockedRejectionFlash> lockedRejectionFlash_;
  /// Stable id of the row currently being inline-renamed, or nullopt when no
  /// edit is in progress. The render loop draws an `InputText` for this row.
  std::optional<std::uint64_t> renamingStableId_;
  /// Edit buffer backing the inline rename `InputText`. Seeded from the row's
  /// current display name when the edit begins.
  std::string renameBuffer_;
  /// One-shot: request keyboard focus on the rename `InputText` the next frame
  /// it is drawn (set when an edit begins, cleared once focus is taken).
  bool renameFocusPending_ = false;
  /// Layer added by \ref handleAddLayer whose inline rename starts once its row appears.
  std::optional<svg::SVGElement> pendingRenameElement_;
  /// Document frame version when \ref pendingRenameElement_ was set. A rebuilt snapshot at a newer
  /// version that still lacks the row abandons the rename.
  std::uint64_t pendingRenameFrameVersion_ = 0;
  /// Pending delete confirmation and the selection it applies to.
  std::optional<DeletePrompt> pendingDeletePrompt_;
  std::vector<svg::SVGElement> pendingDeleteSelection_;
  /// Whether the confirmation popup has been opened for the current prompt.
  bool deletePromptPopupOpened_ = false;
  /// Whether the most recent render drew the confirmation popup.
  bool deletePromptShown_ = false;
  /// Work limits for the dependent count run by a delete request.
  DependentScanLimits dependentScanLimits_;
  /// Locked element a refused edit wants flashed; consumed by the shell.
  std::optional<svg::SVGElement> lockedRejectionRequest_;
  /// Row whose context menu opens on the next render.
  std::optional<std::uint64_t> contextMenuOpenRequest_;
  /// Row whose context menu was drawn in the most recent render.
  std::optional<std::uint64_t> contextMenuStableId_;
  /// Footer button layout from the most recent render.
  std::optional<FooterLayout> footerLayout_;
  /// ImGui id of the window the panel last rendered into, and that render's ImGui frame.
  ImGuiID hostWindowId_ = 0;
  int keyboardFocusFrame_ = -1;
  /// Whether a live tool session owns the keyboard this frame. See \ref setToolSessionOwnsKeyboard.
  bool toolSessionOwnsKeyboard_ = false;
  /// Live tool session hooks for deletes. See \ref setToolSessionHooks.
  ToolSessionHooks toolSessionHooks_;
  /// See \ref refusalNotice.
  std::string refusalNotice_;
  /// The document and selection state at the last snapshot refresh; a change clears
  /// \ref refusalNotice.
  struct RefusalContext {
    std::uint64_t documentGeneration = 0;
    std::uint64_t sourceVersion = 0;
    std::vector<std::uint64_t> selectionStableIds;
    bool operator==(const RefusalContext&) const = default;
  };
  /// See \ref RefusalContext.
  RefusalContext refusalContext_;
  /// The document and selection state of @p app, with @p selectionStableIds from
  /// \ref SortedSelectionStableIds.
  static RefusalContext CurrentRefusalContext(const EditorApp& app,
                                              std::vector<std::uint64_t> selectionStableIds);
  /// Selection of a delete deferred until the live tool session ends.
  std::optional<std::vector<svg::SVGElement>> deferredDeleteSelection_;
};

}  // namespace donner::editor
