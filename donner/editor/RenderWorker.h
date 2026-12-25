#pragma once
/// @file
///
/// `RenderWorker` owns a `svg::Renderer` and runs compositor rendering plus
/// any final presentation snapshot handoff on a dedicated worker thread so
/// heavy renders don't block the UI thread.
///
/// ## Threading model
///
/// The worker thread owns the Renderer for its entire lifetime. Backends
/// with thread-affined GPU objects depend on device, pipeline, texture, and
/// readback use staying on that thread.
///
/// The worker additionally takes exclusive ownership of the
/// `SVGDocument` during an active render. The UI thread must not
/// mutate the document while a render is in flight.
///
/// UI thread flow per frame:
/// 1. `pollResult()` - if a render just finished, pick up the bitmap.
/// 2. If NOT busy: process mutations via `flushFrame()`.
/// 3. If NOT busy AND a new render is needed: `requestRender()`.
/// 4. If busy: skip flushFrame, leave pending mutations in the queue.
///    They apply on the next idle frame. Input (drags, typing) still
///    gets processed and queued - just not dispatched to the ECS.
/// 5. The editor overlay is the exception: it may take guarded document access for immediate
///    presentation chrome. That access serializes behind the worker's render access instead of
///    racing it, and must not be taken while holding `RenderWorker`'s mutex.
///
/// The safety invariant: between `requestRender()` and a non-`nullopt`
/// return from `pollResult()`, the UI thread must not mutate the
/// `SVGDocument`. Registry-reading UI paths should normally gate on
/// `!isBusy()` unless they are using guarded access for immediate overlay presentation. The UI
/// thread must not call any method on the worker `Renderer` at any time - it lives on the worker.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Mutex.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"

#if DONNER_THREADING_ENABLED
#include <thread>
#endif
#include "donner/editor/CapturedPresentation.h"
#include "donner/editor/CompositedRenderingMode.h"
#include "donner/editor/OverlayRenderer.h"
#include "donner/editor/ViewportState.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/compositor/ScopedCompositorHint.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererInterface.h"

namespace donner::svg {
class SVGDocument;
namespace compositor {
class CompositorController;
}
}  // namespace donner::svg

namespace donner::geode {
class GeodeDevice;
}

namespace donner::tasks {
class TaskScheduler;
}

namespace donner::editor {

/// Non-null renderer/document handoff for a render request.
struct RenderLease {
  /**
   * Construct a render lease.
   *
   * @param renderer Renderer backend that remains alive until the request completes.
   * @param document Document handle to render. The lease keeps its registry handle alive while the
   * worker owns the request.
   */
  RenderLease(svg::Renderer& renderer, svg::SVGDocument document)
      : renderer_(renderer), document_(std::move(document)) {}

  /// Renderer backend for this request.
  [[nodiscard]] svg::Renderer& renderer() const { return renderer_.get(); }
  /// SVG document for this request.
  [[nodiscard]] svg::SVGDocument& document() { return document_; }
  /// SVG document for this request.
  [[nodiscard]] const svg::SVGDocument& document() const { return document_; }

private:
  std::reference_wrapper<svg::Renderer> renderer_;
  svg::SVGDocument document_;
};

/// Per-request handoff data captured at render-request time so the
/// worker has everything it needs without touching live UI state.
struct RenderRequest {
  /// Drag state snapshotted with one worker render request.
  struct DragPreview {
    Entity entity = entt::null;  //!< Primary entity whose drag this request represents.

    /// Additional entities moving with
    /// \ref donner::editor::RenderRequest::DragPreview::entity "entity" under the same active drag
    /// transform.
    std::vector<Entity> extraEntities;
    /// Which interaction phase drove this preview. `Selection` means the
    /// editor is pre-warming a layer for the selected entity before any
    /// drag begins. `ActiveDrag` means the user is actively dragging - the
    /// DOM's transform attribute already reflects the cursor delta. The
    /// compositor stamps the correct `InteractionHint` on the entity based
    /// on this field so downstream introspection stays accurate.
    svg::compositor::InteractionHint interactionKind = svg::compositor::InteractionHint::ActiveDrag;
    /// Active drag translation represented by this request. Selection prewarms use zero.
    Vector2d translation = Vector2d::Zero();
    /// Pointer position represented by this request, in document coordinates.
    Vector2d pointerDocumentPoint = Vector2d::Zero();
    /// Button state represented by this request.
    bool mouseDown = false;
    /// Active affine transform represented by this request, relative to the
    /// drag-start cached document. Selection prewarms use identity.
    Transform2d documentFromCachedDocument = Transform2d();
    /// Monotonic id for the active drag gesture. Selection prewarms use zero.
    std::uint64_t dragGeneration = 0;
    /// Document/content lifetime in which this gesture was captured.
    PresentationIdentity contentIdentity;
    /// True when this request must re-rasterize the promoted drag layer instead of only publishing
    /// updated compose metadata. Used for scheduler-requested affine recaptures that keep scaled
    /// drag previews crisp.
    bool forceLayerRasterization = false;
  };

  /**
   * Construct a render request.
   *
   * @param renderer Renderer backend that remains alive until the request completes.
   * @param document Document handle to render. The request keeps its registry handle alive while
   * the worker owns the request.
   */
  RenderRequest(svg::Renderer& renderer, svg::SVGDocument document)
      : lease(renderer, std::move(document)) {}

  /// Non-null renderer/document lease for the worker handoff.
  RenderLease lease;
  /// Test barrier after paired scene capture and DOM release, before exporting renderer pixels.
  std::function<void()> afterDocumentCaptureForTesting;
  /// Internal timestamp captured by `requestRender()` for queue-latency diagnostics.
  std::chrono::steady_clock::time_point queuedAt;
  /// Document frame version snapshotted at request time so the UI can
  /// match the landed bitmap with other same-version assets.
  std::uint64_t version = 0;
  /// Pair immutable mouse hit geometry with this render for Preview interaction.
  bool capturePointerTargets = false;
  /// Generation counter from `AsyncSVGDocument::documentGeneration()`. Bumps
  /// only when the inner document is fully replaced, so the worker can reset
  /// entity-keyed compositor state without treating every frame mutation as a
  /// replacement.
  std::uint64_t documentGeneration = 0;
  /// Font adoption identity captured before the worker's dirty-region snapshot.
  std::uint64_t fontResourceRevision = 0;
  /// Non-transform content and renderer settings consumed by this render.
  std::uint64_t geometryRevision = 0;
  /// Presentation-refresh epoch of the renderer settings this render used.
  std::uint64_t presentationEpoch = 0;
  /// Immutable per-render identity assigned when the request is admitted.
  std::uint64_t captureId = 0;
  /// Selection whose geometry must accompany the raster, in selection order.
  std::vector<svg::SVGElement> selectedElements;
  /// Objects whose affine presentation has not yet been incorporated into a raster.
  std::vector<Entity> trackedPresentationObjects;
  /// Source and rejection annotations captured from the same guarded state as the pixels.
  std::vector<svg::SVGElement> sourceHoverElements;
  /// Locked-element rejection flash captured with the pixels, when one is showing.
  std::optional<LockedRejectionFlashInput> lockedFlash;
  /// Text-editing annotations captured with the pixels, when a text session is open.
  std::optional<CapturedPresentation::TextEditing> textEditing;
  /// Entity remap for structurally equivalent document replacement. When
  /// present, the worker remaps compositor state instead of fully resetting
  /// layer bitmaps and static segments.
  std::unordered_map<Entity, Entity> structuralRemap;
  /// Snapshot of the selection at request time (used for overlay chrome).
  /// The worker holds this optional by value, so if the UI thread clears
  /// the selection mid-render the worker still draws the pre-render chrome.
  std::optional<svg::SVGElement> selection;
  /// Currently-selected entity (if any) that the compositor should keep
  /// promoted across renders. The compositor demotes the previous entity and
  /// promotes this one when it changes. Allows pre-warming on selection so
  /// the subsequent drag frame has cached bg/fg/layer bitmaps ready. The
  /// compositor stays alive across drag → idle transitions for as long as
  /// this stays non-null and pointing at the same entity.
  Entity selectedEntity = entt::null;
  /// Optional in-progress drag preview rendered through the compositor fast path.
  std::optional<DragPreview> dragPreview;
  /// Raster viewport for this request. The UI thread computes it from the
  /// editor camera so the worker can render a bounded high-zoom output
  /// surface without reading live UI state.
  EditorRasterViewport rasterViewport;
  /// Live editor viewport \ref rasterViewport was derived from.
  ///
  /// Carried through the worker untouched so presentation can place the
  /// resulting pixels with the same screen transform they were rasterized
  /// against. Placing them through a later viewport would stretch a
  /// viewport-bounded raster past the document region it actually covers.
  ViewportState viewport;
  /// Request repairs a frame rejected for incompatible raster/pose coverage.
  bool presentationCoverageRepair = false;
  int presentationRepairReason = 0;  //!< Missing presentation proof carried by the request.

  /// True when this request should produce only a low-resolution full-document overview infill.
  ///
  /// The worker still keeps the selected entity promoted, but skips the composited split preview
  /// and publishes a full-canvas tile. The UI uploads it into the retained overview cache without
  /// replacing active viewport-bounded tiles.
  bool overviewInfillOnly = false;
  /// Capture a CPU-readable copy of the fully composed frame.
  ///
  /// Geode normally publishes GPU texture tiles without readback. Diagnostics, replay tools, and
  /// pixel-asserting tests set this flag when they explicitly need a bitmap. A composited render
  /// that produced no compositor tiles returns no bitmap either, since its frame is incomplete.
  bool captureCpuSnapshot = false;
  /// Nonzero identity for an explicit editor pixel capture; echoed in the result.
  std::uint64_t cpuSnapshotRequestId = 0;
};

/// Final full-canvas snapshot work needed after compositor rendering.
struct PresentationSnapshotPlan {
  /// Capture a CPU bitmap with `Renderer::takeSnapshot()`.
  bool captureCpuSnapshot = false;
  /// Capture a GPU texture snapshot with `Renderer::takeTextureSnapshot()`.
  bool captureTextureSnapshot = false;
};

/**
 * Choose final full-canvas snapshot work for a render result.
 *
 * @param hasCompositedPreview True when compositor tiles already provide the presented pixels.
 * @param fullCanvasPresentationAllowed True when a full-canvas snapshot may be presented in place
 *   of compositor tiles: composited rendering is off, the request is an overview infill, or the
 *   geometry debug pass is active.
 * @param requiresTextureSnapshotPresentation True when presentation must remain on GPU textures.
 * @param captureCpuSnapshot True when the caller explicitly requested a CPU-readable frame.
 * @return The final snapshot plan for this worker iteration.
 */
[[nodiscard]] PresentationSnapshotPlan ChoosePresentationSnapshotPlan(
    bool hasCompositedPreview, bool fullCanvasPresentationAllowed,
    bool requiresTextureSnapshotPresentation, bool captureCpuSnapshot);

/**
 * Whether the tiles of a complete tile set paint nothing on the current raster: there are none, or
 * each one stands for a layer without pixels on the canvas. Such a layer keeps its tile, with zero
 * dimensions. A tile that lost its payload keeps the dimensions of its raster, so it does not
 * count as painting nothing.
 *
 * @param tiles Snapshot of a compositor whose tile set is complete.
 */
[[nodiscard]] bool CompositorTilesPaintNothing(
    std::span<const svg::compositor::CompositorTile> tiles);

/** Combine the frame statistics of one worker iteration's compositor renders, so they cover the
 * same renders as \ref RenderResult::compositorFastPathDelta. Per-render costs and tile counts are
 * summed; the controller-lifetime totals and the pixel-identity outcome come from the last render.
 * @param earlierRender Statistics of the iteration's first render when it rendered twice.
 * @param lastRender Statistics of the iteration's last render.
 * @return The statistics of the whole iteration.
 */
[[nodiscard]] svg::compositor::CompositorController::RenderFrameStats
CombineIterationRenderFrameStats(
    const std::optional<svg::compositor::CompositorController::RenderFrameStats>& earlierRender,
    const svg::compositor::CompositorController::RenderFrameStats& lastRender);

/** Capture GPU presentation backing without a CPU fallback.
 * @param renderer Worker renderer that just finished the frame.
 * @param texture Receives the texture, or null on failure; presentation retains its prior frame.
 * @return True when capture failed.
 */
[[nodiscard]] bool CaptureFullCanvasTextureSnapshot(
    svg::RendererInterface& renderer, std::shared_ptr<const svg::RendererTextureSnapshot>& texture);

/** Check whether a tile can reach its receiver without changing its storage kind.
 * @param requiresTexturePresentation Whether rendered pixels must remain on the GPU.
 * @param bitmap CPU payload from a software renderer, or empty for a GPU or metadata-only tile.
 * @param texture GPU payload, or null for a software or metadata-only tile.
 * @param shouldCancel Cancellation predicate for the presentation handoff.
 * @return False for cancellation or a payload requiring GPU readback or CPU upload.
 */
[[nodiscard]] bool CanPresentTilePayload(
    bool requiresTexturePresentation, const svg::RendererBitmap& bitmap,
    const std::shared_ptr<const svg::RendererTextureSnapshot>& texture,
    const std::function<bool()>& shouldCancel);

/// Attribution of one worker-to-UI handoff, in milliseconds.
struct HandoffTimings {
  /// Total time from worker render completion until the UI thread accepted the result.
  double pollDelayMs = 0.0;
  /// Portion spent waiting for the UI thread's next frame once the result was pollable.
  ///
  /// A result becomes pollable at render completion on every platform, so this
  /// equals \ref pollDelayMs. It stays a separate field because it is the one
  /// with a meaning: "the UI thread had not run a frame yet". The browser used
  /// to insert a task-boundary hop between completion and pollability, and the
  /// split existed to tell that hop apart from this wait; The single-canvas replacement removed
  /// the hop along with the worker-surface presentation boundary.
  double wakeToPollMs = 0.0;
};

/**
 * Attribute the worker-to-UI handoff delay.
 *
 * A default-constructed \p workerCompletedAt means "not recorded" and yields all-zero timings.
 * Timestamps that go backwards are clamped to zero rather than reported as negative durations.
 *
 * @param workerCompletedAt When the worker finished the render and staged the result.
 * @param polledAt When the UI thread accepted the result.
 */
inline HandoffTimings ComputeHandoffTimings(std::chrono::steady_clock::time_point workerCompletedAt,
                                            std::chrono::steady_clock::time_point polledAt) {
  HandoffTimings timings;
  if (workerCompletedAt.time_since_epoch().count() == 0) {
    return timings;
  }
  timings.pollDelayMs = std::max(
      0.0, std::chrono::duration<double, std::milli>(polledAt - workerCompletedAt).count());
  timings.wakeToPollMs = timings.pollDelayMs;
  return timings;
}

/**
 * Outcome of the most recent interaction-layer promotion request in one worker iteration.
 *
 * The retained total and the total admission threshold are sampled at the start of each request,
 * before the compositor decides it. The compositor compares them only for a new promotion of an
 * entity that holds no interaction hint yet, after target validation, the cached refusal, context
 * classification, the hint refresh and the layer limit, and it adds one frame target of the most
 * recent frame's canvas size to the retained total before comparing. An entity that already holds a
 * hint is refreshed as `PromotedLayer` without that comparison. `MemoryLimit` also covers retained
 * CPU bitmaps reaching the heap bitmap threshold, the per-tile interaction raster limit, and a
 * cached refusal of a previously failed interaction root. So `MemoryLimit` with the retained total
 * more than one canvas-sized surface below the threshold has another of those causes, and
 * `PromotedLayer` with the retained total above the threshold is a refreshed hint.
 *
 * When one iteration makes several requests (a multi-selection, or a retry after the first
 * render), the last request wins: an earlier refusal can be followed by an admitted request.
 */
struct InteractionPromotionOutcome {
  /// True when this iteration asked the compositor to promote a selected or dragged entity.
  bool requested = false;
  /// Entity named by the most recent request, or `entt::null` when nothing was requested.
  Entity entity = entt::null;
  /// Compositor result of the most recent request, or `std::nullopt` when nothing was requested.
  std::optional<svg::compositor::CompositorController::PromoteResult::Code> result;
  /// Retained compositor total (bitmaps and textures) at the start of the most recent request.
  std::size_t retainedBitmapBytes = 0;
  /// The compositor's total admission threshold at the start of the most recent request.
  std::size_t memoryBudgetBytes = 0;
};

/**
 * Stable name of an outcome's result, as published in editor diagnostics: the result code's name,
 * or "None" when nothing was requested.
 *
 * @param outcome Outcome to name.
 * @return Pointer to a static NUL-terminated string literal, valid for the life of the program, so
 *   it may cross an asynchronous proxy to the browser main thread.
 */
[[nodiscard]] const char* InteractionPromotionResultName(
    const InteractionPromotionOutcome& outcome);

/// Print a promotion outcome for test diagnostics.
/// @param stream Output stream.
/// @param outcome Outcome to print.
std::ostream& operator<<(std::ostream& stream, const InteractionPromotionOutcome& outcome);

/// Presentation payload plus the document version it was rendered from.
struct RenderResult {
  /// Internal timing split for one async worker iteration.
  struct WorkerTimingBreakdown {
    /// Time from UI-thread request submission until the worker dequeues the request.
    double queueWaitMs = 0.0;
    /// Browser yield duration in the maintenance pass preceding this render.
    double idleYieldMs = 0.0;
    /// Optional maintenance callback duration preceding this render.
    double idleCallbackMs = 0.0;
    /// Time acquiring the worker-state lock after idle maintenance.
    double idleLockMs = 0.0;
    /// Condition-variable wait duration preceding this render, including time before submission.
    double idleWaitMs = 0.0;
    /// Worker-thread preflight between dequeue and the measured render iteration.
    double dequeueToStartMs = 0.0;
    /// Time before `CompositorController::renderFrame`, including compositor selection setup.
    double setupMs = 0.0;
    /// Time spent in `CompositorController::renderFrame`.
    double renderFrameMs = 0.0;
    /// Time the captured document remained unavailable for UI edits.
    double documentWriteLockMs = 0.0;
    /// Time spent building composited-preview tile metadata/payloads.
    double buildPreviewMs = 0.0;
    /// Time spent taking the final fallback canvas snapshot, when needed.
    double finalSnapshotMs = 0.0;
    /// Time spent copying compositor diagnostics for editor panels.
    double diagnosticsMs = 0.0;
    /// Browser epoch milliseconds at the UI-thread poll, zero in native builds.
    double polledAtEpochMs = 0.0;
    /// Time from worker result completion until the UI thread polls it.
    double pollDelayMs = 0.0;
    /// Portion of `pollDelayMs` spent waiting for the UI thread's next frame after the result
    /// became pollable. This is the handoff's animation-frame phase wait.
    double wakeToPollMs = 0.0;
    /// GPU-to-CPU readbacks performed by the worker renderer and its offscreen instances.
    int readbackCount = 0;
    /// GPU-to-CPU readbacks performed inside compositor rendering, before document unlock.
    int compositorReadbackCount = 0;
    /// GPU-to-CPU map attempts while preparing changed tile payloads after document unlock.
    int tileHandoffReadbackCount = 0;
    /// GPU-to-CPU map attempts while capturing the final frame, including explicit captures.
    int finalSnapshotReadbackCount = 0;

    /// Legacy device-poll iterations used while waiting for those readbacks.
    int readbackPollIterations = 0;
    /// Cross-thread browser GPU owner dispatches requested by any client thread while this
    /// iteration ran, counted when each is requested. Each blocks its thread until the owner runs
    /// it. Zero in native builds.
    int gpuOwnerDispatchCount = 0;
    /// One-millisecond wait slices that expired while dispatches were pending during this
    /// iteration.
    int gpuOwnerWaitSliceTimeouts = 0;
    /// Blocked wall time added while this iteration ran, recorded as each dispatch completes. It
    /// is not paired with `gpuOwnerDispatchCount`: a dispatch requested before the iteration can
    /// add wait time here, and one still pending at its end adds none.
    double gpuOwnerDispatchWaitMs = 0.0;
    /// Where browser GPU owner dispatches came from and where their blocked time went while this
    /// iteration ran, read as differences of running totals like `gpuOwnerDispatchCount`. All
    /// zero in native builds.
    struct GpuOwnerDispatchDetail {
      /// Dispatches this worker thread requested; the rest of `gpuOwnerDispatchCount` came from
      /// other client threads.
      int requestedByWorker = 0;
      /// Dispatches from every client thread by operation kind, in
      /// `gpu::browser::BrowserGpuOperationKind` order.
      std::array<int, 13> requestedByKind{};
      /// Blocked time from each request until the owner received it.
      double deliveryMs = 0.0;
      /// Blocked time from the owner's receipt until execution started.
      double ownerQueueMs = 0.0;
      /// Blocked time executing on the owner.
      double executeMs = 0.0;
      /// Blocked time from the owner's completion until the requester observed it.
      double completionWakeMs = 0.0;
      /// Completed dispatches by request-to-start latency: at most 50 us, 100 us, 250 us, 1 ms,
      /// 4 ms, 16 ms, 64 ms, then longer.
      std::array<int, 8> startLatencyBuckets{};
      /// Owner time with an active canvas frame, for canvas frames that ended.
      double canvasFrameActiveMs = 0.0;
      /// Canvas frames that ended.
      int canvasFrames = 0;
      /// Requests the owner received while a canvas frame was active, which its runtime wait
      /// pump runs at once.
      int receivedDuringCanvasFrame = 0;
    };
    /// Browser GPU owner dispatch detail for this iteration.
    GpuOwnerDispatchDetail gpuOwnerDispatch;
    /// True when browser readbacks used the event-driven timed WaitAny path.
    bool usedTimedWaitAny = false;
    /// True when the worker's backend device has been declared lost, either by
    /// the driver or by a bounded GPU wait exceeding its deadline.
    bool deviceLost = false;
    /// Which bounded GPU wait declared that loss, when a deadline did.
    svg::GpuWaitTimeoutSite timedOutWaitSite = svg::GpuWaitTimeoutSite::None;
    /// Wall time that wait spent before giving up, in milliseconds.
    int timedOutWaitMs = 0;
    /// Failed full-canvas GPU captures. The previous usable presentation is retained.
    int fullCanvasTextureAllocationFailureCount = 0;
    /// True when the iteration produced nothing to present: no complete compositor tile set, and no
    /// full-canvas payload where one is permitted. A complete frame of a document that paints
    /// nothing is presentable and does not count. The result then carries neither a preview nor a
    /// bitmap, and the UI keeps presenting its previous frame.
    bool nothingToPresent = false;
  };

  /// One paint-order tile from the worker's compositor snapshot. Ids and generations let
  /// presentation reuse unchanged GL textures or Geode UI registrations, including regular
  /// immediate static segments. A matching published tile may carry metadata without a fresh
  /// payload. Geometry is in document units so the presenter follows live zoom while a new
  /// canvas raster is deferred.
  struct CompositedTile {
    /// Static segment, promoted layer, or immediate tile category.
    enum class Kind : std::uint8_t { Segment, Layer, Immediate };

    /// Category of this composited tile.
    Kind kind = Kind::Segment;
    /// Compositor id used to find a reusable cached payload.
    std::string id;
    /// Promoted layer, null for segment and full-canvas tiles.
    Entity layerEntity = entt::null;
    /// Monotonic tile-payload generation.
    std::uint64_t generation = 0;
    /// CPU bitmap payload, uploaded for software or fallback presentation.
    svg::RendererBitmap bitmap;
    /// Backend-owned texture payload. Geode editor builds present this directly via ImGui WGPU.
    std::shared_ptr<const svg::RendererTextureSnapshot> textureSnapshot;
    /// Intrinsic texture dimensions in raster pixels. Metadata-only tiles
    /// keep this populated so the presentation cache can reject stale
    /// texture reuse across canvas-size epochs.
    Vector2i bitmapDimsPx = Vector2i::Zero();
    /// Raster canvas size that produced this payload. Metadata-only reuse is
    /// only valid inside the same raster-canvas epoch.
    Vector2i rasterCanvasSize = Vector2i::Zero();
    /// Canvas-space top-left of `bitmap`, in document units. Editor
    /// multiplies by `pixelsPerDocUnit` to get the on-screen blit
    /// origin.
    Vector2d canvasOffsetDoc = Vector2d::Zero();
    /// Bitmap's intrinsic dimensions, in document units. Editor
    /// multiplies by current `pixelsPerDocUnit` to get the on-screen
    /// blit size - keeps the bitmap stretching with pinch-zoom while
    /// the canvas-size commit is debounced.
    Vector2d bitmapDimsDoc = Vector2d::Zero();
    /// For drag-target tiles, the per-frame DOM translation in doc
    /// units (the delta between the bitmap's rasterize-time DOM
    /// transform and the entity's current DOM transform). Editor
    /// adds this to `canvasOffsetDoc` so the dragged tile slides in
    /// real time without re-rasterizing.
    Vector2d dragTranslationDoc = Vector2d::Zero();
    /// Affine transform from cached document placement to presented document placement.
    Transform2d documentFromCachedDocument = Transform2d();
    /// True when this tile is the active drag target. Useful for
    /// pre-test inspection; the editor's blit math treats drag and
    /// non-drag tiles uniformly via `dragTranslationDoc`.
    bool isDragTarget = false;
    /// Deferred root opacity in `(0, 1]` applied when compositing this tile.
    double opacity = 1.0;
  };

  /// Paint-ordered composited tiles and promoted interaction state.
  struct CompositedPreview {
    /// Paint-order tile list. Presentation samples the tiles in this order at
    /// `(canvasOffsetDoc + dragTranslationDoc) * pixelsPerDocUnit`, with size
    /// `bitmapDimsDoc * pixelsPerDocUnit`.
    std::vector<CompositedTile> tiles;
    /// Primary editor-promoted entity represented by a movable layer tile. Null when Off or when
    /// the requested selection must remain inside its owning compositor tiles.
    Entity entity = entt::null;
    /// Interaction phase that produced this composited preview.
    svg::compositor::InteractionHint interactionKind = svg::compositor::InteractionHint::Selection;
    /// Drag preview state represented by the tile transforms in this result.
    std::optional<RenderRequest::DragPreview> representedDragPreview;
    /// True when the render completed and nothing in the document paints on this raster, so the
    /// complete tile set has no tiles to draw. Presenting it clears the previous artwork. A render
    /// that failed or was not ready publishes no preview instead.
    bool completeWithoutTiles = false;

    /// True when the preview can replace the presented frame: it has tiles, whose payloads
    /// presentation validates later, or it is complete without any.
    [[nodiscard]] bool valid() const { return !tiles.empty() || completeWithoutTiles; }
  };

  /// Geometry captured under the same document guard as the raster payload.
  std::shared_ptr<const CapturedPresentation> capturedPresentation;
  svg::RendererBitmap bitmap;  //!< Optional CPU-readable full-canvas frame.
  std::optional<CompositedPreview>
      compositedPreview;                //!< Paint-ordered compositor tiles, when produced.
  EditorRasterViewport rasterViewport;  //!< Raster viewport used to produce this result.
  ViewportState viewport;               //!< Editor viewport copied from the request.

  /// Request repairs a frame rejected for incompatible raster/pose coverage.
  bool presentationCoverageRepair = false;
  int presentationRepairReason = 0;        //!< Missing presentation proof carried by the request.
  bool overviewInfillOnly = false;         //!< Update retained overview infill only.
  std::uint64_t version = 0;               //!< Document frame version represented by the result.
  std::uint64_t cpuSnapshotRequestId = 0;  //!< Nonzero explicit pixel-capture identity.
  std::uint64_t documentGeneration = 0;    //!< Document generation from the request.
  std::uint64_t fontResourceRevision = 0;  //!< Font-resource revision used by the worker.
  std::vector<svg::FontFaceDependency>
      fontDependencies;   //!< Faces pending before final pixel export.
  double workerMs = 0.0;  //!< Worker iteration latency in milliseconds, zero if unavailable.
  WorkerTimingBreakdown workerTiming;  //!< Phase and handoff timings for this worker iteration.
  /// Compositor renders in this worker iteration: one, or two when a layer promotion succeeds only
  /// after the first render prepared the document. Zero when composited rendering is Off or the
  /// iteration ended before the compositor ran.
  int compositorRenderCount = 0;
  /// Increase of each compositor fast-path counter across this iteration's compositor renders.
  svg::compositor::CompositorController::FastPathCounters compositorFastPathDelta;
  /// Compositor frame statistics across the same renders; see
  /// \ref CombineIterationRenderFrameStats.
  svg::compositor::CompositorController::RenderFrameStats compositorFrameStats;
  /// Most recent interaction-layer promotion request of this iteration and its admission inputs.
  InteractionPromotionOutcome interactionPromotion;
  std::chrono::steady_clock::time_point workerCompletedAt;  //!< Worker completion timestamp.
};

/// Terminal outcome for one low-priority sample-thumbnail render attempt.
enum class SampleThumbnailRenderOutcome : std::uint8_t {
  Rendered,
  FontsPending,
  ResourceLimit,
  Cancelled,
  ParseError,
  RenderError,
  RendererUnavailable,
};

/// Classify a temporary document's font result before destroying it. Retained-budget pressure
/// cannot be repaired by recreating the same preview on another consumer's decode-slot wake.
SampleThumbnailRenderOutcome ClassifyTemporaryFontResources(
    std::span<const svg::FontFaceDependency> dependencies,
    svg::FontResourcePreflight::Status status);

/// Consumer of one bounded low-priority SVG preview render.
enum class AuxiliaryPreviewKind : std::uint8_t {
  Sample,
  FontFamily,
  GradientRamp,  ///< The gradient ramp of the fill and stroke popup.
};

/// One SVG source queued for bounded, low-priority rendering on the existing render worker.
struct SampleThumbnailRenderRequest {
  /// Caller lane for this preview task.
  AuxiliaryPreviewKind kind = AuxiliaryPreviewKind::Sample;
  /// Caller-defined key echoed in the result.
  std::uint64_t key = 0;
  /// Generation used by the caller to reject stale tasks.
  std::uint64_t taskGeneration = 0;
  /// Font-store wake at task submission.
  std::uint64_t fontWakeRevision = 0;
  /// Owned SVG source for the worker's parse.
  std::string source;
  /// Output dimensions in device pixels.
  Vector2i dimensions = Vector2i::Zero();
  /// Require a GPU snapshot because the requesting UI has a texture consumer. Refusal produces no
  /// CPU fallback.
  bool requireTextureSnapshot = false;
  /// Test-only explicit pixel oracle captured on the producer thread. Production callers leave
  /// this false and never read sample-card pixels back.
  bool captureTextureSnapshotForTesting = false;
  /// Root renderer used to create the worker-local offscreen on native builds.
  ///
  /// Browser builds ignore this pointer and reuse the renderer already owned by their worker.
  /// The native caller must keep it alive until the result is polled or the renderer is destroyed.
  svg::RendererInterface* nativeRenderer = nullptr;
};

/// Per-stage wall-clock timings (in milliseconds) for one sample-thumbnail render attempt.
struct SampleThumbnailStageTimings {
  /// Time spent acquiring or lazily constructing the worker-local offscreen renderer.
  double offscreenAcquireMs = 0.0;
  /// Time spent parsing the thumbnail SVG source.
  double parseMs = 0.0;
  /// Time spent preparing the parsed document (styles, layout, shapes, render tree).
  double prepareMs = 0.0;
  /// Time spent drawing the prepared document into the offscreen renderer.
  double drawMs = 0.0;
  /// Time spent capturing the rendered bitmap or GPU snapshot.
  double snapshotMs = 0.0;
  /// Time from cancellation request to cancelled iteration completion (`0.0` when not cancelled).
  double cancelLatencyMs = 0.0;
};

/// Backend-native image returned by one asynchronous sample-thumbnail attempt.
struct SampleThumbnailRenderResult {
  AuxiliaryPreviewKind kind =
      AuxiliaryPreviewKind::Sample;        //!< Caller lane that produced this result.
  std::uint64_t key = 0;                   //!< Caller-defined key echoed from the request.
  std::uint64_t taskGeneration = 0;        //!< Task generation echoed from the request.
  std::uint64_t fontWakeRevision = 0;      //!< Shared font-store wake revision for this attempt.
  std::uint64_t fontResourceRevision = 0;  //!< Font-resource revision observed by the worker.
  std::vector<svg::FontFaceDependency> fontDependencies;  //!< Fonts on which this preview depends.
  SampleThumbnailRenderOutcome outcome =
      SampleThumbnailRenderOutcome::RenderError;  //!< Terminal outcome of this preview attempt.
  svg::RendererBitmap bitmap;  //!< CPU payload, or a test-only oracle beside a GPU texture.
  /// Captured GPU texture for a sample card.
  std::shared_ptr<const svg::RendererTextureSnapshot> textureSnapshot;

  /// Self-contained SVG with font-preview text replaced by glyph paths.
  std::string outlinedSvg;
  /// Per-stage wall-clock timings recorded for this sample-thumbnail attempt.
  SampleThumbnailStageTimings stageTimings;
};

/// Observable state and monotonic counters for the bounded sample-thumbnail lane.
struct SampleThumbnailRenderStats {
  /// Actual GPU readbacks for preview lanes that explicitly require CPU output, such as fonts.
  std::uint64_t readbackCount = 0;
  /// Requests accepted into the thumbnail lane.
  std::uint64_t requested = 0;
  /// Attempts started on the worker.
  std::uint64_t started = 0;
  /// Attempts completed, including cancellation.
  std::uint64_t completed = 0;
  /// Requests classified with a Rendered outcome.
  std::uint64_t rendered = 0;
  /// Requests cancelled before a publishable result.
  std::uint64_t cancelled = 0;
  /// Worker-local offscreen renderer creations.
  std::uint64_t offscreenRendererCreations = 0;
  /// Offscreen constructor entries.
  std::uint64_t offscreenRendererConstructionStarts = 0;
  /// Test-held constructor is active.
  bool offscreenRendererConstructionBlocked = false;
  /// Foreground handoffs during worker-local offscreen construction.
  std::uint64_t foregroundHandoffWaits = 0;
  /// True once the first worker-local offscreen renderer initialization has completed.
  bool firstAttemptCompleted = false;
  /// Whether one thumbnail task is queued.
  bool pending = false;
  /// Whether the worker is processing a thumbnail task.
  bool active = false;
  /// Whether a result awaits polling.
  bool resultReady = false;
  /// Per-stage wall-clock timings from the most recently completed sample-thumbnail iteration.
  SampleThumbnailStageTimings lastStageTimings;
};

/// Whether construction starts the render worker or leaves it inert until an explicit start call.
enum class RenderWorkerStartMode : std::uint8_t {
  Immediate,
  Deferred,
};

/// Whether \ref RenderWorker runs renders on a dedicated background thread or synchronously inline
/// on the caller's thread.
enum class RenderThreadMode : std::uint8_t {
  Dedicated,
  Inline,
};

/// Ostream output operator for \ref RenderThreadMode, for test diagnostics.
inline std::ostream& operator<<(std::ostream& os, RenderThreadMode mode) {
  switch (mode) {
    case RenderThreadMode::Dedicated: return os << "Dedicated";
    case RenderThreadMode::Inline: return os << "Inline";
  }
  UTILS_UNREACHABLE();
}

/// Construction options for \ref RenderWorker.
struct RenderWorkerOptions {
  /// Whether construction starts the worker thread or waits for \ref RenderWorker::start.
  RenderWorkerStartMode startMode = RenderWorkerStartMode::Immediate;
  /// Explicit thread mode override. When unset, selects `Inline` if threading is compiled out or
  /// disabled by configuration on \ref scheduler (except in threaded browser builds, which always
  /// run `Dedicated`), and `Dedicated` otherwise.
  std::optional<RenderThreadMode> mode = std::nullopt;
  /// Optional scheduler used to check configured threading state and to adopt a slot on the
  /// dedicated worker thread. Non-owning; may be null. When non-null, must outlive this
  /// \ref RenderWorker (or remain alive until \ref RenderWorker::shutdown returns).
  tasks::TaskScheduler* scheduler = nullptr;
};

/// Background render worker with foreground document and low-priority thumbnail lanes.
class RenderWorker {
public:
  /// Construct the worker, starting its thread unless deferred.
  /// @param options Construction options, including whether to start immediately or wait for an
  /// explicit start call.
  explicit RenderWorker(RenderWorkerOptions options = {});
  ~RenderWorker();

  RenderWorker(const RenderWorker&) = delete;
  RenderWorker& operator=(const RenderWorker&) = delete;
  RenderWorker(RenderWorker&&) = delete;
  RenderWorker& operator=(RenderWorker&&) = delete;

  /**
   * Start the render worker after its borrowed main-thread dependencies are ready.
   *
   * Native construction starts immediately for existing standalone users. Browser editor startup
   * calls this explicitly after synchronous main-thread WebGPU initialization, because Safari
   * cannot safely interleave another device's Promise completion with an Asyncify readback.
   * Repeated calls and calls after shutdown are no-ops.
   */
  void start();

  /// Effective execution mode resolved at construction.
  [[nodiscard]] RenderThreadMode mode() const noexcept { return mode_; }

  /**
   * Run bounded slices of pending low-priority work (idle GPU maintenance, compositor cache
   * warmup, and sample/font thumbnails) on the caller's thread when in \ref
   * RenderThreadMode::Inline mode. Polls cancellation tokens between slices and stops once \p
   * budget elapses. No-op in
   * \ref RenderThreadMode::Dedicated mode.
   *
   * @param budget Maximum wall-clock time budget for this idle slice.
   */
  void runIdleWork(std::chrono::milliseconds budget);

  /// True when this instance currently owns a joinable/running render worker.
  [[nodiscard]] bool workerStartedForTesting() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
#if DONNER_THREADING_ENABLED
    return thread_.joinable();
#else
    return false;
#endif
  }

  /**
   * Stop accepting work, cancel both priority lanes, detach the wake callback, and join the worker.
   *
   * Safe to call more than once from the owning thread. The destructor calls this automatically;
   * owners with borrowed worker dependencies may call it earlier to control teardown order.
   */
  void shutdown();

  /// Returns true while a render/result or document-reading cache warmup owns the input gate.
  /// The UI thread must not touch the `Renderer` or mutate the `SVGDocument` while this returns
  /// true.
  [[nodiscard]] bool isBusy() const;

  /**
   * Like \ref isBusy, and when busy also registers for a wake so a deferring caller need not poll.
   *
   * Foreground renders and cancellations wake when they finish, and a staged result woke when it
   * was staged; the caller opens that gate itself with its next \ref pollResult. Speculative
   * compositor warmup wakes only for a caller registered here or by \ref cancelInFlight. A caller
   * that polls results every frame before this check can therefore wait for the next wake instead
   * of requesting a frame every frame, which would redraw at display rate for the whole render.
   */
  [[nodiscard]] bool isBusyWithIdleWake();

  /// Returns true when a completed render result is staged and waiting for \ref pollResult.
  /// Unlike \ref isBusy, this returns true in \ref RenderThreadMode::Inline mode as well so
  /// callers do not post a duplicate render before consuming the staged result.
  [[nodiscard]] bool hasUnpolledResult() const;

  /// Returns true while \ref isBusy or \ref hasUnpolledResult holds.
  [[nodiscard]] bool isBusyOrHasUnpolledResult() const;

  /// Returns true while \ref isBusyWithIdleWake or \ref hasUnpolledResult holds.
  [[nodiscard]] bool isBusyOrHasUnpolledResultWithIdleWake();

  /// True only when no document, warmup, or auxiliary preview can observe a changed font store.
  /// Pending results must be consumed before adoption so they retain their original font epoch.
  [[nodiscard]] bool isFontResourceAdoptionSafe() const;

  /// Returns true only while the worker may still be computing or cancelling a render.
  /// Unlike `isBusy()`, a staged result waiting in `DoneState` is not in flight.
  [[nodiscard]] bool hasRenderInFlightForTesting() const;

  /// Whether a render request is still queued rather than owned by the worker.
  [[nodiscard]] bool hasPendingRenderForTesting() const;

  /**
   * Wait until no worker render is actively in flight.
   *
   * @param deadline Steady-clock deadline for the bounded wait.
   */
  [[nodiscard]] bool waitUntilNoRenderInFlightForTesting(
      std::chrono::steady_clock::time_point deadline);

  /// Whether the compositor's document reference is bound to the renderer-owned retained value.
  /// A compositor bound to a request-local RenderLease becomes dangling before deferred warmup.
  [[nodiscard]] bool compositorUsesRetainedDocumentForTesting() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return compositor_ != nullptr && compositorDocument_.has_value() &&
           &compositor_->document() == &*compositorDocument_;
  }

  /**
   * Inject a fixed delay into each worker render attempt for replay tests.
   *
   * @param delay Delay duration. Negative durations are clamped to zero.
   */
  void setReplayRenderDelayForTesting(std::chrono::milliseconds delay);

  /**
   * Keep the replay render delay running after a cancel request, as raster work keeps the document
   * until it reaches its next cancellation check, so input can arrive while the worker holds it.
   *
   * @param ignore True to finish every later delay even after cancellation.
   */
  void setReplayRenderDelayIgnoresCancellationForTesting(bool ignore) {
    replayRenderDelayIgnoresCancellationForTesting_.store(ignore, std::memory_order_release);
  }

  /// Pause queued renders before they acquire the document, for deterministic handoff replays.
  /// Shutdown always releases this pause.
  void setReplayDocumentAccessBlockedForTesting(bool blocked);

  /**
   * Hold each staged result for a fixed number of poll attempts in replay tests.
   *
   * @param frameCount Number of poll attempts to withhold a newly staged result.
   */
  void setReplayResultHoldFramesForTesting(int frameCount);

  /// End replay-only delivery holds for the staged result and later results.
  /// Leaves any staged result intact for normal polling and wakes the owner outside the mutex.
  void releaseReplayResultHoldForTesting();

  /// State of the test-only completion barrier; see `requestCompletionBarrierForTesting`.
  enum class CompletionBarrier : std::uint32_t {
    Off,        ///< Every render publishes its result as soon as it finishes.
    Requested,  ///< Armed by the next `armRequestedCompletionBarrierForTesting` call.
    Armed,      ///< The next render that finishes with a result to publish will wait.
    Holding,    ///< A finished render is waiting, unpublished and without its completion wake.
  };

  /**
   * Request a test-only barrier between a finished foreground render and its result.
   *
   * The next `armRequestedCompletionBarrierForTesting` call arms it; the editor makes that call
   * when a sample becomes the active document, so only renders of that document can be held. The
   * first armed render that finishes with a result to publish then waits in `Holding` until
   * `releaseCompletionBarrierForTesting`: no frame can poll its result and its completion wake has
   * not fired. A held render that is cancelled, superseded or shut down publishes nothing, so it
   * passes and the barrier stays armed for the next render. A browser test uses this to stop
   * driving frames and let them drain before a result can exist. The barrier is process-wide so a
   * browser test can reach it without a renderer instance; product code never requests it.
   *
   * @return The state before the call; the request applies only when that was `Off`.
   */
  static CompletionBarrier requestCompletionBarrierForTesting();

  /// Arm a requested completion barrier; without a request this does nothing.
  static void armRequestedCompletionBarrierForTesting();

  /// Turn the completion barrier off, letting a held render publish its result.
  /// @return The state before the call.
  static CompletionBarrier releaseCompletionBarrierForTesting();

  /// Current completion barrier state.
  static CompletionBarrier completionBarrierForTesting();

  /**
   * Drop every compositor tile a completed render produced, as a render whose tile payloads all
   * failed would, so tests can drive the result that carries nothing to present. Unlike a real
   * failure, the compositor's own tiles stay valid and clean; only the published result omits them.
   *
   * @param withhold True to withhold the tiles of every later render, false to publish them again.
   */
  void setWithholdCompositorTilesForTesting(bool withhold) {
    withholdCompositorTilesForTesting_.store(withhold, std::memory_order_release);
  }

  /// Install a synthetic low-priority warmup state for document-access gate tests.
  void stageCompositorWarmupForTesting(bool pending, bool active) {
    std::lock_guard<donner::Mutex> lock(mutex_);
    if (std::holds_alternative<ShutdownState>(workerState_)) {
      return;
    }
    pendingCompositorWarmup_ = pending;
    compositorWarmupActive_ = active;
  }

  /// Simulate the active warmup releasing its document guard.
  void completeCompositorWarmupForTesting() {
    std::function<void()> wake;
    {
      std::lock_guard<donner::Mutex> lock(mutex_);
      pendingCompositorWarmup_ = false;
      compositorWarmupActive_ = false;
      if (std::exchange(compositorWarmupReleaseWakePending_, false)) {
        wake = wakeCallback_;
      }
    }
    notifyAll();
    if (wake) {
      wake();
    }
  }

  /// Number of poll attempts that intentionally withheld a staged result for replay tests.
  [[nodiscard]] std::uint64_t replayResultHoldPollCountForTesting() const {
    return replayResultHoldPollCount_.load(std::memory_order_acquire);
  }

  /// Post a render request to the worker. Non-blocking. If the worker is busy,
  /// this cancels the in-flight render at the next compositor safe point and
  /// replaces the pending request slot with the latest request.
  void requestRender(const RenderRequest& request);

  /// Cancel an in-flight render without posting a replacement. Use when the
  /// current render is dispensable and the UI needs the worker to become idle
  /// before dispatching registry-touching input.
  /// Safe to call from any thread.
  void cancelInFlight();

  /// Count of renders that were cancelled mid-flight by a subsequent
  /// `requestRender`. Exposed for tests
  /// to assert preemption is engaging (vs. the worker silently
  /// queueing requests). Incremented under the internal mutex; safe
  /// to read from any thread.
  [[nodiscard]] std::uint64_t cancelledRenderCount() const {
    return cancelledRenderCount_.load(std::memory_order_acquire);
  }

  /// If a render has completed since the last call, returns the
  /// resulting bitmap and transitions the worker back to idle. Returns
  /// `std::nullopt` if no render is pending-ready (either still busy
  /// or idle with nothing to hand off).
  std::optional<RenderResult> pollResult();

  /**
   * Forget payload identities from a polled result that the presenter discarded.
   * Call immediately after polling, before posting another render. Retained GPU tiles are
   * unchanged.
   *
   * @param result The most recently polled, unpresented result.
   */
  void discardUnpresentedResult(const RenderResult& result);

  /**
   * Record an overview replacing the active split tile set as a full-canvas fallback.
   * Call after presentation and before posting another render.
   *
   * @param result A previously polled overview with a valid full-canvas preview.
   */
  void noteOverviewPresentedAsActive(const RenderResult& result);

  /**
   * Queue one low-priority SVG thumbnail on this renderer's existing worker.
   *
   * The lane has exactly one slot spanning pending, active, and completed-but-unpolled work. Main
   * document renders always take priority and cancel an active thumbnail at the next safe point.
   *
   * @return True when the request was accepted, false when the bounded slot is occupied or the
   * renderer is shutting down.
   */
  [[nodiscard]] bool requestSampleThumbnail(SampleThumbnailRenderRequest request);

  /// Poll one completed sample-thumbnail result without changing main-document busy state.
  [[nodiscard]] std::optional<SampleThumbnailRenderResult> pollSampleThumbnailResult();

  /// Drop queued/unpolled sample-thumbnail work and cancel an active attempt.
  void cancelSampleThumbnailWork();

  /// Snapshot low-priority worker counters and slot state.
  [[nodiscard]] SampleThumbnailRenderStats sampleThumbnailRenderStats() const;

  /// Inject a cancellation-aware delay before thumbnail parsing for deterministic priority tests.
  void setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds delay);

  /// Recreate and pause one numbered offscreen renderer construction for browser handoff tests.
  void setSampleThumbnailRendererCreationPlanForTesting(int requestNumber,
                                                        std::chrono::milliseconds delay);

  /// Install a callback that the worker thread invokes when a render
  /// result or cancellation completes. Used by the editor's on-demand
  /// render loop to wake the UI thread (e.g. via `glfwPostEmptyEvent`)
  /// so fresh results or newly-idle deferred input get picked up
  /// without continuous polling.
  ///
  /// The callback runs on the worker thread. It must be thread-safe
  /// and must NOT re-enter the renderer - a simple wake-up post into
  /// the window's event queue is the intended use.
  void setWakeCallback(std::function<void()> callback);

  /// Owner-thread GPU maintenance for a renderer that has stopped drawing. The worker runs poll
  /// before sleeping and on short timed wakes only while completed work may free resources.
  void setIdleMaintenance(std::function<void()> poll, std::function<bool()> hasWork);

  /**
   * Work to do once, in small steps, while the worker has nothing else to do. Steps run on the
   * worker thread after the first render finished, behind every other kind of work, and the worker
   * looks for a request or a shutdown between two steps. An inline worker never runs them.
   *
   * @param step Does one step and returns whether more remain. Not called again after it returns
   *   false.
   */
  void setIdleWarmup(std::function<bool()> step);

  /// Wake the worker when another thread retires a handle to its GPU context.
  void requestIdleMaintenance();

  /// Toggle whether the compositor uses tight-bounded segment
  /// rasterization. The change applies at the start
  /// of the next worker iteration - `renderFrame` calls
  /// `CompositorController::setTightBoundedSegmentsEnabled` before
  /// compositing, which marks all cached segments dirty so the flip
  /// takes full effect that frame.
  ///
  /// Safe to call from the UI thread while a render is in flight; the
  /// flag is stored in an `std::atomic<bool>`, and the worker reads it
  /// at a well-defined point in each iteration.
  void setTightBoundedSegmentsEnabled(bool enabled) {
    tightBoundedSegments_.store(enabled, std::memory_order_release);
  }

  /// Mirror of the current toggle state. UI reads this to render the
  /// correct check state in the View menu without racing the worker.
  [[nodiscard]] bool tightBoundedSegmentsEnabled() const {
    return tightBoundedSegments_.load(std::memory_order_acquire);
  }

  /// Select how the worker uses the compositor: full compositing, cached
  /// layers for filters only, or no compositor at all (direct full-document
  /// renders). See \ref CompositedRenderingMode. The change applies at the
  /// start of the next worker iteration: entering `Off` destroys the live
  /// `CompositorController`; leaving `Off` or changing between the other
  /// modes reconstructs it with the matching `CompositorConfig`. Every mode
  /// produces identical pixels.
  ///
  /// Same threading contract as
  /// \ref donner::editor::RenderWorker::setTightBoundedSegmentsEnabled
  /// "setTightBoundedSegmentsEnabled":
  /// safe to call from the UI thread while a render is in flight.
  void setCompositedRenderingMode(CompositedRenderingMode mode) {
    compositedRenderingMode_.store(mode, std::memory_order_release);
  }

  /// Mirror of the current mode. UI reads this to render the correct radio
  /// state in the View menu without racing the worker.
  [[nodiscard]] CompositedRenderingMode compositedRenderingMode() const {
    return compositedRenderingMode_.load(std::memory_order_acquire);
  }

  /// Toggle the Geode geometry debug overlay
  /// (\ref donner::svg::RendererInterface::setDebugGeometryOverlay
  /// "RendererInterface::setDebugGeometryOverlay") on the root document
  /// renderer. The change applies at the start of the next worker iteration.
  /// Each state transition clears retained compositor state once. While
  /// enabled, selection promotion/prewarm remains suppressed and every render
  /// presents one flat full-document root frame so retained tiles cannot crop
  /// or cover the frame-final wireframe. Disabling performs one transition
  /// reset, then normal retained promotion resumes.
  ///
  /// Same threading contract as
  /// \ref donner::editor::RenderWorker::setTightBoundedSegmentsEnabled
  /// "setTightBoundedSegmentsEnabled":
  /// safe to call from the UI thread while a render is in flight.
  void setGeometryDebugOverlayEnabled(bool enabled) {
    geometryDebugOverlay_.store(enabled, std::memory_order_release);
  }

  /// Number of times the worker has called `CompositorController::resetAllLayers()`
  /// since construction. Tests use this to assert that frame-version mutations
  /// do not masquerade as document replacements.
  ///
  /// Counts resets driven by a `request.documentGeneration` mismatch and
  /// geometry-debug state transitions; not the implicit reset performed on
  /// first compositor construction.
  ///
  /// Safe to read from the UI thread; incremented under the internal mutex on
  /// the worker.
  [[nodiscard]] std::uint64_t compositorResetCountForTesting() const {
    return compositorResetCount_.load(std::memory_order_acquire);
  }

  /// Number of times the worker has reconstructed `compositor_` from scratch.
  /// First construction counts as one. Tests use this to verify that structural
  /// remaps preserve cached layer state across drag-writeback reparses.
  ///
  /// Safe to read from the UI thread; incremented under the internal mutex
  /// on the worker.
  [[nodiscard]] std::uint64_t compositorReconstructCountForTesting() const {
    return compositorReconstructCount_.load(std::memory_order_acquire);
  }

  /// Snapshot of the compositor's fast-path counters. Read-only - the worker
  /// writes them under the mutex when transitioning to Done. Returns zeros
  /// before the compositor is constructed (first render not yet requested).
  /// UI-thread safe.
  [[nodiscard]] svg::compositor::CompositorController::FastPathCounters
  compositorFastPathCountersForTesting() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastFastPathCounters_;
  }

  /// Snapshot of the worker compositor's immediate-vs-cached raster costs from the latest
  /// completed render.
  [[nodiscard]] svg::compositor::CompositorController::RenderFrameStats compositorRenderFrameStats()
      const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastCompositorRenderFrameStats_;
  }

  /// Device-health outcome the render worker observed, independent of any
  /// frame it produced.
  ///
  /// A bounded GPU wait that burns its deadline declares the device lost and
  /// ends the worker iteration with nothing to hand over, so the per-frame
  /// diagnostics a result carries are never published. That makes the most
  /// severe renderer failure the only one that leaves no trace in the frame
  /// stats. The worker records the outcome here instead, so a poller can
  /// report it without a frame ever landing.
  struct GpuWaitFailure {
    /// True once the worker's backend device has been declared lost. Sticky.
    bool deviceLost = false;
    /// Which bounded GPU wait declared that loss, when a deadline did.
    svg::GpuWaitTimeoutSite timedOutWaitSite = svg::GpuWaitTimeoutSite::None;
    /// Wall time that wait spent before giving up, in milliseconds.
    int timedOutWaitMs = 0;
    /// Bumped whenever the record above changes. A poller compares it against
    /// what it last reported so a sticky loss is reported once rather than on
    /// every frame.
    std::uint64_t generation = 0;
  };

  /// Snapshot of the worker's GPU-wait failure record. UI-thread safe.
  [[nodiscard]] GpuWaitFailure gpuWaitFailure() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return gpuWaitFailure_;
  }

  /// Fold one render attempt's device-health stats into the failure record, as
  /// the worker does at the end of every iteration. Tests use this to pin the
  /// record's deduplication without hanging a real GPU.
  void noteGpuWaitOutcomeForTesting(const svg::RendererReadbackStats& readbackStats) {
    noteGpuWaitOutcome(readbackStats);
  }

  /// Snapshot of the compositor's per-layer diagnostic rows. Captured under
  /// the worker mutex at every Done transition;
  /// the UI thread copies the cached vector out under the lock. Empty
  /// before the first render lands or when the compositor isn't
  /// instantiated.
  [[nodiscard]] std::vector<svg::compositor::CompositorController::LayerInspectorRow>
  compositorLayerInspectorRows() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastLayerInspectorRows_;
  }

  /// Snapshot of the compositor's per-segment diagnostic rows. Same
  /// capture point and locking as the per-layer rows.
  [[nodiscard]] std::vector<svg::compositor::CompositorController::SegmentInspectorRow>
  compositorSegmentInspectorRows() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastSegmentInspectorRows_;
  }

  /// Unified in-paint-order snapshot of every tile the compositor samples to produce the final
  /// composite.
  /// The editor's layer-inspector panel renders this list with
  /// thumbnails for every tile so the operator can see the
  /// comprehensive composite at a glance.
  [[nodiscard]] std::vector<svg::compositor::CompositorController::CompositeTileSnapshot>
  compositorCompositeTiles() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastCompositeTiles_;
  }

  /// Compositor-wide diagnostic state: active-hints count, layer
  /// count, split-path active flag, drag-target entity, canvas
  /// size. The editor's layer-inspector panel renders this as a
  /// state header so the operator can spot mismatches between the
  /// editor's idea of the drag target and the compositor's.
  [[nodiscard]] svg::compositor::CompositorController::StateSnapshot compositorState() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastStateSnapshot_;
  }

  /// The worker's current view of which entity is promoted. Read on
  /// the UI thread; the worker updates it under the same mutex as the
  /// other snapshot fields when transitioning to Done. `entt::null`
  /// when the worker hasn't promoted anything (e.g. promotion was
  /// refused). Compare against the editor's selection to spot races
  /// between the editor's `selectedEntity` and what the compositor
  /// actually holds.
  [[nodiscard]] Entity workerCompositorEntity() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastWorkerCompositorEntity_;
  }

  /// Output raster size from the worker's last-completed render. This is the
  /// presentation epoch: at high zoom it can be smaller than the SVG
  /// document's semantic canvas size because the worker rendered only the
  /// visible viewport plus margin.
  [[nodiscard]] Vector2i lastDocumentCanvasSize() const {
    std::lock_guard<donner::Mutex> lock(mutex_);
    return lastDocumentCanvasSize_;
  }

  /// Enable expensive compositor inspector snapshots for the developer panel.
  /// Scalar render timing and fast-path counters remain available when disabled.
  void setCompositorDiagnosticsEnabled(bool enabled) {
    compositorDiagnosticsEnabled_.store(enabled, std::memory_order_release);
  }

private:
  void notifyOne() {
#if DONNER_THREADING_ENABLED
    cv_.notify_one();
#endif
  }
  void notifyAll() {
#if DONNER_THREADING_ENABLED
    cv_.notify_all();
#endif
  }

#if DONNER_THREADING_ENABLED
  void workerLoop();
  /// Wait for the replay-only input pause; returns with the worker mutex held, including shutdown.
  void waitForReplayDocumentAccess(std::unique_lock<donner::Mutex>& lock);
  /// Poll an idle GPU context, then wait for work with a short completion timer only while needed.
  /// Returns with \p lock held so the worker can consume its state without a race.
  /// @param lock Deferred worker-state lock. @param timing Receives the preceding idle-pass
  /// timings.
  bool waitForRenderOrIdleMaintenance(std::unique_lock<donner::Mutex>& lock,
                                      RenderResult::WorkerTimingBreakdown& timing);
  /// Complete a cancellation dequeued before rendering and notify its waiting owner.
  bool finishCancelledBeforeRender(std::unique_lock<donner::Mutex>& lock);
#endif
  /// Stage a render request under mutex_ with capture ID and structural remap lookup.
  RenderRequest stageRenderRequestLocked(const RenderRequest& request);
  /// Execute a foreground render synchronously on the caller's thread in Inline mode.
  void requestRenderInline(const RenderRequest& request);
  /// Run one step of the idle warmup unless other work is waiting. Worker thread only.
  void runIdleWarmupStep();
  /// Run one idle-maintenance callback slice for Inline mode.
  void runIdlePollSlice();
  /// Run one pending compositor-warmup slice for Inline mode.
  void runIdleWarmupSlice();
  /// Run one pending sample-thumbnail slice for Inline mode.
  void runIdleThumbnailSlice();
  /// Run one foreground render iteration shared by Dedicated and Inline modes.
  void runForegroundIteration(RenderRequest& request, svg::Renderer& requestRenderer,
                              RenderResult::WorkerTimingBreakdown& workerTiming);
  /// Clear compositor state when entering CompositedRenderingMode::Off.
  void resetCompositorForOffMode();
  /// Reconstruct compositor controller for a new renderer or composited mode.
  void reconstructCompositorForRequest(const RenderRequest& request,
                                       svg::SVGDocument& requestDocument,
                                       svg::Renderer& requestRenderer,
                                       CompositedRenderingMode renderMode);
  /// Remap or reset compositor state when the underlying document handle swaps.
  void handleDocumentSwapForRequest(const RenderRequest& request,
                                    svg::SVGDocument& requestDocument);
  /// Sync compositor existence, mode, and document-replacement remap for one render request.
  void syncCompositorForRequest(const RenderRequest& request, svg::SVGDocument& requestDocument,
                                svg::Renderer& requestRenderer);
  /// Apply geometry debug overlay state transitions for one render request.
  bool applyGeometryDebugOverlayForRequest(svg::Renderer& requestRenderer);
  /// Demote previously promoted entities no longer in desiredEntities.
  void demoteRemovedEntities(const std::vector<Entity>& desiredEntities);
  /// Promote desired entities and record the latest promotion outcome.
  void promoteDesiredEntities(const std::vector<Entity>& desiredEntities,
                              svg::compositor::InteractionHint desiredKind,
                              InteractionPromotionOutcome& interactionPromotion);
  /// Synchronize desired interaction promotions for one render request.
  void syncPromotionsForRequest(const RenderRequest& request,
                                const std::vector<Entity>& desiredEntities,
                                svg::compositor::InteractionHint desiredKind,
                                InteractionPromotionOutcome& interactionPromotion);
  /// Execute one compositor or direct render pass and any post-prepare promotion retry.
  bool executeRenderPass(
      const svg::RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
      svg::Renderer& requestRenderer, svg::SVGDocument& requestDocument,
      const std::vector<Entity>& desiredEntities, svg::compositor::InteractionHint desiredKind,
      InteractionPromotionOutcome& interactionPromotion, int& compositorRenderCount,
      std::optional<svg::compositor::CompositorController::RenderFrameStats>& earlierRenderStats);
  /// Whether a tile with the given identity and dimensions was already published.
  [[nodiscard]] bool publishedTextureMatches(const std::string& tileId,
                                             RenderResult::CompositedTile::Kind kind,
                                             std::uint64_t generation, const Vector2i& bitmapDims,
                                             const Vector2i& outputCanvasSize) const;
  /// Decide which tile bitmap payloads must be snapshotted for upload.
  [[nodiscard]] svg::compositor::CompositorTileBitmapPayload chooseCompositedPreviewPayload(
      const std::vector<svg::compositor::CompositorTile>& compositorTiles,
      const std::vector<Entity>& dragPreviewEntities, const Vector2i& outputCanvasSize,
      bool activeDragRequest) const;
  /// Convert one compositor tile into a presentation CompositedTile.
  [[nodiscard]] std::optional<RenderResult::CompositedTile> buildCompositedPreviewTile(
      svg::compositor::CompositorTile& ct, const EditorRasterViewport& rasterViewport,
      const Transform2d& documentFromOutput, const Box2d& documentViewBox,
      const Vector2i& outputCanvasSize, svg::Renderer& requestRenderer, bool& cancelled);
  /// Build a composited preview from the compositor's current tile state.
  std::optional<RenderResult::CompositedPreview> buildCompositedPreviewForRequest(
      const RenderRequest& request, const EditorRasterViewport& rasterViewport,
      const Box2d& documentViewBox, const Vector2i& outputCanvasSize, bool activeDragRequest,
      bool desiredPromotionCoverageComplete, svg::Renderer& requestRenderer);
  /// Finalize full-canvas snapshots, fallback preview, and memory attribution for one iteration.
  void finalizePresentationOutput(const RenderRequest& request,
                                  const EditorRasterViewport& rasterViewport,
                                  const Box2d& documentViewBox, bool geometryDebugOverlay,
                                  svg::Renderer& requestRenderer,
                                  const svg::RendererReadbackStats& compositorReadbackStats,
                                  const svg::RendererReadbackStats& handoffReadbackStats,
                                  std::optional<RenderResult::CompositedPreview>& compositedPreview,
                                  svg::RendererBitmap& bitmap,
                                  RenderResult::WorkerTimingBreakdown& workerTiming);
  /// Publish a completed render result into DoneState and fire any installed wake callback.
  void publishCompletedRender(
      const RenderRequest& request, const EditorRasterViewport& rasterViewport,
      const Vector2i& outputCanvasSize, bool activeDragRequest,
      std::chrono::steady_clock::time_point workerStart,
      std::shared_ptr<const CapturedPresentation> capturedPresentation,
      std::vector<svg::FontFaceDependency> fontDependencies, svg::RendererBitmap bitmap,
      std::optional<RenderResult::CompositedPreview> compositedPreview,
      const svg::compositor::CompositorController::FastPathCounters& fastPathCountersBeforeRender,
      int compositorRenderCount,
      const std::optional<svg::compositor::CompositorController::RenderFrameStats>&
          earlierRenderStats,
      const InteractionPromotionOutcome& interactionPromotion,
      RenderResult::WorkerTimingBreakdown& workerTiming);
  /// Record a cancelled foreground iteration and notify any waiting caller.
  void finishCancelledForegroundIteration(svg::Renderer& requestRenderer);
  /// Run one compositor first-frame warmup pass shared by Dedicated and Inline modes.
  void runCompositorWarmupIteration();
  /// Acquire or reuse the offscreen renderer for one sample thumbnail request.
  svg::RendererInterface* acquireSampleThumbnailOffscreenRenderer(
      const SampleThumbnailRenderRequest& request, svg::RendererInterface* workerRoot,
      bool delaySampleThumbnailRendererCreation);
#if defined(__EMSCRIPTEN__)
  /// Create the Emscripten offscreen thumbnail renderer, installing any test delay hook on
  /// \p workerRoot when present.
  std::unique_ptr<svg::RendererInterface> createEmscriptenSampleThumbnailRenderer(
      svg::RendererInterface& effectiveRoot, svg::RendererInterface* workerRoot,
      bool delaySampleThumbnailRendererCreation);
#endif
  /// Publish a completed sample thumbnail result and wake any registered caller.
  void publishSampleThumbnailResult(SampleThumbnailRenderResult result,
                                    const svg::RendererReadbackStats& previewReadbackStats);
  /// Run one sample/font thumbnail iteration shared by Dedicated and Inline modes.
  void runSampleThumbnailIteration(SampleThumbnailRenderRequest request,
                                   svg::RendererInterface* workerRoot,
                                   bool delaySampleThumbnailRendererCreation);
  /// Run the replay-only render delay inside the worker's document access.
  /// @return True when no delay is set; otherwise false if the render is cancelled when the delay
  /// ends.
  bool runReplayRenderDelay();
  /// Wait at an armed completion barrier while this finished render still has a result to publish.
  void waitAtCompletionBarrierForTesting();
  bool prepareSampleThumbnailRendererForRequest(std::unique_ptr<svg::RendererInterface>& renderer,
                                                svg::RendererInterface*& rendererRoot,
                                                svg::RendererInterface* requestedRoot);
  void delaySampleThumbnailRendererCreationForTesting(bool shouldDelay,
                                                      int constructionStart) const;
  void finishSampleThumbnailRendererCreation();
  /// Record the monotonic timestamp of the first cancellation request for the active thumbnail.
  void recordSampleThumbnailCancelRequested();
  /// Compute elapsed milliseconds since \ref sampleThumbnailCancelRequestedNs_ (or `0.0` if unset).
  [[nodiscard]] double sampleThumbnailCancelLatencyMs() const;

  RenderThreadMode mode_ = RenderThreadMode::Dedicated;
#if DONNER_THREADING_ENABLED
  tasks::TaskScheduler* scheduler_ = nullptr;
#endif
#if DONNER_THREADING_ENABLED
  std::thread thread_;
  donner::ConditionVariable cv_;
#endif
  std::atomic<bool> workerExited_{true};
  mutable donner::Mutex mutex_;
  std::uint64_t nextCaptureId_ = 1;
  std::unique_ptr<svg::RendererInterface> sampleThumbnailRenderer_;
  svg::RendererInterface* sampleThumbnailRendererRoot_ = nullptr;
  std::optional<std::chrono::steady_clock::time_point> inlineIdleDeadline_;
  bool warmupPausedByBudget_ = false;
  std::function<void()> idlePoll_;
  std::function<bool()> idleHasWork_;
  std::function<bool()> idleWarmupStep_;
  /// Worker thread only: whether a render finished, which \ref idleWarmupStep_ waits for.
  bool renderedOnce_ = false;
  std::atomic<bool> idleWakeRequested_{false};

  struct IdleState {};
  struct RenderingState {
    /// Latest request waiting for the worker. Empty while the worker is
    /// actively rendering the request it already dequeued.
    std::optional<RenderRequest> pendingRequest;
  };
  struct CancellingState {};
  struct DoneState {
    /// Render result. Draining this transitions the worker state to idle.
    RenderResult result;
    /// UI poll attempts remaining before this staged result becomes visible.
    ///
    /// Replay tests use this to model delayed delivery.
    int presentationHoldPollsRemaining = 0;
  };
  struct ShutdownState {};
  using WorkerState =
      std::variant<IdleState, RenderingState, CancellingState, DoneState, ShutdownState>;

  [[nodiscard]] static bool workerStateBusy(const WorkerState& state);
  [[nodiscard]] static bool workerStateRenderInFlight(const WorkerState& state);

  WorkerState workerState_;
  /// Single low-priority slot. It remains independent from `WorkerState` so thumbnail work never
  /// makes `isBusy()` gate editor input or document mutation.
  std::optional<SampleThumbnailRenderRequest> pendingSampleThumbnail_;
  std::optional<SampleThumbnailRenderResult> sampleThumbnailResult_;
  bool sampleThumbnailActive_ = false;
  bool discardActiveSampleThumbnailResult_ = false;
  /// Renderer construction itself cannot poll the thumbnail cancellation token. Foreground work
  /// arriving in this window defers that signal until construction returns, avoiding a browser
  /// WebGPU cancellation handoff while preserving priority before thumbnail rendering starts.
  bool sampleThumbnailRendererCreationActive_ = false;
  bool cancelSampleThumbnailAfterRendererCreation_ = false;
  bool foregroundHandoffCountedForRendererCreation_ = false;
  SampleThumbnailRenderStats sampleThumbnailCounters_;
  svg::compositor::CancellationToken cancelSampleThumbnail_;
  /// Steady-clock nanoseconds timestamp of the first cancellation request for the active thumbnail
  /// iteration (`0` when not cancelled).
  std::atomic<std::int64_t> sampleThumbnailCancelRequestedNs_{0};
  std::atomic<std::chrono::milliseconds::rep> sampleThumbnailRenderDelayMsForTesting_{0};
  std::atomic<int> sampleThumbnailRendererCreationRequestForTesting_{0};
  std::atomic<std::chrono::milliseconds::rep> sampleThumbnailRendererCreationDelayMsForTesting_{0};
  /// Offscreen-only cache preparation left over after publishing a correct first document frame.
  /// It shares the worker but not `WorkerState`, so input can post a foreground render immediately;
  /// that request cancels this work at the compositor's existing safe points.
  bool pendingCompositorWarmup_ = false;
  bool compositorWarmupActive_ = false;
  /// A caller deferred document access while warmup owned the write guard, through
  /// \ref cancelInFlight or \ref isBusyWithIdleWake. Keep this independent
  /// from the cancellation token so a cancel arriving after warmup's final token poll still wakes
  /// the caller at the actual guard-release edge.
  bool compositorWarmupReleaseWakePending_ = false;
  svg::compositor::CancellationToken cancelCompositorWarmup_;
  /// Structural remaps retained by document generation until the worker has
  /// actually advanced the compositor to that generation. A request can be
  /// canceled before the worker consumes its remap; without this cache, the
  /// next request for the same replacement document would see an empty remap
  /// and fall back to `resetAllLayers(documentReplaced=true)`.
  std::unordered_map<std::uint64_t, std::unordered_map<Entity, Entity>> retainedStructuralRemaps_;
  /// Optional UI-thread wake-up hook, invoked by the worker when a
  /// render finishes. Set once at editor startup; owned by the
  /// installer. Held under `mutex_` so mutation vs. invocation races
  /// are impossible.
  std::function<void()> wakeCallback_;
  /// The `SVGDocument` this compositor is currently configured for. Stored by
  /// value - `SVGDocument` is a thin value-facade over a `std::shared_ptr<Registry>`
  /// (see `SVGDocumentHandle`), so copying is a refcount bump, not a deep copy
  /// of the document state. `nullopt` before the first render request; set to
  /// a copy of the request's document lease on the first iteration and any time the
  /// underlying document handle changes.
  ///
  /// Identity comparison uses `handle().get()` against the incoming request's
  /// document - two `SVGDocument` values wrapping the same `std::shared_ptr<
  /// Registry>` compare equal, which is the right "same document" semantic.
  std::optional<svg::SVGDocument> compositorDocument_;
  /// Declared after the retained document so reverse member destruction tears the controller down
  /// first while its referenced SVGDocument value is still alive.
  std::unique_ptr<svg::compositor::CompositorController> compositor_;
  svg::Renderer* compositorRenderer_ = nullptr;
  Entity compositorEntity_ = entt::null;
  /// Full set of explicit editor-promoted entities currently tracked by the worker compositor.
  std::vector<Entity> compositorEntities_;
  /// Kind under which `compositorEntity_` is currently promoted. Tracked
  /// alongside the entity so a Selection→ActiveDrag transition refreshes
  /// the hint in place instead of demote-then-re-promote (which would
  /// drop the layer's cached bitmap and tank fast-path engagement on the
  /// first drag move after a click).
  svg::compositor::InteractionHint compositorInteractionKind_ =
      svg::compositor::InteractionHint::Selection;
  /// Document generation at the time the compositor was last configured.
  /// Generation, not frame version, is the document-replacement signal that
  /// invalidates entity handles.
  std::uint64_t compositorDocumentGeneration_ = 0;

  /// Worker-owned identity for freshly captured full-canvas fallback payloads. Unlike document
  /// frame versions, this advances when zoom or pan captures different pixels without a DOM edit.
  /// It intentionally survives compositor resets and document replacement within this renderer.
  std::uint64_t fullCanvasPayloadGeneration_ = 0;

  struct PublishedCompositedTile {
    RenderResult::CompositedTile::Kind kind = RenderResult::CompositedTile::Kind::Segment;
    std::uint64_t generation = 0;
    Vector2i bitmapDims = Vector2i::Zero();
    Vector2i rasterCanvasSize = Vector2i::Zero();
  };

  /// Split-tile textures the UI has received from previous composited
  /// previews. The worker uses this to send metadata-only entries for
  /// unchanged tiles instead of copying and shipping full bitmaps on every
  /// selection / drag frame.
  std::unordered_map<std::string, PublishedCompositedTile> publishedCompositedTiles_;

  /// Update `publishedCompositedTiles_` after a result is actually handed
  /// to the UI thread.
  void notePublishedCompositedPreview(
      const std::optional<RenderResult::CompositedPreview>& compositedPreview);

  /// Fold one render attempt's backend device-health stats into
  /// `gpuWaitFailure_`, bumping its generation only when the outcome changes.
  /// Called from the worker thread; takes `mutex_`, so the caller must have
  /// released document access first.
  void noteGpuWaitOutcome(const svg::RendererReadbackStats& readbackStats);

  /// Counter of worker-side `resetAllLayers()` invocations. Document-generation
  /// changes and supported geometry-overlay state transitions increment it;
  /// ordinary frame-version changes do not.
  std::atomic<std::uint64_t> compositorResetCount_{0};

  /// Counter of worker-side `compositor_ = make_unique<...>(...)` reconstructs.
  /// Bumps once per session at first construction. Structural remaps should
  /// keep it there across drag-release-and-reparse cycles.
  std::atomic<std::uint64_t> compositorReconstructCount_{0};

  /// Cancellation token threaded into
  /// `CompositorController::renderFrame(viewport, token)`. The UI
  /// thread sets `cancelRender_` via `requestRender` when posting a
  /// new request while the worker is busy; the worker polls the
  /// token at coarse safe points and bails. Reset to non-cancelled
  /// at the start of every worker iteration so a fresh request
  /// doesn't inherit a stale cancel signal.
  svg::compositor::CancellationToken cancelRender_;

  /// Count of worker iterations that returned early due to
  /// cancellation. Exposed via `cancelledRenderCount()` so tests can
  /// pin the preemption behavior.
  std::atomic<std::uint64_t> cancelledRenderCount_{0};

  /// Most recent snapshot of the compositor's fast-path counters, copied
  /// under `mutex_` when the worker finishes each render. UI-thread reads
  /// this via `compositorFastPathCountersForTesting`. Mutable because we
  /// lock in a const method.
  svg::compositor::CompositorController::FastPathCounters lastFastPathCounters_;

  /// Most recent compositor render-cost split captured at the Done transition.
  svg::compositor::CompositorController::RenderFrameStats lastCompositorRenderFrameStats_;

  /// Worker device-health record; see `GpuWaitFailure`. Written by the worker
  /// and read by the UI thread, both under `mutex_`.
  GpuWaitFailure gpuWaitFailure_;

  /// Most recent per-layer diagnostic snapshot, captured under `mutex_`
  /// at every Done transition. UI-thread reads this via
  /// `compositorLayerInspectorRows()`. Empty before the first render.
  std::vector<svg::compositor::CompositorController::LayerInspectorRow> lastLayerInspectorRows_;

  /// Most recent per-segment diagnostic snapshot. Captured / read on
  /// the same code path as `lastLayerInspectorRows_`.
  std::vector<svg::compositor::CompositorController::SegmentInspectorRow> lastSegmentInspectorRows_;

  /// Most recent unified composite-tile snapshot (in paint order).
  std::vector<svg::compositor::CompositorController::CompositeTileSnapshot> lastCompositeTiles_;

  /// Most recent compositor state snapshot (active-hints count,
  /// split-path active flag, etc.). Captured under `mutex_` at the
  /// Done-transition site alongside the other snapshots.
  svg::compositor::CompositorController::StateSnapshot lastStateSnapshot_;

  /// Snapshot of the worker's `compositorEntity_` at the last Done
  /// transition. Surfaces the worker's view of "which entity is
  /// currently promoted" to the editor's diagnostic panel.
  Entity lastWorkerCompositorEntity_ = entt::null;

  /// Canvas size from the request's document lease at the last
  /// completed render. Diagnostic - compared against the
  /// compositor's `staticSegmentsCanvas_` to spot "document was
  /// re-sized but compositor hasn't caught up yet".
  Vector2i lastDocumentCanvasSize_ = Vector2i::Zero();

  /// Runtime kill-switch for tight-bounded segment rasterization. Pushed
  /// into `CompositorController` at the start of each worker iteration.
  /// Default-true matches `CompositorConfig::tightBoundedSegments`. See
  /// `setTightBoundedSegmentsEnabled`.
  std::atomic<bool> tightBoundedSegments_{true};

  /// Composited rendering mode requested by the UI thread. See
  /// `setCompositedRenderingMode`. Default `On` preserves the pre-setting
  /// behavior: full compositing.
  std::atomic<CompositedRenderingMode> compositedRenderingMode_{CompositedRenderingMode::On};

  /// Worker-thread-only: the mode the live compositor (or its absence) was
  /// built for. A mismatch against `compositedRenderingMode_` tears down or
  /// reconstructs the compositor at the start of the iteration.
  CompositedRenderingMode appliedCompositedRenderingMode_ = CompositedRenderingMode::On;

  /// Geode geometry debug overlay request from the UI thread. See
  /// `setGeometryDebugOverlayEnabled`. Default-off matches the
  /// renderer's default.
  std::atomic<bool> geometryDebugOverlay_{false};

  /// Whether completed renders should materialize developer inspector snapshots.
  std::atomic<bool> compositorDiagnosticsEnabled_{true};

  /// Worker-thread-only: the overlay state last applied to the root request
  /// renderer. Transitions trigger one retained-state reset; the enabled state
  /// additionally keeps every debug frame in flat full-document mode.
  bool appliedGeometryDebugOverlay_ = false;

  /// Replay/test-only fixed delay injected into each worker render attempt.
  std::atomic<std::chrono::milliseconds::rep> replayRenderDelayMsForTesting_{0};
  /// Replay/test-only: finish the injected delay even after a cancel request.
  std::atomic<bool> replayRenderDelayIgnoresCancellationForTesting_{false};
  /// Test-only pause before a worker consumes its submitted document.
  std::atomic<bool> replayDocumentAccessBlockedForTesting_{false};

  /// Replay/test-only number of poll attempts to hold each newly staged result.
  int replayResultHoldFramesForTesting_ = 0;

  /// Test-only: publish every render as though none of its compositor tiles had a payload.
  std::atomic<bool> withholdCompositorTilesForTesting_{false};

  /// Replay/test-only count of poll attempts that withheld a staged result.
  std::atomic<std::uint64_t> replayResultHoldPollCount_{0};
};

}  // namespace donner::editor
