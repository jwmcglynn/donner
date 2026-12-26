#pragma once
/// @file

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/Transform.h"
#include "donner/svg/compositor/ComplexityBucketer.h"
#include "donner/svg/compositor/CompositorLayer.h"
#include "donner/svg/compositor/LayerResolver.h"
#include "donner/svg/compositor/MandatoryHintDetector.h"
#include "donner/svg/compositor/ScopedCompositorHint.h"
#include "donner/svg/renderer/RendererInterface.h"

namespace donner::svg {
class SVGDocument;
}  // namespace donner::svg

namespace donner::svg::components {
class StyleResourceBudget;
}  // namespace donner::svg::components

namespace donner::svg::compositor {

/// Maximum number of compositor layers that can be simultaneously active.
inline constexpr int kMaxCompositorLayers = 32;

/// Bitmap payload policy for `CompositorController::snapshotTilesForUpload`.
enum class CompositorTileBitmapPayload : uint8_t {
  /// Include every available tile bitmap.
  All,
  /// Include only the active drag-target bitmap; keep non-drag tile metadata.
  DragTargetOnly,
  /// Include only static spans that are planned for immediate presentation.
  ImmediateOnly,
  /// Include immediate static spans plus the active drag-target bitmap.
  ImmediateAndDragTargetOnly,
  /// Include tile metadata only.
  MetadataOnly,
};

/// Presentation mode chosen for one non-promoted paint-order span.
enum class StaticSpanMode : uint8_t {
  /// Rasterize once into a cached compositor tile and reuse until dirty.
  CachedTile,
  /// Re-rasterize as a transient tile and do not publish metadata-only reuse.
  Immediate,
};

/// Outcome of the optional compositor pixel-identity diagnostic.
enum class PixelIdentityVerificationStatus : uint8_t {
  NotAttempted,           //!< Disabled or not reached by this render path.
  Compared,               //!< Complete, compatible captures passed the strict comparison.
  InconclusiveStyleWork,  //!< Style admission left either rendering incomplete.
  SnapshotUnavailable,    //!< A diagnostic renderer or compatible capture was unavailable.
};

/// Print a compositor pixel-verification outcome.
/// @param stream Output stream.
/// @param status Outcome to print.
inline std::ostream& operator<<(std::ostream& stream, PixelIdentityVerificationStatus status) {
  switch (status) {
    case PixelIdentityVerificationStatus::NotAttempted: return stream << "NotAttempted";
    case PixelIdentityVerificationStatus::Compared: return stream << "Compared";
    case PixelIdentityVerificationStatus::InconclusiveStyleWork:
      return stream << "InconclusiveStyleWork";
    case PixelIdentityVerificationStatus::SnapshotUnavailable:
      return stream << "SnapshotUnavailable";
  }
  return stream;
}

/// A single bitmap cache unit the compositor exposes for GPU upload -
/// either a static segment (non-promoted content between promoted
/// layers) or a promoted layer's own rasterization.
///
/// The caller (editor) holds a texture per tile keyed on `tileId`, and
/// only re-uploads to the GPU when `generation` advances. The
/// compositor composites these in paint-order (`paintOrderIndex`) on
/// the editor side.
struct CompositorTile {
  /// Stable id for this tile's slot in the compositor's cache
  /// topology. Segments are (0..N), layers are (1'<<31) | entityId so
  /// the two namespaces don't collide. Editor uses the tileId as the
  /// key in its GL texture cache - so as long as the compositor reuses
  /// the same tileId for a preserved bitmap, the editor keeps its
  /// texture.
  uint64_t tileId = 0;

  /// Monotonic version counter, bumped every time this tile's pixel
  /// content is re-rasterized. Editor uploads to GL only when the
  /// generation differs from the one it last uploaded for this tileId.
  /// On the first click-to-drag after page load, at most 3 tile
  /// generations advance - the split segment's two halves and the new
  /// drag-target layer - because every other segment / filter layer
  /// keeps its identity across the layer-set change.
  uint64_t generation = 0;

  /// Position in paint order among the full compositor output. Editor
  /// composites tiles by blitting in ascending `paintOrderIndex`.
  uint32_t paintOrderIndex = 0;

  /// Owned bitmap payload. Empty when the snapshot policy omits this tile's pixels or when the tile
  /// has no rendered content.
  RendererBitmap bitmap;
  /// Optional backend-owned GPU texture payload. Present when the renderer can expose this tile
  /// without CPU readback.
  std::shared_ptr<const RendererTextureSnapshot> textureSnapshot;
  /// Source bitmap dimensions, even when \ref bitmap is intentionally omitted.
  Vector2i bitmapDims = Vector2i::Zero();

  /// Non-null for a promoted layer tile: the promoted entity id. Null
  /// for a static segment tile.
  Entity layerEntity = entt::null;

  /// Canvas-space top-left where the tile's bitmap blits back, in
  /// canvas pixels at rasterize time. For segments this is
  /// `staticSegmentOffsets_[i]` (non-zero on the tight-bounded path);
  /// for layers this is `CompositorLayer::canvasOffset()` (non-zero for
  /// intrinsic-sized rasters). The editor's blit math is
  /// `Translate(canvasOffsetPx) * canvasFromBitmap`.
  Vector2d canvasOffsetPx = Vector2d::Zero();

  /// `canvasFromBitmap` transform the tile should be drawn with:
  /// maps the bitmap's local pixel grid into canvas pixels. Identity
  /// for segments and for non-drag layers; pure translation for the
  /// drag layer when the fast path has updated its offset.
  Transform2d canvasFromBitmap;

  /// True when this tile is the active drag-target layer. The editor
  /// uses this both for diagnostic highlighting and as the cue to
  /// route the live pre-commit DOM delta through `canvasFromBitmap`
  /// on the GPU side.
  bool isDragTarget = false;

  /// True when this segment or promoted layer should be presented as a transient
  /// immediate-mode tile instead of a persistent presentation texture.
  bool immediate = false;

  /// Deferred root opacity in `(0, 1]` applied when compositing this tile.
  double opacity = 1.0;
};

/// Cancellation handle for `CompositorController::renderFrame`. The token
/// wraps a single `std::atomic<bool>`; the compositor's per-layer /
/// per-segment rasterize loops poll `isCancelled()` at coarse safe points
/// (between `rasterizeLayer` / `rasterizeStaticSegment` calls, never
/// mid-rasterize) and bail early when set.
///
/// Cancellation is best-effort: a partially-rasterized frame leaves
/// the compositor's segment / layer dirty flags in their pre-rasterize
/// state, so the next `renderFrame` finishes the work without
/// duplicating it. The caller (worker) discards the (incomplete)
/// `takeSnapshot` result on cancel and restarts with the latest
/// `pendingRequest_`.
class CancellationToken {
public:
  CancellationToken() = default;
  /// Mark the token as cancelled. Safe to call from any thread.
  void cancel() { cancelled_.store(true, std::memory_order_release); }
  /// Clear the cancellation. The renderFrame caller calls this at the
  /// top of each new render request so the token doesn't carry over.
  void reset() { cancelled_.store(false, std::memory_order_release); }
  /// Polled by the compositor at coarse safe points.
  [[nodiscard]] bool isCancelled() const { return cancelled_.load(std::memory_order_acquire); }

private:
  std::atomic<bool> cancelled_{false};
};

/**
 * Walk the XML trees of @p oldDoc and @p newDoc in lockstep and build a
 * remap from old-registry entity ids → new-registry entity ids, suitable
 * for `CompositorController::remapAfterStructuralReplace`. Returns an
 * empty map if the two trees are not structurally equivalent - defined
 * as: same preorder walk, same element tag name at every step, and same
 * `id` attribute at every step (or neither has one). Attribute values
 * other than `id` are allowed to differ - the drag-end writeback case
 * changes `transform` values, not tree shape.
 *
 * The returned map covers every element visited in the walk. The caller
 * is responsible for handing it to `remapAfterStructuralReplace` on the
 * compositor that was previously tracking @p oldDoc's entity space.
 */
[[nodiscard]] std::unordered_map<Entity, Entity> BuildStructuralEntityRemap(
    const SVGDocument& oldDoc, const SVGDocument& newDoc);

/// Admission threshold on retained compositor pixels, CPU bitmaps and GPU
/// textures together, in bytes: the renderer's per-frame surface budget.
///
/// A frame that rebuilds every tile (the first frame, and any change of canvas
/// size or surface transform, such as a zoom step) charges each tile it
/// rasterizes and its own frame target against
/// `RendererSurfaceBudget::kMaximumBytes`. Tiles retained from earlier frames
/// are not charged again, so the retained total approximates what the next
/// rebuild must fit. Bounding new interaction-layer admission by what one full
/// rebuild can allocate keeps both native and browser sessions from admitting
/// promotions onto a tile set whose next rebuild already cannot fit that budget.
inline constexpr size_t kMaxCompositorMemoryBytes = RendererSurfaceBudget::kMaximumBytes;

/// Admission threshold on retained compositor pixels in the browser build, in
/// bytes: the renderer's per-frame surface budget.
///
/// Matches `kMaxCompositorMemoryBytes`: a full tile rebuild charges every
/// rasterized tile and its frame target against
/// `RendererSurfaceBudget::kMaximumBytes`. When a rebuild does not fit, the
/// remaining tiles are rasterized in the following frame, and a tile refused
/// twice at the same canvas size is drawn directly until the canvas size
/// changes. WebGPU reports no memory budget, the browser runtime does not
/// observe an out-of-memory texture allocation, and once a device is lost the
/// runtime refuses further work, so the browser likewise does not add an
/// interaction layer to a tile set whose rebuild already cannot fit that budget.
inline constexpr size_t kBrowserCompositorMemoryBytes = RendererSurfaceBudget::kMaximumBytes;

/// Threshold on all retained compositor pixels, CPU bitmaps and GPU textures
/// together, for admitting a new interaction promotion.
///
/// Both native and browser builds bound new interaction-layer admission by
/// `RendererSurfaceBudget::kMaximumBytes`, because a full tile rebuild (first
/// frame, canvas resize, zoom step) charges every rasterized tile plus the
/// frame target against that per-frame surface budget.
/// `CompositorController::promoteEntity` refuses to promote an entity that
/// holds no interaction hint yet once the retained total, plus one surface the
/// size of the most recent frame's canvas, has reached this value. That
/// surface stands for the frame target, which every frame that composes the
/// main renderer charges beside the tiles it rasterizes. The canvas of the frame that follows the
/// request can differ from the most recent one. It is not a cap on retained pixels: an entity that
/// already holds a hint is refreshed without the comparison, mandatory filter, mask and isolated
/// layers and static segments are not gated by it, and nothing is evicted to meet it.
/// `CompositorConfig::retainedMemoryBudgetBytes` replaces it for one controller.
[[nodiscard]] size_t EffectiveCompositorMemoryBudget();

/// Threshold on the retained compositor pixels that are held in CPU bitmaps,
/// for admitting a new interaction promotion. It gates the same requests as
/// \ref EffectiveCompositorMemoryBudget.
///
/// On wasm the linear memory is small and FIXED (growth is fatal on every
/// browser engine, so the build links with equal initial and maximum
/// memory), and a threshold larger than the whole address space means
/// admission can never refuse: full-canvas CPU payloads accrue across zoom
/// size-commit epochs until the module aborts. CPU bitmaps are therefore
/// bounded to a third of the actual heap there. GPU textures do not live in
/// that heap, so they count only against \ref EffectiveCompositorMemoryBudget.
/// Native keeps the constant.
///
/// NOTE the measured caveat: refusing promotion is not free - an unpromoted
/// heavy subtree re-rasterizes full-document per frame, which can cost MORE
/// transient memory than the retained tile (a blind 96MB budget made storms
/// OOM sooner). This bound therefore stays generous (heap/3, not heap/10);
/// right-sizing below that requires measuring the demotion fallback path.
[[nodiscard]] size_t EffectiveCompositorHeapBitmapBudget();

/**
 * Runtime feature gates for `CompositorController`.
 *
 * Each field toggles an independent auto-promotion source. The primary
 * kill-switch - "don't use the compositor at all" - is a linkage / construction
 * decision: a consumer that doesn't want compositing simply doesn't instantiate
 * a `CompositorController`. These gates only affect what *hint sources* run
 * inside a live compositor.
 *
 * Default-constructed config has all features enabled. Mandatory hints
 * (opacity < 1, filter, mask, blend-mode, isolation) are always detected and
 * cannot be turned off entirely - but `mandatoryHintScope` can narrow which
 * signals publish hints. Narrowing never changes pixels: an unhinted signal
 * renders through the driver's inline isolation path (the same path entities
 * under compositing-breaking ancestors already take); it only trades retained
 * layer caching for per-frame re-render cost.
 */
struct CompositorConfig {
  /// Editor-published `InteractionHint` hints promote the selected / dragged
  /// entity to its own layer. When false, the editor falls back to the
  /// explicit `promoteEntity` escape hatch.
  bool autoPromoteInteractions = true;

  /// Animation-system-published hints promote animated subtrees so per-tick
  /// cost stays O(animated subtree). When false, animations re-render the
  /// whole document per tick; selection / drag compositing is unaffected.
  bool autoPromoteAnimations = true;

  /// Which mandatory-compositing signals `MandatoryHintDetector` publishes
  /// hints for. `FilterOnly` is the editor's "filter-only" composited
  /// rendering mode: filters (the expensive re-render case) keep their cached
  /// isolated layers while opacity groups, blend modes, and masks render
  /// inline every frame. Fixed at construction - changing it means
  /// reconstructing the controller.
  MandatoryHintScope mandatoryHintScope = MandatoryHintScope::All;

  /// `ComplexityBucketer` pre-splits the document into a small number of
  /// layers at load / structural rebuild to reduce click-to-first-drag-update
  /// latency. When false, the root layer stays monolithic.
  bool complexityBucketing = true;

  /// When true, optionally compare the composition with an independent offscreen full-document
  /// render using the same style-work limits. Only complete, compatible captures are compared;
  /// incomplete style work and unavailable snapshots have explicit outcomes in RenderFrameStats.
  /// Complete pixel mismatches still fire UTILS_RELEASE_ASSERT. The diagnostic can consume up to
  /// twice the normal style allowance, with at most two diagnostic snapshots; it does not promise
  /// a bound of twice the CPU, GPU, or memory cost. Intended for CI and compositor-debug runs.
  /// Cancellation is sampled around drawing/capture/comparison; an operation already running
  /// is not preempted, and the style allowance does not provide a time guarantee.
  /// This option controls the in-compositor pixel-identity verification pass.
  /// Default is false.
  bool verifyPixelIdentity = false;

  /// When true, `rasterizeDirtyStaticSegments` calls
  /// `RendererDriver::computeEntityRangeBounds` and sizes each segment's
  /// offscreen bitmap to the tight canvas-space rectangle its contents
  /// paint into (with a 1-px AA padding + 75% coverage cutoff). When
  /// false, every segment rasterizes full-canvas - slower and more
  /// memory, but bypasses every code path added for tight bounds,
  /// which is the bisection fast-path for any visual regression
  /// suspected to originate in tight-bounded rasterization.
  ///
  /// Flipping the field at runtime (via
  /// `CompositorController::setTightBoundedSegmentsEnabled`) marks all
  /// cached segments dirty so the next frame re-rasterizes under the
  /// new policy.
  bool tightBoundedSegments = true;

  /// Allow cheap static spans to be presented as immediate geometry and re-rasterized on every
  /// compositor update. Backends with high per-draw submission overhead, notably browser WebGPU,
  /// disable this so a span is rasterized once and then reused as a cached tile.
  bool immediateStaticSpans = true;

  /// Admission threshold on all retained compositor pixels, in bytes. Unset uses
  /// `EffectiveCompositorMemoryBudget()`.
  std::optional<size_t> retainedMemoryBudgetBytes;

  /// Admission threshold on retained pixels held in CPU bitmaps, in bytes. Unset uses
  /// `EffectiveCompositorHeapBitmapBudget()`.
  std::optional<size_t> heapBitmapBudgetBytes;

  /// When true, a static segment that the deterministic cost heuristic would
  /// cache may additionally be promoted to an immediate (re-rasterized every
  /// frame) span when its *measured* rasterize time fits the per-frame
  /// immediate budget. This promotion is wall-clock-dependent: on a slow or
  /// heavily-shared host a span can be immediate on one frame and demote to a
  /// cached tile on the next as its measured time crosses the budget. That is
  /// correct adaptive behavior for the interactive editor, but it makes the
  /// immediate-vs-cached tile partition non-deterministic across hosts.
  /// Deterministic tests that assert on that partition set this false so only
  /// the (host-independent) cost heuristic classifies spans. Default on.
  bool dynamicImmediateStaticSpans = true;

  /// Return the first correct full-document draw before rasterizing retained layer and segment
  /// caches. The owner must call `warmPendingFirstFrameCaches` from a later, cancellable idle task.
  /// This keeps cache preparation off the click-to-present critical path without abandoning the
  /// prewarm that makes the first drag responsive.
  bool deferFirstFrameWarmup = false;

  /// Invoked between tile rasterizations (the same coarse safe points where
  /// `isCancelled()` is polled). Owners whose event delivery requires the
  /// rendering thread to periodically service its event loop install a
  /// bounded yield here: the browser worker's canvas-size commits and WebGPU
  /// callbacks arrive as worker events, and a multi-tile rasterize pass with
  /// pooled offscreen renderers otherwise never yields mid-pass. The callback
  /// must be cheap and reentrancy-safe with respect to compositor state: it
  /// may deliver a cancellation (observed at the next `isCancelled()` poll)
  /// but must not call back into this controller. Empty means no yield.
  std::function<void()> yieldBetweenTiles;

  /// Test-only observation made at damage traversal cancellation polls.
  /// @param geometryDraws Draws recorded in the current damage frame so far.
  std::function<void(std::uint64_t geometryDraws)> damageCancellationHookForTesting;
};

/**
 * Controls compositor layer promotion/demotion and orchestrates composited rendering.
 *
 * The compositor splits the document into layers: one root layer (everything not promoted) and
 * zero or more promoted layers (one per promoted entity subtree). The DOM is the sole source of
 * truth for entity position: during a drag, callers mutate the entity's transform directly
 * (`element.setTransform(...)`) and the compositor's fast path diffs the new absolute transform
 * against the cached bitmap's rasterize-time transform. When the delta is a pure translation, the
 * bitmap is reused and only the internal compose offset updates - no re-rasterization.
 *
 * Usage:
 * ```cpp
 * CompositorController compositor(document, renderer);
 *
 * // Promote drag target
 * compositor.promoteEntity(dragTarget);
 *
 * // During drag - mutate the DOM; the compositor tracks the delta internally.
 * dragElement.setTransform(Transform2d::Translate(dx, dy));
 * compositor.renderFrame(viewport);
 *
 * // When drag ends
 * compositor.demoteEntity(dragTarget);
 * ```
 */
class CompositorController {
public:
  /// Result of requesting an editor-facing compositor presentation plan.
  struct PromoteResult {
    /// Outcome of a request to promote an entity into a compositor layer.
    enum class Code : uint8_t {
      /// The requested entity owns a promoted compositor layer.
      PromotedLayer,
      /// The request is valid but cannot be extracted from its owning compositor tiles.
      OwningTilesRequired,
      /// The requested entity is not a live SVG element in the document.
      InvalidEntity,
      /// The compositor cannot add another layer without exceeding the layer limit.
      LayerLimit,
      /// The promotion was refused for memory: retained pixels plus one canvas-sized frame target
      /// (two while a slot is drawn directly and the editor presents the composed frame in place
      /// of its tiles) reached the total threshold;
      /// retained CPU bitmaps reached the heap bitmap threshold; the entity's complete interaction
      /// tile exceeds the largest tile the compositor admits; or the request repeats, at the same
      /// raster size and surface transform, one that was refused because its complete tile was
      /// oversized or dropped after a texture allocation failure while it held an exclusive layer.
      MemoryLimit,
      /// A descendant is already promoted, so this entity was not promoted.
      DescendantPromoted,
    };

    static constexpr Code PromotedLayer = Code::PromotedLayer;  ///< Entity owns a promoted layer.
    static constexpr Code OwningTilesRequired =
        Code::OwningTilesRequired;  ///< Valid request that must remain in owning tiles.
    static constexpr Code InvalidEntity =
        Code::InvalidEntity;                                ///< Entity is not a live SVG element.
    static constexpr Code LayerLimit = Code::LayerLimit;    ///< Layer count limit was reached.
    static constexpr Code MemoryLimit = Code::MemoryLimit;  ///< Memory limit was reached.
    static constexpr Code DescendantPromoted =
        Code::DescendantPromoted;  ///< A descendant already owns a promoted layer.

    /// Prints the name of \p value.
    friend std::ostream& operator<<(std::ostream& stream, Code value) {
      switch (value) {
        case Code::PromotedLayer: return stream << "PromotedLayer";
        case Code::OwningTilesRequired: return stream << "OwningTilesRequired";
        case Code::InvalidEntity: return stream << "InvalidEntity";
        case Code::LayerLimit: return stream << "LayerLimit";
        case Code::MemoryLimit: return stream << "MemoryLimit";
        case Code::DescendantPromoted: return stream << "DescendantPromoted";
      }
      return stream << "Code(" << static_cast<int>(value) << ")";
    }

    /// Prints the name of the result's code.
    friend std::ostream& operator<<(std::ostream& stream, const PromoteResult& result) {
      return stream << result.code;
    }

    /// Result code for this promotion request.
    Code code = Code::PromotedLayer;

    /// Whether the entity owns a promoted layer.
    [[nodiscard]] bool promotedLayer() const { return code == Code::PromotedLayer; }
    /// Whether the entity must remain inside its compositor-owned tiles.
    [[nodiscard]] bool owningTilesRequired() const { return code == Code::OwningTilesRequired; }
    /// True only when the entity owns a promoted layer.
    [[nodiscard]] operator bool() const { return promotedLayer(); }

    /// Compare a promotion result with a result code.
    /// @param result Promotion result to inspect.
    /// @param code Code to compare against.
    friend bool operator==(PromoteResult result, Code code) { return result.code == code; }
    /// Compare a result code with a promotion result.
    /// @param code Code to compare against.
    /// @param result Promotion result to inspect.
    friend bool operator==(Code code, PromoteResult result) { return result.code == code; }
  };

  /**
   * Construct a compositor controller.
   *
   * @param document The SVG document to composite.
   * @param renderer The renderer backend to use for rasterization and composition.
   * @param config Runtime feature gates. Default-constructed enables everything.
   * @param styleWork Optional internal allowance; never share it across concurrent owners.
   */
  CompositorController(SVGDocument& document, RendererInterface& renderer,
                       CompositorConfig config = {},
                       std::shared_ptr<components::StyleResourceBudget> styleWork = nullptr);

  /// Returns the runtime config this controller was constructed with.
  [[nodiscard]] const CompositorConfig& config() const { return config_; }

  /// Destructor.
  ~CompositorController();

  // Non-copyable, movable.
  CompositorController(const CompositorController&) = delete;
  CompositorController& operator=(const CompositorController&) = delete;
  /// Transfer the controller's layer and cached presentation state.
  CompositorController(CompositorController&&) noexcept;
  /// Replace this controller's state with another controller's state.
  /// @param other Controller whose state is transferred.
  CompositorController& operator=(CompositorController&& other) noexcept;

  /**
   * Promote an entity to its own compositor layer.
   *
   * The entity and its subtree will be rasterized into a separate bitmap. During composition,
   * the layer bitmap is blitted with its composition transform, avoiding re-rasterization of
   * the rest of the scene.
   *
   * Under `CompositorConfig::autoPromoteInteractions` (default on), this publishes an
   * `Interaction` hint tagged with @p interactionKind. When the gate is off it falls back
   * to an `Explicit` hint, ignoring @p interactionKind.
   *
   * A new promotion is admitted against the retained pixels, canvas size and content scale of the
   * most recent frame. A later frame with a larger canvas or a larger content scale (a zoom in)
   * than that raster withdraws the promotion before rasterizing anything, because the retained
   * total of a smaller raster does not bound what the larger one allocates: \ref isPromoted
   * reports false afterwards, and the caller requests the promotion again so it is admitted
   * against the larger raster's tiles. A frame at the same or a smaller raster, such as a
   * low-resolution overview, keeps it.
   *
   * @param entity The entity to promote.
   * @param interactionKind Semantic kind for the Interaction hint. Use `Selection` for
   *   selection-driven pre-warm (no drag in progress) and `ActiveDrag` for an active
   *   user drag. Defaults to `ActiveDrag` for callers that only use this API during drag.
   * @return Promotion result. Valid renderable descendants under a compositing ancestor return
   *   \ref PromoteResult::OwningTilesRequired so callers keep them inside the compositor's
   *   existing paint-order tiles instead of treating the request as a hard failure. The same result
   *   defers promotion while a full render-tree or style rebuild is pending; call renderFrame() and
   *   retry after preparation completes. It is also returned for content whose complete extent
   *   `RendererDriver::computeEntityRangeBounds` does not model (text, marker geometry, images and
   *   external `<use>` content, unless a filter region bounds them): an interaction layer must
   *   hold the entity's complete raster, so such content is drawn and moved from its owning tiles
   *   instead.
   */
  PromoteResult promoteEntity(Entity entity,
                              InteractionHint interactionKind = InteractionHint::ActiveDrag);

  /**
   * Demote a previously promoted entity back to the root layer.
   *
   * The entity's explicit compositor hint is removed, its computed layer assignment is updated,
   * and the layer is destroyed. The root layer is marked dirty to include the demoted entity on
   * the next render.
   *
   * @param entity The entity to demote. No-op if not currently promoted.
   */
  void demoteEntity(Entity entity);

  /**
   * Returns true if the given entity is currently promoted to its own layer.
   *
   * @param entity The entity to check.
   */
  [[nodiscard]] bool isPromoted(Entity entity) const;

  /// True when every requested entity is represented by one of the current request's interaction
  /// layer roots, directly or through a DOM ancestor.
  [[nodiscard]] bool interactionLayersCover(const std::vector<Entity>& interactionLayerRoots,
                                            const std::vector<Entity>& entities) const;

  /**
   * Mark an already-promoted layer dirty so the next \ref renderFrame re-rasterizes it.
   *
   * This is a targeted editor handoff for affine drag recaptures: the compositor still keeps
   * transform-only drag frames on the cheap compose-offset path by default, but the editor can ask
   * for a fresh bitmap when the presented scale has drifted far enough that the cached pixels would
   * become blurry.
   *
   * @param entity Promoted layer root to refresh. No-op when @p entity has no promoted layer.
   */
  void markPromotedLayerDirty(Entity entity);

  /**
   * Returns the current bitmap-compose offset for a promoted entity's layer, or identity if the
   * entity is not promoted or has no cached bitmap.
   *
   * The compose offset is the delta between the cached bitmap's rasterize-time world transform
   * and the entity's current absolute world transform. Callers who draw the promoted layer's
   * bitmap independently (e.g. the editor's split-layer display path) must apply this offset so
   * the bitmap aligns with the bg/fg render the compositor just produced.
   *
   * @param entity The entity to query.
   */
  [[nodiscard]] Transform2d layerComposeOffset(Entity entity) const;

  /**
   * Prepare and render a composited frame.
   *
   * This method:
   * 1. Prepares the document (computes styles, layout, render tree) if needed.
   * 2. Checks dirty flags on promoted entities and marks their layers dirty.
   * 3. Re-rasterizes dirty layers via `createOffscreenInstance()` + `drawEntityRange()`.
   * 4. Rasterizes the root layer (everything not in a promoted layer).
   * 5. Composes all layers in paint order via `drawImage()`.
   *
   * @param viewport The viewport for the render pass.
   */
  void renderFrame(const RenderViewport& viewport);

  /**
   * Prepare and render a composited frame into @p viewport after applying
   * @p surfaceFromCanvas to canvas-space content.
   *
   * @param viewport The output viewport for the render pass.
   * @param surfaceFromCanvas Transform from document canvas coordinates to the output surface.
   */
  void renderFrame(const RenderViewport& viewport, const Transform2d& surfaceFromCanvas);

  /// Cancellable variant. The @p token is polled
  /// at coarse safe points (between `rasterizeLayer` / segment
  /// rasterize calls) and `renderFrame` returns early when set. The
  /// compositor's internal dirty flags are left intact for the work
  /// the early return skipped, so the next `renderFrame` picks up
  /// without re-doing already-rasterized layers / segments.
  ///
  /// Returns true on full completion, false on early cancellation.
  /// The non-token overload above delegates with a no-op token.
  bool renderFrame(const RenderViewport& viewport, CancellationToken& token);

  /// Cancellable variant of the camera-transform render path.
  bool renderFrame(const RenderViewport& viewport, CancellationToken& token,
                   const Transform2d& surfaceFromCanvas);

  /// True when the first correct frame has been drawn but its retained caches still need warming.
  [[nodiscard]] bool hasPendingFirstFrameWarmup() const { return firstFrameWarmupPending_; }

  /// Warm retained layer and segment caches for the already-presented first frame.
  ///
  /// This never writes the main render target. It is intended for a later low-priority worker turn
  /// and leaves unfinished cache work pending when cancelled by interactive rendering.
  /// Each admitted invocation has one fresh style-work allowance shared by all its tiles.
  [[nodiscard]] bool warmPendingFirstFrameCaches(CancellationToken& token);

  /**
   * Returns the number of currently active layers (excluding the root layer).
   */
  [[nodiscard]] size_t layerCount() const;

  /**
   * Returns the memory held by retained compositor pixels, in bytes: the CPU bitmaps and GPU
   * textures of cached static segments and of layers. Pieces held for a masked-child drag count as
   * layer textures.
   */
  [[nodiscard]] size_t totalBitmapMemory() const;

  /// Admission threshold on \ref totalBitmapMemory for a new interaction promotion: the
  /// configured override, or `EffectiveCompositorMemoryBudget()`.
  [[nodiscard]] size_t retainedMemoryBudgetBytes() const;

  /// Admission threshold on the CPU-bitmap share of \ref totalBitmapMemory for a new interaction
  /// promotion: the configured override, or `EffectiveCompositorHeapBitmapBudget()`.
  [[nodiscard]] size_t heapBitmapBudgetBytes() const;

  /// Split of \ref totalBitmapMemory by what holds the pixels. The four kinds
  /// are evicted by different rules, so a single total cannot say which rule is
  /// the one letting memory grow.
  struct BitmapMemoryBreakdown {
    /// CPU pixel buffers for cached static segments.
    size_t segmentBitmapBytes = 0;
    /// GPU textures for cached static segments.
    size_t segmentTextureBytes = 0;
    /// CPU pixel buffers for promoted layers.
    size_t layerBitmapBytes = 0;
    /// GPU textures for promoted layers.
    size_t layerTextureBytes = 0;
    /// Cached static segments holding either a bitmap or a texture.
    size_t segmentCount = 0;
    /// Promoted layers holding either a bitmap or a texture.
    size_t layerCount = 0;
  };

  /**
   * Returns \ref totalBitmapMemory split by holder. Observational only: it
   * never reads a GPU texture back to the CPU.
   */
  [[nodiscard]] BitmapMemoryBreakdown bitmapMemoryBreakdown() const;

  /**
   * Returns a reference to the underlying SVG document.
   */
  [[nodiscard]] SVGDocument& document() const { return document_.get(); }

  /**
   * Returns the fallback reasons for a promoted entity, or FallbackReason::None if not promoted.
   *
   * @param entity The entity to query.
   */
  [[nodiscard]] FallbackReason fallbackReasonsOf(Entity entity) const;

  /// Returns true when the compositor has cached a split underlay/overlay pair for drag preview.
  [[nodiscard]] bool hasSplitStaticLayers() const;

  /// Cached bitmap for the promoted entity, or an empty bitmap if unavailable.
  [[nodiscard]] const RendererBitmap& layerBitmapOf(Entity entity) const;

  /// Canvas-space top-left of the entity's cached layer bitmap. `Zero()`
  /// when the entity is not promoted, when its layer hasn't rasterized
  /// yet, or when the layer fell back to canvas-size rasterization.
  /// The editor's `CompositedPreview` consumer
  /// blits the promoted texture at this offset (converted to doc
  /// units) plus the per-frame DOM drag delta.
  [[nodiscard]] Vector2d layerCanvasOffsetOf(Entity entity) const;

  /// Diagnostic counters for the translation-only fast path. Tests read
  /// these to assert that a drag is taking the fast path every frame,
  /// not falling through to `prepareDocumentForRendering`.
  struct FastPathCounters {
    /// Incremented every frame that takes the fast path and successfully
    /// handled every dirty entity via a compose-transform update.
    uint64_t fastPathFrames = 0;
    /// Incremented every frame whose dirty-entity set disqualified the
    /// fast path (transform+other flags, subtree with non-translation
    /// delta, missing layer, etc.) and fell through to the slow path.
    uint64_t slowPathFramesWithDirty = 0;
    /// Incremented every frame where the fast-path eligibility check
    /// wasn't reached because no entities were dirty (e.g. page-load,
    /// selection-change-only frames).
    uint64_t noDirtyFrames = 0;
    /// Number of times segment topology/state vectors were rebuilt. Stable
    /// frames must preserve these vectors in place instead of reallocating them.
    uint64_t segmentResyncRebuilds = 0;
    /// Number of full document paint-order snapshots taken while planning dirty
    /// static segments. Clean frames should not walk paint order at all.
    uint64_t paintOrderSnapshots = 0;
  };
  /// Diagnostic counters for compositor fast paths, exposed to tests.
  [[nodiscard]] const FastPathCounters& fastPathCountersForTesting() const {
    return fastPathCounters_;
  }

  /// Max side length (in pixels) of the thumbnail bitmap synthesized into
  /// each `LayerInspectorRow::thumbnailPixels`. The downsample preserves
  /// aspect ratio, so the smaller side is `round(otherSide * shortSide /
  /// longSide)`. 64 px keeps the memory cost trivial (16 KiB / layer max)
  /// while staying legible at the editor's right-pane width.
  static constexpr int kLayerThumbnailMaxSide = 64;

  /// Whether diagnostic snapshots should synthesize CPU thumbnails.
  enum class SnapshotThumbnails : uint8_t {
    Include,
    Omit,
  };

  /// One row of diagnostic state per active compositor layer, intended
  /// for the editor's read-only layer-inspector panel. Cheap to build,
  /// cheap to copy: a few ints and one short
  /// string per layer.
  struct LayerInspectorRow {
    /// Layer's stable numeric id (`CompositorLayer::id`).
    uint32_t layerId = 0;
    /// Root entity of the promoted subtree.
    Entity entity = entt::null;
    /// Pixel size of the layer's cached bitmap. `Vector2i::Zero()` when
    /// the layer has not yet been rasterized (`hasValidBitmap` false).
    Vector2i bitmapSize = Vector2i::Zero();
    /// Monotonic generation counter from `CompositorLayer::generation`.
    uint64_t generation = 0;
    /// Cumulative rasterize count from `CompositorLayer::rasterizeCount`.
    uint32_t rasterizeCount = 0;
    /// Wall-clock duration of the most recent rasterize, in ms.
    double lastRasterizeMs = 0.0;
    /// Whether this layer is currently flagged dirty (a rasterize is
    /// pending on the next `renderFrame` call).
    bool dirty = false;
    /// Whether the layer has a valid cached bitmap.
    bool hasValidBitmap = false;
    /// Raw fallback flags (handy for tests; the panel renders
    /// `fallbackReasonsText` for display).
    FallbackReason fallbackReasons = FallbackReason::None;
    /// Pre-formatted fallback flag list (e.g. `"Filter | IsolatedLayer"`).
    std::string fallbackReasonsText;
    /// Canvas-space top-left position where this layer's bitmap blits
    /// back. `Vector2d::Zero()` for canvas-sized layers; non-zero for
    /// intrinsic-sized layers.
    Vector2d canvasOffset = Vector2d::Zero();
    /// Pixel dimensions of the downsampled thumbnail. `Vector2i::Zero()`
    /// when the layer has no valid bitmap. Otherwise the longer side is
    /// `kLayerThumbnailMaxSide` and the shorter side preserves aspect.
    Vector2i thumbnailDims = Vector2i::Zero();
    /// RGBA8 thumbnail pixels, tightly packed (`thumbnailDims.x * 4` row
    /// stride), suitable for direct upload via `glTexImage2D`. Empty when
    /// the layer has no valid bitmap.
    std::vector<uint8_t> thumbnailPixels;
  };

  /// Build a per-layer snapshot of compositor state for the layer-
  /// inspector panel. Safe to call from the renderer worker thread when
  /// the compositor isn't mid-render (the editor calls it at the same
  /// Done-transition point as `fastPathCountersForTesting`). Allocates a
  /// `vector` and one short string per layer - fine for diagnostics, not
  /// hot-path-grade.
  [[nodiscard]] std::vector<LayerInspectorRow> snapshotLayerInspectorRows(
      SnapshotThumbnails thumbnails = SnapshotThumbnails::Include) const;

  /// One row of diagnostic state per static segment (the non-promoted
  /// content between promoted layers, plus the pre-first and post-last
  /// slots). Sized N+1 where N is `layerCount()`.
  struct SegmentInspectorRow {
    /// Slot index (0..N inclusive). Segment 0 is the pre-first-layer
    /// content; segment N is the post-last-layer content.
    size_t slotIndex = 0;
    /// Pixel dimensions of the cached segment bitmap. `Vector2i::Zero()`
    /// when the slot has no bitmap yet.
    Vector2i bitmapSize = Vector2i::Zero();
    /// Canvas-space top-left offset where this segment's bitmap blits
    /// back (non-zero only on the tight-bounded path).
    Vector2d canvasOffset = Vector2d::Zero();
    /// Monotonic per-slot generation counter.
    uint64_t generation = 0;
    /// Wall-clock duration of the most recent rasterize, in ms. Zero
    /// when this slot has never been rasterized in the current session.
    double lastRasterizeMs = 0.0;
    /// Whether this slot is currently flagged dirty (a rasterize is
    /// pending on the next `renderFrame` call).
    bool dirty = false;
    /// Whether the slot has a non-empty cached bitmap.
    bool hasValidBitmap = false;
  };

  /// Snapshot per-segment diagnostic state. Mirrors the per-layer
  /// snapshot but covers the static-segment cache, which dominates the
  /// per-frame rasterize cost on documents like the splash. Same
  /// invocation rules as `snapshotLayerInspectorRows`.
  [[nodiscard]] std::vector<SegmentInspectorRow> snapshotSegmentInspectorRows() const;

  /// Conservative draw-cost plan for one static segment slot.
  struct StaticSpanPlan {
    /// Slot index in the static segment array.
    size_t slotIndex = 0;
    /// Presentation mode selected for this span.
    StaticSpanMode mode = StaticSpanMode::CachedTile;
    /// First render instance covered by the span, or null for an empty slot.
    Entity firstEntity = entt::null;
    /// Last render instance covered by the span, or null for an empty slot.
    Entity lastEntity = entt::null;
    /// Snapped canvas-space bounds used for immediate eligibility.
    Box2d boundsCanvas;
    /// Estimated number of direct geometry draws in the span.
    int estimatedDrawOps = 0;
    /// Estimated number of path verbs across direct geometry draws.
    int estimatedPathVerbs = 0;
    /// True when the span fills with a gradient, whose rasterize cost scales with
    /// covered area; feeds the area term of `estimatedRasterizeMs`.
    bool estimatedUsesAreaCostlyPaint = false;
    /// True when the span uses effects or resources that force cached-tile presentation.
    bool hasExpensiveEffect = false;
    /// True when the span has a visible, bounded contribution to the canvas.
    bool visible = false;
    /// True when the latest allocation at `budgetCanvasSize` was the first rejection of a
    /// frame's surface budget: one strike toward giving up on retained presentation, not proof
    /// that the span alone exceeds the budget.
    bool budgetRejected = false;
    /// True when two consecutive first-of-frame rejections at `budgetCanvasSize` switched the
    /// span to immediate presentation: retries stop and the content stays visible until the
    /// canvas size changes.
    bool budgetImmediate = false;
    /// Canvas size at which `budgetRejected` and `budgetImmediate` were observed.
    Vector2i budgetCanvasSize = Vector2i::Zero();
    /// Estimated presentation texture bytes retained by a cached tile.
    uint64_t estimatedRetainedBytes = 0;
    /// Relative redraw cost from tight area and geometry complexity.
    double estimatedRedrawCost = 0.0;
    /// Relative fixed/cache memory cost avoided by immediate presentation.
    double estimatedCacheOverheadCost = 0.0;
    /// Raster time from the most recent span render. Telemetry only - recorded
    /// so the geometry cost model behind `estimatedRasterizeMs` can be
    /// recalibrated against real timings. NOT used in the immediate decision.
    double measuredRasterizeMs = 0.0;
    /// Deterministic geometry estimate (ms) of this span's re-rasterize cost.
    /// Drives the immediate-vs-cached decision in place of `measuredRasterizeMs`
    /// so the choice is timing-independent. See `EstimateStaticSpanRasterizeMs`.
    double estimatedRasterizeMs = 0.0;
    /// Total dynamic immediate-span frame budget for 120 Hz interaction.
    double immediateBudgetMs = 0.0;
    /// Budget charged by this span when it is immediate.
    double immediateBudgetChargeMs = 0.0;
    /// True when the static cost heuristic chose immediate presentation.
    bool staticHeuristicImmediate = false;
    /// True when timing expanded the span into immediate presentation.
    bool dynamicHeuristicImmediate = false;
    /// True when the span was dynamically immediate last frame but this render exceeded budget, so
    /// the freshly-rendered payload is retained as a cached tile instead of staying immediate.
    bool demotedDynamicImmediate = false;
    /// Human-readable first/last element range covered by this span.
    std::string spanRangeLabel;
  };

  /// Snapshot the most recent static span plans. Test-only diagnostics.
  [[nodiscard]] std::vector<StaticSpanPlan> snapshotStaticSpanPlansForTesting() const {
    return staticSpanPlans_;
  }

  /// Override static-span rasterize duration samples for deterministic tests.
  /// @param elapsedMs Duration in milliseconds to use, or `std::nullopt` to use steady-clock
  /// measurement.
  void setStaticSpanRasterizeElapsedMsForTesting(std::optional<double> elapsedMs) {
    staticSpanRasterizeElapsedMsForTesting_ = elapsedMs;
  }

  /// Skip the per-frame interaction bounds recheck in tests that exercise rasterization and
  /// composition when an interaction layer reaches composition with no painted bounds.
  /// @param skip True to bypass `dropOversizedInteractionHintsForViewport`.
  void setSkipInteractionBoundsRecheckForTesting(bool skip) {
    skipInteractionBoundsRecheckForTesting_ = skip;
  }

  /// One row of the layer inspector's paint-order tile structure. Promoted layers remain visible
  /// in this view even when they have no bitmap or texture payload. When pixels are available,
  /// a CPU thumbnail or backend texture snapshot lets the panel show a preview inline.
  struct CompositeTileSnapshot {
    /// Paint-order role of the captured compositor tile.
    enum class Kind : uint8_t {
      Background,  ///< Legacy split-background kind; no longer emitted.
      Foreground,  ///< Legacy split-foreground kind; no longer emitted.
      Segment,     ///< Static document segment.
      Layer,       ///< Independently promoted layer.
    };

    Kind kind = Kind::Layer;  ///< Role of this tile in the composite sequence.

    /// Stable identifier for the editor's texture cache: `"seg:{index}"` or
    /// `"layer:{entity}"`. Lets the panel reuse unchanged tile textures.
    std::string id;  ///< Stable tile identifier for editor texture reuse.

    /// Human-readable panel label, such as `"segment 0"` or `"layer #12"`.
    std::string label;
    /// Source bitmap dimensions in canvas pixels. `Vector2i::Zero()`
    /// when the source bitmap is empty.
    Vector2i bitmapDims = Vector2i::Zero();
    /// Monotonic segment or layer generation for change detection.
    uint64_t generation = 0;
    /// Wall-clock duration of this segment or layer's most recent rasterization.
    double lastRasterizeMs = 0.0;
    /// True when this segment or promoted layer is presented as a transient immediate tile instead
    /// of a retained bitmap/texture cache entry.
    bool immediate = false;
    /// True when the static geometry-cost heuristic selected immediate presentation.
    bool staticHeuristicImmediate = false;
    /// True when measured raster time expanded the span into immediate presentation.
    bool dynamicHeuristicImmediate = false;
    /// True when this span just left dynamic immediate mode because the last immediate render was
    /// over budget.
    bool demotedDynamicImmediate = false;
    /// Budget charged by this immediate tile against the 120 Hz immediate-span budget.
    double immediateBudgetChargeMs = 0.0;
    /// Total 120 Hz immediate-span budget for this frame.
    double immediateBudgetMs = 0.0;
    /// Estimated direct geometry draw count used by the immediate/cached heuristic.
    int estimatedDrawOps = 0;
    /// Estimated path verb count used by the immediate/cached heuristic.
    int estimatedPathVerbs = 0;
    /// True when this span contains effects/resources that force cached presentation.
    bool hasExpensiveEffect = false;
    /// True when this span has a visible, bounded contribution to the canvas.
    bool visible = false;
    /// Snapped canvas-space bounds used by the immediate/cached heuristic.
    Box2d boundsCanvas;
    /// Estimated retained texture bytes if this span is cached.
    uint64_t estimatedRetainedBytes = 0;
    /// Relative redraw cost estimated by the immediate/cached heuristic.
    double estimatedRedrawCost = 0.0;
    /// Relative cached-texture overhead estimated by the immediate/cached heuristic.
    double estimatedCacheOverheadCost = 0.0;
    /// Human-readable first/last element range covered by this static segment.
    std::string spanRangeLabel;
    /// Whether the source bitmap has pixels.
    bool hasValidBitmap = false;
    /// Whether this tile is the active drag-target layer (highlighted
    /// in the panel). Always false for non-Layer kinds.
    bool isDragTarget = false;
    /// Optional backend-owned GPU texture. Geode-backed editor builds render this directly in the
    /// layer panel to avoid a CPU readback just for diagnostics.
    std::shared_ptr<const RendererTextureSnapshot> textureSnapshot;
    /// Deferred root opacity applied when presenting `textureSnapshot` directly. CPU
    /// `thumbnailPixels` already have this opacity applied during thumbnail generation.
    double opacity = 1.0;
    /// Aspect-preserving CPU downsample (max-side `kLayerThumbnailMaxSide`) of the source bitmap.
    /// Empty when the source has no CPU bitmap or when `textureSnapshot` is used instead.
    Vector2i thumbnailDims = Vector2i::Zero();
    std::vector<uint8_t> thumbnailPixels;  ///< CPU RGBA thumbnail pixels when available.
  };

  /// Build the available segment and layer tiles in paint order, whether or not a split-path drag
  /// is active. The sequence interleaves `Segment 0`, `Layer 0`, `Segment 1`, and so on; segments
  /// without a bitmap or texture are omitted. The drag-target layer is marked inline.
  /// `Background` and `Foreground` enum values remain for source compatibility but are not emitted.
  [[nodiscard]] std::vector<CompositeTileSnapshot> snapshotCompositeTiles(
      SnapshotThumbnails thumbnails = SnapshotThumbnails::Include) const;

  /// Worker render costs from the most recent `renderFrame` call, split by whether the work was
  /// caused by immediate-mode transient spans or retained cached tiles.
  struct RenderFrameStats {
    /// Result of Config.verifyPixelIdentity for this render attempt.
    PixelIdentityVerificationStatus pixelIdentityVerification =
        PixelIdentityVerificationStatus::NotAttempted;
    /// First-frame full-document draw that produces the immediately presentable surface.
    double firstFrameDrawMs = 0.0;
    /// First-frame detector, resolver, and layer-plan construction after the initial draw.
    double firstFramePlanningMs = 0.0;
    /// First-frame retained layer/segment cache warmup performed after planning.
    double firstFrameWarmupMs = 0.0;
    /// Segment raster time caused by immediate-mode static spans.
    double immediateRasterizeMs = 0.0;
    /// Segment/layer raster time that produces retained cached bitmap/texture tiles.
    double cachedRasterizeMs = 0.0;
    /// Time spent composing retained tiles and immediate spans into the main renderer.
    double mainComposeMs = 0.0;
    /// Main-renderer composition passes, excluding the initial direct document render.
    int mainComposeCount = 0;
    /// Count of static spans charged to immediate raster work.
    int immediateTileCount = 0;
    /// Count of segment/layer tiles charged to cached raster work.
    int cachedTileCount = 0;
    /// Retained owner tiles refreshed by a bounded damage patch this frame.
    int damagePatchTileCount = 0;
    /// Geometry draws charged while rasterizing those damage rectangles.
    std::size_t damagePatchGeometryDraws = 0;
    /// Masked owner tiles rebuilt this frame from cached pieces around a held-drag child.
    int maskedChildComposeTileCount = 0;
    /// Offscreen renderer instances constructed this frame. With pooling,
    /// a steady-state frame reuses the pooled instance and reports 0 or 1
    /// here regardless of tile count; per-tile construction (the pre-pool
    /// behavior whose teardown polls dominated size-commit frames) would
    /// report one per tile. Pinned by regression tests.
    int offscreenCreateCount = 0;
    /// Tile rasterizations served by the pooled offscreen instance.
    int offscreenRecycleCount = 0;
    /// Monotonic controller-lifetime totals of the two counts above. Browser
    /// regression tests poll published stats asynchronously and can miss any
    /// individual frame's per-frame values; the totals let them assert
    /// "tiles rasterized without constructing instances" across a window
    /// without sampling the exact re-rasterize frame.
    int offscreenCreateTotal = 0;
    int offscreenRecycleTotal = 0;
    /// Tile rasterizations whose payload snapshot failed this frame: a null texture snapshot, or
    /// an empty bitmap from a failed readback or a refused target. The tile stays dirty for the
    /// next frame, or switches to direct compose after two first-of-frame budget rejections at the
    /// same canvas size.
    int textureAllocationFailureCount = 0;
    /// Controller-lifetime total of `textureAllocationFailureCount`.
    int textureAllocationFailureTotal = 0;
    /// Compose payloads refused this frame: a texture draw the renderer declined, or a CPU
    /// bitmap offered in texture-presentation mode. Neither is repaired by a CPU upload.
    int composePayloadRefusalCount = 0;
    /// Controller-lifetime total of `composePayloadRefusalCount`.
    int composePayloadRefusalTotal = 0;
  };

  /// Return the current render-frame raster cost split.
  [[nodiscard]] const RenderFrameStats& lastRenderFrameStats() const {
    return lastRenderFrameStats_;
  }

  /// Compositor-wide state useful for diagnosing why the editor's
  /// expected drag fast path didn't engage. Lets the operator confirm
  /// at a glance:
  ///   - Did the editor's `promoteEntity` for the selected element
  ///     actually take? → `activeHintsCount == 1`.
  ///   - Is the split-bitmap optimization active? → `splitPathActive`.
  ///   - Which entity is the compositor treating as the drag target?
  ///     → `splitStaticLayersEntity`. Compare against the editor's
  ///     selection in the side-panel; a mismatch means the worker
  ///     and editor disagree about what's being dragged.
  ///   - Is the canvas size what the editor expects? → `canvasSize`.
  ///     Drops here explain "the view got pixelated after drag" type
  ///     symptoms.
  /// Reason `promoteEntity` returned false on its most recent call.
  /// Sticky - clears only on a subsequent successful `promoteEntity`.
  /// Surfaced through `StateSnapshot::lastPromoteRefusalReason` so the
  /// editor's diagnostic panel can show "the compositor refused this
  /// promote because <reason>" without the operator having to read
  /// source.
  enum class PromoteRefusalReason : uint8_t {
    None = 0,
    /// Entity was destroyed / never existed in the registry.
    InvalidEntity,
    /// Too many entities already promoted (`kMaxCompositorLayers`).
    LayerLimit,
    /// Refused for memory: retained pixels plus one canvas-sized frame target reached the total
    /// threshold; retained CPU bitmaps reached the heap bitmap threshold; the entity's complete
    /// interaction tile exceeds the largest tile the compositor admits; or the request repeats, at
    /// the same raster size and surface transform, one that was refused because its complete tile
    /// was oversized or dropped after a texture allocation failure while it held an exclusive
    /// layer.
    MemoryLimit,
    /// A descendant already has its own promoted layer (typically a
    /// mandatorily-detected filter / mask / isolated-layer). Allowing
    /// the parent promote would double-rasterize the descendant.
    DescendantPromoted,
  };

  /// Compact observable compositor state for diagnostics and tests.
  struct StateSnapshot {
    /// Editor-driven explicit promotions (drag target + selection
    /// prewarm). Mandatory-detector hints don't count toward this
    /// number - they live in a separate map.
    uint32_t activeHintsCount = 0;
    /// Total layers currently in `layers_` (mandatory + explicit).
    uint32_t layerCount = 0;
    /// `hasSplitStaticLayers()` - the editor's drag-overlay fast
    /// path is active when this is true.
    bool splitPathActive = false;
    /// A correct flat frame was published while retained caches still
    /// await low-priority warmup.
    bool firstFrameWarmupPending = false;
    /// Entity the compositor cached the bg/fg split for. `entt::null`
    /// when split-path is inactive.
    Entity splitStaticLayersEntity = entt::null;
    /// Canvas size the compositor most recently rendered against.
    Vector2i canvasSize = Vector2i::Zero();
    /// Reason the most-recent `promoteEntity` call returned false, or
    /// `None` when the most-recent call succeeded (or no call has
    /// happened yet). Sticky on failure.
    PromoteRefusalReason lastPromoteRefusalReason = PromoteRefusalReason::None;
    /// Entity the failed `promoteEntity` was called with. `entt::null`
    /// when `lastPromoteRefusalReason` is `None`.
    Entity lastPromoteRefusalEntity = entt::null;
  };

  /// Capture current layer, split-path, and promotion-refusal state.
  [[nodiscard]] StateSnapshot snapshotState() const;

  /**
   * Clear all layers and cached state.
   *
   * Two callers, two semantics:
   *
   * - `documentReplaced = false` (the default, used by tests and by the
   *    compositor's own internal paths that reset against the still-live
   *    registry): runs the normal `~ScopedCompositorHint` cleanup, which
   *    removes `CompositorHintComponent`s from the live registry and lets
   *    the resolver strip the now-orphan `ComputedLayerAssignment
   *    Component`s.
   *
   * - `documentReplaced = true` (used by `RenderWorker` when it detects
   *    `documentGeneration` has bumped, i.e. a `ReplaceDocumentCommand`
   *    swapped the inner `SVGDocument` at the same optional storage
   *    address): the old Registry was destroyed in place and a brand-new
   *    one constructed at the same address. Every `ScopedCompositorHint`'s
   *    cached `Registry*` now aims at a live object that knows nothing
   *    about the old entity IDs, so calling `registry.valid(old_entity)`
   *    from the dtor SIGSEGVs inside entt's sparse-set lookup. In this
   *    mode the hints are `release()`-defused before clearing - the old
   *    `CompositorHintComponent`s went down with the old registry anyway.
   *
   * After this call, `layerCount()` is 0 and all cached bitmaps are
   * released.  The next `renderFrame()` will do a full render.
   */
  void resetAllLayers(bool documentReplaced = false);

  /**
   * Rewire the compositor's entity-keyed state (`activeHints_`,
   * `mandatoryDetector_`, `complexityBucketer_`, `layers_`) from the
   * old document's entity space onto a new one, after a structurally
   * identical `setDocument`. Interaction-layer bitmaps are preserved
   * only when the remapped layer still has a pixel-exact reuse
   * transform and raster rectangle; otherwise the affected layer is
   * marked dirty for the next `renderFrame()`. This is the fast alternative to
   * `resetAllLayers(documentReplaced=true)` for the editor's drag-end
   * writeback round-trip through `ReplaceDocumentCommand`: with a
   * structurally equal reparse, the compositor can swap ids and
   * surgically re-rasterize only caches whose pixels no longer match
   * the settled DOM.
   *
   * @param remap Mapping from old entity id → new entity id. Every
   *   entity in `activeHints_` and in each `CompositorLayer`
   *   (`entity`, `firstEntity`, `lastEntity`) must have an entry;
   *   detectors rebuild against the new registry so their hint set
   *   doesn't need remap entries.
   * @return true on success. On false, the compositor is in an
   *   indeterminate state - the caller MUST follow up with
   *   `resetAllLayers(documentReplaced=true)` to recover.
   */
  [[nodiscard]] bool remapAfterStructuralReplace(const std::unordered_map<Entity, Entity>& remap);

  /// Flip tight-bounded segment rasterization on or off at runtime.
  /// See `CompositorConfig::tightBoundedSegments` for semantics. Marks
  /// every cached static segment dirty so the next `renderFrame` call
  /// re-rasterizes under the new policy (otherwise the flip would
  /// affect only segments that happened to get re-rasterized for other
  /// reasons).
  ///
  /// Intended as a bisection knob for the editor: toggle tight-bounded rasterization to isolate a
  /// visual regression in segment bounds. Not a hot path -
  /// re-rasterizing every segment on the next frame costs one full
  /// render's worth of work.
  void setTightBoundedSegmentsEnabled(bool enabled);

  /// Returns the current tight-bounded-segments setting. Mirrors
  /// `config().tightBoundedSegments` for convenience.
  [[nodiscard]] bool tightBoundedSegmentsEnabled() const { return config_.tightBoundedSegments; }

  /// Allow `renderFrame()` to skip main-frame composition when tiles provide presentation: a split
  /// around one promoted drag target, or a frame whose only active-drag request since the previous
  /// frame continued an owning-tiles drag, once its tile set is complete.
  /// The first complete main frame and pixel-identity verification still require composition.
  /// Callers must disable this before requesting a current CPU or texture snapshot; the retained
  /// main frame may otherwise describe an earlier document state or viewport.
  void setSkipMainComposeDuringSplit(bool skip) { skipMainComposeDuringSplit_ = skip; }

  /// Whether \p entities is exactly the target of the current owning-tiles drag: an active drag
  /// whose promotion was answered with \ref PromoteResult::OwningTilesRequired, so the entity moves
  /// inside a compositing ancestor's tile and has no layer of its own.
  /// @param entities Entities the caller wants presented from tiles.
  [[nodiscard]] bool owningTilesDragCovers(const std::vector<Entity>& entities) const {
    return entities.size() == 1u && owningTilesDragTarget_ != entt::null &&
           entities.front() == owningTilesDragTarget_;
  }

  /// Enumerate every cacheable unit (static segments + promoted layer
  /// bitmaps) interleaved in paint order. Each tile carries a
  /// `generation` counter that advances only when the tile's pixel
  /// content was actually re-rasterized - so the editor can gate its
  /// GL texture uploads to the minimum set that actually changed this
  /// frame. On a click-to-drag, the user should observe at most 3
  /// tiles advance: the two halves of the split segment and the new
  /// drag-target layer. All other filter layers, segments, and
  /// bucket layers keep their generation and their GL texture binding.
  [[nodiscard]] std::vector<CompositorTile> snapshotTilesForUpload(
      CompositorTileBitmapPayload payload = CompositorTileBitmapPayload::All) const;

  /// True when every non-empty paint-order slot has a current payload for direct tile
  /// presentation. The editor must retain its previous complete frame when a surface allocation
  /// failure leaves only part of a new layer/segment topology rasterized.
  [[nodiscard]] bool hasCompleteTileSetForPresentation() const;

  /// True when this frame's main frame shows the whole document although the tile set is
  /// incomplete. That holds after a flat draw of the document this frame (a first frame, or one
  /// with no layers, whose tiles the surface budget refused after the flat frame took its target),
  /// and after a compose in which every non-empty slot without a payload is one the budget refused
  /// twice on its own and the compose drew directly, with its frame target allocated. The editor
  /// then presents the main frame as one full-canvas texture in place of the tiles. False whenever
  /// the tile set is complete, or a slot is missing for any other reason.
  [[nodiscard]] bool composedFrameStandsInForTiles() const;

  /// True when every nonempty layer and static span has a current tile payload.
  /// Direct composition alone does not make the editor's split-tile preview complete.
  [[nodiscard]] bool hasCompletePaintOrderTilePayloads() const;

  /// Read-only accessor for the layer bound to @p entity. Test-only -
  /// lets regression tests inspect `canvasFromBitmap` /
  /// `bitmapEntityFromWorldTransform` after a drag frame to verify the
  /// translation-only fast path engaged (bitmap stamp unchanged,
  /// composition transform carries the delta). Production callers
  /// should go through `isPromoted` / `promoteEntity` instead.
  [[nodiscard]] const CompositorLayer* findLayerForTest(Entity entity) const {
    return findLayer(entity);
  }

private:
  /// Returns a reference to the renderer that receives composited output.
  [[nodiscard]] RendererInterface& renderer() const { return renderer_.get(); }

  /// Find the layer for a given entity, or nullptr if not promoted.
  CompositorLayer* findLayer(Entity entity);
  const CompositorLayer* findLayer(Entity entity) const;

  /// Check that all parallel retained-segment metadata is sized for this topology.
  [[nodiscard]] bool staticSegmentStateSized(size_t count) const;
  /// Draw a retained payload and record its completeness only when it contributes pixels.
  bool composePayloadWithProvenance(const RendererBitmap* bitmap,
                                    const std::shared_ptr<const RendererTextureSnapshot>& texture,
                                    const Transform2d& canvasFromPayload, bool textureMode,
                                    bool styleWorkIncomplete, double opacity = 1.0);

  /// Diagnostic checkpoints observe cancellation around existing operations; they do not preempt
  /// a draw or capture that is already running.
  [[nodiscard]] std::unique_ptr<RendererInterface> createPixelIdentityReference();
  [[nodiscard]] bool drawPixelIdentityReference(
      RendererInterface& reference, const std::shared_ptr<components::StyleResourceBudget>& work,
      const RenderViewport& viewport, const Transform2d& surfaceFromCanvas);
  [[nodiscard]] std::optional<RendererBitmap> capturePixelIdentitySnapshot(
      RendererInterface& source);
  [[nodiscard]] bool assertPixelIdentityUnlessCancelled(const RendererBitmap& actual,
                                                        const RendererBitmap& reference);

  /// Run the optional bounded diagnostic without replacing the presented frame.
  void verifyComposedPixelIdentity(const RenderViewport& viewport,
                                   const Transform2d& surfaceFromCanvas);

  /// Rasterize a single promoted layer into its bitmap cache.
  void rasterizeLayer(CompositorLayer& layer, const RenderViewport& viewport,
                      const Transform2d& surfaceFromCanvas);
  /// Replace only a child-transform damage rectangle in a retained masked owner, preserving the
  /// previous complete texture until both the patch and composite succeed.
  bool rasterizeLayerDamage(CompositorLayer& layer, const RenderViewport& viewport,
                            const Transform2d& surfaceFromCanvas, const Box2d& damageBoundsCanvas);

  /// A dirty entity the translation-only fast path moves through its promoted layer root.
  struct FastPathResolution {
    Entity entity = entt::null;
    CompositorLayer* layer = nullptr;
    Transform2d newWorldFromEntity;
    /// `bitmapEntity_from_entity` - the canvas-from-canvas mapping from
    /// the bitmap's stamped entity frame to the entity's CURRENT frame.
    /// Used as the layer's `canvasFromBitmap` compose offset on the
    /// bitmap-reuse fast path. **Stamp-relative**, NOT per-frame.
    Transform2d bitmapEntityFromEntity;
    bool isSubtree = false;
  };
  /// A held drag of a child inside a masked owner's tile, resolved for the current frame: the owner
  /// tile is rebuilt from cached unmasked pieces with the child's piece shifted, under the owner's
  /// mask, instead of re-rendering the owner's subtree after a full prepare.
  struct MaskedChildResolution {
    CompositorLayer* owner = nullptr;
    Entity target = entt::null;
    Transform2d newWorldFromEntity;
    /// Shift of the target's piece from where it was drawn, in owner-bitmap pixels.
    Vector2d targetOffsetPx;
  };
  /// What the fast path did with a frame's held masked-child drag.
  enum class MaskedChildOutcome : uint8_t {
    None,      //!< No masked-child drag resolved this frame.
    Composed,  //!< The owner's tile was rebuilt from the pieces.
    Failed,    //!< The pieces could not be composed; the owner renders from source.
  };
  struct MaskedChildDragPieces;

  /// True when @p entity, dirty without a layer of its own, is carried by the bitmap transform of
  /// a promoted layer root that is dirty in the same frame.
  bool isCarriedByDirtyPromotedRoot(Entity entity, const std::vector<Entity>& dirtyEntities) const;
  /// Claim dirty @p entity for the frame's held masked-child drag, resolving the drag the first
  /// time its target is seen. False when the entity must take the full render.
  bool claimMaskedChildDrag(std::optional<MaskedChildResolution>& resolution, Entity entity,
                            bool singleActiveDrag, const RenderViewport& viewport,
                            const Transform2d& surfaceFromCanvas, uint16_t transformOnlyMask);
  /// Resolve a held drag of @p target through its masked owner's pieces, building them when they
  /// do not describe the owner's current tile.
  std::optional<MaskedChildResolution> resolveMaskedChildDrag(Registry& registry, Entity target,
                                                              const RenderViewport& viewport,
                                                              const Transform2d& surfaceFromCanvas,
                                                              uint16_t transformOnlyMask);
  /// True when the cached pieces were drawn for @p owner's current tile around @p target.
  bool maskedChildDragPiecesCurrent(const CompositorLayer& owner, Entity target,
                                    const RenderViewport& viewport,
                                    const Transform2d& surfaceFromCanvas) const;
  /// True when a layer inside the resolved masked owner also moves this frame; it would stay in
  /// the owner's pieces at its previous position.
  bool maskedChildOwnerHasMovingLayer(const std::optional<MaskedChildResolution>& resolution,
                                      std::span<const FastPathResolution> resolutions) const;
  /// Move the resolved target and rebuild its owner's tile from the pieces.
  MaskedChildOutcome applyMaskedChildDrag(Registry& registry,
                                          const std::optional<MaskedChildResolution>& resolution,
                                          const RenderViewport& viewport,
                                          const Transform2d& surfaceFromCanvas);
  /// Settle the held-drag pieces unless this frame rebuilt the owner from them.
  void finishMaskedChildDragFrame(MaskedChildOutcome outcome);
  /// Record an active-drag promote of @p entity for the single-drag check.
  void noteActiveDragPromote(Entity entity, InteractionHint interactionKind);
  /// Track the owning-tiles drag target from a refused promotion of @p entity.
  void noteRefusedPromotion(Entity entity, const PromoteResult& refusal,
                            InteractionHint interactionKind);
  /// Whether the active-drag promotions since the previous frame continue the owning-tiles drag:
  /// its target is the only entity promoted with an active-drag hint.
  [[nodiscard]] bool activeDragPromotesContinueOwningTilesDrag() const;
  /// End the owning-tiles drag when @p entity is its target.
  void endOwningTilesDragOf(Entity entity);
  /// End the owning-tiles drag when this promotion request replaces it: any hint but an active
  /// drag for its target, or an active drag of another entity. Runs before any refusal, so a
  /// request refused before it is classified ends the drag too.
  void endOwningTilesDragUnlessContinuedBy(Entity entity, InteractionHint interactionKind);
  /// Drop the held-drag state after a structural remap, re-rendering an owner rebuilt from pieces.
  void remapMaskedChildDrag(const std::unordered_map<Entity, Entity>& remap);
  /// Texture bytes held by the masked-child drag pieces.
  size_t maskedChildDragPieceBytes() const;

  /// True when retained pixels have reached either admission threshold: all retained pixels plus
  /// one frame target of the most recent canvas size against the total threshold, or the
  /// CPU-bitmap share against the heap bitmap threshold.
  bool retainedMemoryAtBudget() const;
  /// The only layer containing @p entity, or null when there is none, several, or @p entity is a
  /// layer itself.
  CompositorLayer* soleLayerContaining(Entity entity);
  /// Draw the paint-order runs of one piece, unmasked, into a tile of @p tileViewport.
  std::optional<std::shared_ptr<const RendererTextureSnapshot>> drawMaskedChildDragPiece(
      Registry& registry, std::span<const std::pair<Entity, Entity>> runs,
      const RenderViewport& tileViewport, const Transform2d& tileSurfaceFromCanvas);
  /// Draw @p pieces into @p renderer's current frame in owner-bitmap pixels, the target piece
  /// shifted by @p targetOffsetPx.
  static bool drawShiftedMaskedChildDragPieces(RendererInterface& renderer,
                                               const MaskedChildDragPieces& pieces,
                                               const Vector2d& targetOffsetPx);

  /// The masked owner layer whose tile a held drag of @p target can rebuild from cached pieces,
  /// or null when splitting the owner around @p target would change how it composites.
  CompositorLayer* maskedChildDragOwner(Registry& registry, Entity target);
  /// Drop the held-drag pieces; an owner tile last rebuilt from them is marked dirty so it renders
  /// from source.
  void settleMaskedChildDrag();
  /// End the owning-tiles drag: settle its pieces and forget the target.
  void endMaskedChildDrag();
  /// Rasterize the unmasked pieces of @p owner around @p target at their current positions:
  /// the content painted before the target's subtree, the subtree itself, and the content after.
  bool buildMaskedChildDragPieces(CompositorLayer& owner, Entity target,
                                  const RenderViewport& viewport,
                                  const Transform2d& surfaceFromCanvas);
  /// Rebuild @p owner's tile from the cached pieces, the target piece shifted by
  /// @p targetOffsetPx owner-bitmap pixels, under the owner's mask.
  bool composeMaskedOwnerFromPieces(CompositorLayer& owner, const Vector2d& targetOffsetPx,
                                    const RenderViewport& viewport,
                                    const Transform2d& surfaceFromCanvas);

  /// Take the pooled offscreen renderer, or construct a fresh one when the
  /// pool is empty. Tile rasterization used to construct and destroy one
  /// offscreen renderer per tile; on the browser WebGPU backend each
  /// destructor blocks on two GPU-idle device polls (~14.5 ms per tile), and
  /// that teardown dominated multi-tile size-commit frames. Callers return a
  /// CLEAN instance via `recycleOffscreen` after taking its snapshot, and
  /// simply drop the instance on cancellation paths so a half-drawn frame's
  /// state is never reused.
  [[nodiscard]] std::unique_ptr<RendererInterface> acquireOffscreen();

  /// Return a cleanly-finished offscreen renderer to the single-slot pool.
  void recycleOffscreen(std::unique_ptr<RendererInterface> offscreen);
  /// Records a failed payload snapshot for `offscreen` and destroys it: a failed texture
  /// snapshot leaves the drawn target attached, which the pool contract excludes, and an offscreen
  /// whose readback failed is not reused either. Returns true when the failure was a
  /// surface-budget rejection, which latches for the rest of the frame.
  bool discardFailedOffscreen(std::unique_ptr<RendererInterface> offscreen);
  /// Returns true when `layer` must not allocate this frame: it is presented directly after two
  /// budget rejections at `canvasSize`, or the frame's budget has already latched a rejection.
  bool skipRasterizeUnderBudget(CompositorLayer& layer, const ImmediateLayerPlan& previousPlan,
                                const Vector2i& canvasSize);
  /// The frame's surface budget when a tile starts.
  struct TileAttempt {
    std::uint64_t startBytes = 0;  ///< Surface bytes reserved before the tile.
    bool budgetLatched = false;    ///< Whether the budget had already latched a refusal.
  };
  /// Records that the frame attempts a tile and returns the budget's state before it.
  TileAttempt noteTileAttempt();
  /// True when the tile drawn into `offscreen` and refused by the budget could not fit even with
  /// no other tile in the frame: it was the frame's first tile, or what it reserved since it
  /// started plus the refused reservation exceeds the limit less what the frame reserved before
  /// its first tile. False when the budget was already latched as the tile started, since the
  /// recorded refusal is then an earlier tile's.
  [[nodiscard]] bool refusedTileCannotFitAlone(const TileAttempt& attempt,
                                               const RendererInterface& offscreen) const;
  /// Discards the offscreen whose payload snapshot failed for `layer` and, on a budget
  /// rejection of a tile that was the first tile the frame allocated (`failedAlone`), records the
  /// strike on the layer's plan (switching to direct compose on the second strike at the same
  /// canvas size). A tile rejected after other tiles of the frame took the budget is retried in
  /// the next frame without a strike.
  void recordLayerAllocationFailure(CompositorLayer& layer, const ImmediateLayerPlan& previousPlan,
                                    const ImmediateLayerPlan& freshPlan, const Vector2i& canvasSize,
                                    std::unique_ptr<RendererInterface> offscreen, bool failedAlone);
  /// True when a layer or static span is presented directly because the budget refused it twice
  /// on its own at `canvasSize`.
  [[nodiscard]] bool hasBudgetDirectSlot(const Vector2i& canvasSize) const;
  /// True when every layer holds a payload or is drawn directly at `canvasSize` after strikes.
  [[nodiscard]] bool layersHavePayloadOrDrawDirectly(const Vector2i& canvasSize) const;
  /// True when every non-empty static span holds a payload or is drawn directly at `canvasSize`
  /// after strikes.
  [[nodiscard]] bool spansHavePayloadOrDrawDirectly(const Vector2i& canvasSize) const;
  /// True when a tile-only drag frame may skip the main compose: nothing reads the main frame,
  /// and no slot is drawn directly into it in place of a tile.
  [[nodiscard]] bool canSkipMainCompose(const RenderViewport& viewport) const;
  /// True when the frame's surface budget has latched a refusal by the time the frame target is
  /// prepared, which leaves the main renderer without a target this frame.
  [[nodiscard]] bool frameTargetRefused() const;
  /// Starts the main compose: false when the frame may skip it (\ref canSkipMainCompose) or when
  /// the budget refused the frame target, which the compose then closes without drawing.
  [[nodiscard]] bool beginMainCompose(const RenderViewport& viewport);
  /// Records that the main renderer drew the whole document flat this frame, unless the frame's
  /// surface budget refused its target.
  void noteFlatFrameDrawn();
  /// Carries a span that was switched to immediate presentation at `canvasSize` into this
  /// frame's plan without allocating; returns false when the span rasterizes normally.
  bool adoptBudgetImmediateSpan(size_t slotIndex, const StaticSpanPlan& previousPlan,
                                const StaticSpanPlan& freshPlan, const Vector2i& canvasSize);
  /// Segment counterpart of `recordLayerAllocationFailure`.
  void recordSegmentAllocationFailure(size_t slotIndex, const StaticSpanPlan& previousPlan,
                                      const StaticSpanPlan& freshPlan, const Vector2i& canvasSize,
                                      std::unique_ptr<RendererInterface> offscreen,
                                      bool failedAlone);
  /// Draws one static segment slot into `offscreen` and takes its payload. Returns false when
  /// the draw was cancelled or the payload allocation failed; the offscreen is recycled only on
  /// success.
  bool rasterizeSegmentSlot(size_t slotIndex, std::unique_ptr<RendererInterface> offscreen,
                            Entity firstEntity, Entity lastEntity, const RenderViewport& viewport,
                            const Transform2d& surfaceFromCanvas,
                            const StaticSpanPlan& previousPlan, const StaticSpanPlan& freshPlan,
                            const Vector2i& canvasSize);
  /// Draws one composed payload into the main renderer. Returns false when the renderer
  /// declined a texture payload in texture mode, so the caller can re-rasterize the tile.
  bool composePayload(const RendererBitmap* bitmap,
                      const std::shared_ptr<const RendererTextureSnapshot>& texture,
                      const Transform2d& canvasFromPayload, bool textureMode, double opacity = 1.0);
  /// Counts a compose payload the main renderer could not present.
  void recordComposePayloadRefusal();
  /**
   * Release every layer payload drawn under a raster other than this frame's, other than by a
   * translation. A zoom or resize marks every layer dirty; a layer whose re-rasterization then
   * failed or was not attempted still holds a payload at the old scale or canvas, which must never
   * be published as a tile of this raster.
   *
   * @param canvasSize This frame's canvas size in device pixels.
   * @param surfaceFromCanvas This frame's canvas-to-surface transform.
   */
  void releaseLayerPayloadsOfAnotherRaster(const Vector2i& canvasSize,
                                           const Transform2d& surfaceFromCanvas);

  /// Marks tiles whose texture draw was declined dirty so the next frame re-rasterizes them.
  void markRefusedTilesDirty(const std::vector<Entity>& refusedLayers,
                             const std::vector<size_t>& refusedSegments);

  /// Invoke `config_.yieldBetweenTiles` if installed. Called at the coarse
  /// per-tile safe points, after a tile's snapshot is taken and before the
  /// next tile's `isCancelled()` poll (so a cancellation delivered by the
  /// yield takes effect immediately).
  void yieldBetweenTiles();

  /// Populate the retained caches discovered after the first full-document draw.
  void warmFirstFrameCaches(const RenderViewport& viewport, const Transform2d& surfaceFromCanvas);

  /// Rasterize any static segments whose `staticSegmentDirty_` flag is
  /// set. Each segment lives between two consecutive promoted layers in
  /// paint-order (plus the pre-first and post-last slots) and is rendered
  /// with all promoted layers hidden + out-of-slot entities hidden. A
  /// mutation inside a segment only re-rasterizes that one segment -
  /// every other segment (and every promoted layer bitmap) stays cached.
  void rasterizeDirtyStaticSegments(const RenderViewport& viewport,
                                    const Transform2d& surfaceFromCanvas);

  /// Locate the paint-order segment that contains @p entity. Returns
  /// `layers_.size()` (post-last-layer slot) if the entity lies beyond
  /// every promoted layer or has no `RenderingInstanceComponent`.
  [[nodiscard]] size_t findSegmentForEntity(Entity entity) const;

  /// Rebuild `staticSegments_` / `staticSegmentDirty_` /
  /// `staticSegmentBoundaries_` to match the current `layers_` set,
  /// preserving bitmap caches whose boundary identity (pair of
  /// neighboring layer entity ids) survived the layer set change. Any
  /// slot whose boundary identity is new or shifted gets re-rasterized
  /// on the next `rasterizeDirtyStaticSegments` call. Canvas-size
  /// changes force a full invalidation (cached pixels are sized to the
  /// old canvas, can't be reused).
  ///
  /// Returns true if the layer set or canvas changed enough that the
  /// editor-facing bg/fg cache must be dropped; the caller invalidates
  /// `backgroundBitmap_`/`foregroundBitmap_` accordingly.
  bool resyncSegmentsToLayerSet(const Vector2i& currentCanvasSize,
                                const Transform2d& surfaceFromCanvas);

  /// For each dirty entity that has a Transform/WorldTransform flag,
  /// walk its DOM subtree and mark every static segment that contains
  /// an RIC-bearing descendant as dirty. Stops descent at subtrees
  /// rooted in another promoted layer (those are composed via their
  /// layer's `canvasFromBitmap`, not re-rasterize). Called AFTER
  /// `resyncSegmentsToLayerSet` so the dirty flags aren't overwritten
  /// by the resync's default-per-bitmap-validity logic.
  ///
  /// Needed because a parent-group transform mutates every descendant's
  /// canvas position via the layout cascade, but the baseline
  /// `consumeDirtyFlags` logic only dirties the single segment
  /// containing the mutated entity's own paint-order slot. Without
  /// this, dragging a plain `<g>` leaves descendant segments composed
  /// at pre-drag positions. See compositor golden
  /// `DragGroupWithClipPathSiblingAndGradient`.
  void cascadeTransformDirtyToDescendantSegments(const std::vector<Entity>& dirtyEntities);

  /// Translate pending `id` edits (`RenderTreeState::changedIds`) into precise dirty flags (or
  /// `rootDirty_` when non-subject CSS selectors or SMIL animations may be affected) before
  /// `renderFrameImpl` runs `InvalidateReferenceDependents` and snapshots dirty entities.
  void prepareIdEditsBeforeFrame(Registry& registry);

  /// Consume pending `id` edits (`RenderTreeState::changedIds`): clear the pending id-edit record
  /// and rescan the layer detectors after the next prepare. Returns whether any id edit was
  /// pending.
  bool consumeIdEdits(Registry& registry);

  /// Mark every segment dirty (structural rebuilds, layer set changes,
  /// canvas size changes). Resizes `staticSegmentDirty_` to match
  /// `layers_.size() + 1` along the way.
  void markAllSegmentsDirty();

  /// Compose all layers onto the main render target.
  void composeLayers(const RenderViewport& viewport, const Transform2d& surfaceFromCanvas);

  /// Pre-prepare compositor location of one dirty entity.
  struct DirtyEntityInvalidation {
    /// Dirty entity whose old cached pixels must be invalidated.
    Entity entity = entt::null;
    /// Static segment containing @ref entity before render-tree preparation.
    std::optional<size_t> staticSegmentIndexBeforePrepare;
    /// Promoted layers containing @ref entity before render-tree preparation.
    std::vector<Entity> containingLayerEntitiesBeforePrepare;
    /// Conservative old+new device-space coverage of a pure translated shape inside one retained
    /// owner layer. Used only for a bounded damage patch; absent means full owner rasterization.
    std::optional<Box2d> damageBoundsCanvas;
  };
  /// Patch a dirty owner or rerasterize it in full. Return false if the frame must
  /// stop before recording a completed tile.
  bool rasterizeDirtyLayer(CompositorLayer& layer, const RenderViewport& viewport,
                           const Transform2d& surfaceFromCanvas,
                           const std::vector<DirtyEntityInvalidation>& dirtyInvalidations);
  bool tryPatchDirtyLayer(CompositorLayer& layer, const RenderViewport& viewport,
                          const Transform2d& surfaceFromCanvas,
                          const std::vector<DirtyEntityInvalidation>& dirtyInvalidations);

  /// Snapshot cache locations for dirty entities before preparation can remove
  /// `display:none` entities from the render instance view.
  std::vector<DirtyEntityInvalidation> captureDirtyEntityInvalidations(
      const std::vector<Entity>& dirtyEntities) const;
  std::optional<Box2d> damageBoundsForDirtyEntity(Registry& registry, Entity entity,
                                                  std::span<const Entity> containingLayers,
                                                  std::size_t dirtyEntityCount) const;
  bool canPatchDirtyEntity(Registry& registry, Entity entity, Entity owner) const;
  /// Claim dirty @p entity, a descendant of a promoted layer, for the frame's fast path: carried by
  /// its dirty promoted root, a held masked-child drag rebuilt from pieces, or a lone translated
  /// shape whose retained owner is patched over its old and new coverage (@p patchedChild). False
  /// when the entity must take the full render.
  bool claimDirtyDescendant(Entity entity, const std::vector<Entity>& dirtyEntities,
                            std::optional<MaskedChildResolution>& maskedChild,
                            std::optional<DirtyEntityInvalidation>& patchedChild,
                            bool singleActiveDrag, const RenderViewport& viewport,
                            const Transform2d& surfaceFromCanvas, uint16_t transformOnlyMask);
  /// Stamp the claimed patched child's current transform on its rendering instance.
  void restampPatchedChild(Registry& registry,
                           const std::optional<DirtyEntityInvalidation>& patchedChild);
  /// Cache invalidations for the frame: the patched child's, captured before its restamp, or a
  /// fresh capture for the dirty entities the fast path left unhandled.
  std::vector<DirtyEntityInvalidation> dirtyInvalidationsForFrame(
      std::optional<DirtyEntityInvalidation> patchedChild,
      const std::vector<Entity>& unhandledDirtyEntities) const;
  std::optional<Box2d> translatedDamageBounds(Registry& registry, Entity entity) const;

  /// Check dirty flags on promoted entities and mark affected layers.
  /// Translate pre-captured dirty entity cache locations (snapshotted before
  /// `prepareDocumentForRendering` clears `DirtyFlagsComponent` and rebuilds
  /// paint order) into per-layer `markDirty()` calls. An entity inside a
  /// promoted layer's range marks just that layer; an entity outside every
  /// promoted range marks the static segment that held its previous pixels.
  void consumeDirtyFlags(const std::vector<DirtyEntityInvalidation>& dirtyInvalidations);

  /// Refresh cached render ranges and fallback metadata after render-tree preparation.
  void refreshLayerMetadata();

  /// Diff `layers_` against the resolver's `ComputedLayerAssignmentComponent` output:
  /// create layers for newly-assigned entities, preserve existing layers' bitmap /
  /// dirty / transform when the assignment is unchanged, reassign ids when the
  /// resolver shifted them, and remove layers whose entity no longer has a
  /// non-zero assignment. This is the single bottleneck every hint source flows
  /// through; `promoteEntity` / `demoteEntity` / `renderFrame` / `resetAllLayers`
  /// all defer to it after running the resolver.
  void reconcileLayers(Registry& registry);

  /// True when the live document has a filter reading BackgroundImage or BackgroundAlpha; such a
  /// document keeps no layers (see `DocumentReadsFilterBackdrop`).
  bool documentReadsFilterBackdrop(Registry& registry);

  /// Apply the runtime hint gates and the transient exclusive-parent boundary to one resolver
  /// pass. The latter withholds overlapping descendant assignments while their hints stay live.
  void resolveLayerAssignments(Registry& registry, ResolveOptions options = {});
  PromoteResult refusePromotion(Entity entity, PromoteRefusalReason reason);
  void clearTransientInteractionOwner(Entity entity);
  /// Refuse invalid targets and defer cached-range access until required preparation completes.
  std::optional<PromoteResult> validatePromotionTarget(Registry& registry, Entity entity);
  void prepareColdFilterOnlyPromotion(Registry& registry);
  std::optional<PromoteResult> classifyPromotionContext(Registry& registry, Entity entity,
                                                        bool* suspendBucketAncestors);
  bool refreshExistingInteraction(Entity entity, InteractionHint interactionKind);
  std::optional<PromoteResult> validateExclusiveParent(Registry& registry, Entity entity,
                                                       bool* needsExclusiveLayer);
  std::optional<PromoteResult> validateFullInteractionBounds(Registry& registry, Entity entity);
  std::optional<PromoteRefusalReason> interactionRefusalForViewport(
      Registry& registry, Entity entity, const RenderViewport& viewport,
      const Transform2d& surfaceFromCanvas, bool* filterCrossesCanvas = nullptr);
  bool canKeepAffineFilterDragPreview(Entity entity, bool filterCrossesCanvas,
                                      const RenderViewport& viewport,
                                      const Transform2d& surfaceFromCanvas) const;
  std::optional<PromoteRefusalReason> interactionRefusalForFrame(
      Registry& registry, Entity entity, const RenderViewport& viewport,
      const Transform2d& surfaceFromCanvas, bool allowAffineDragPreview);
  bool hasDirtyFilteredInteraction(Registry& registry,
                                   const std::vector<Entity>& transformDirtyEntities) const;
  bool hasDirtyMarkedInteraction(Registry& registry,
                                 const std::vector<Entity>& dirtyEntities) const;
  /// Whether an interaction entity may draw something different: a dirty marked entity, or any
  /// entity when @p boundsMayHaveChanged.
  bool hasChangedInteraction(Registry& registry, const std::vector<Entity>& dirtyEntities,
                             bool boundsMayHaveChanged) const;
  /// Whether an edit since the last frame may have changed what an interaction entity draws, so
  /// interaction bounds must be checked again: an `id` edit, a rebuilt render tree, or any dirty
  /// entity with more than a position change. Reads dirty flags, so call it before the prepare.
  bool interactionBoundsMayHaveChanged(Registry& registry, const std::vector<Entity>& dirtyEntities,
                                       bool idsChanged, bool renderTreeRebuilt) const;
  /// Hold the placeholder of a static segment slot with nothing to draw on the current raster.
  void holdEmptySegment(size_t slotIndex);
  /// Withdraw interaction promotions admitted against a raster that @p viewport and
  /// @p surfaceFromCanvas outgrow in canvas size or content scale, or whose retained tile memory
  /// grew past its settled post-admission baseline while at budget.
  void withdrawOutgrownAdmissions(Registry& registry, const RenderViewport& viewport,
                                  const Transform2d& surfaceFromCanvas,
                                  const ResolveOptions& resolveOptions);
  /// Clear any cached promotion refusal when the document requires preparation (e.g. a DOM edit
  /// that may have reduced retained memory or changed element bounds).
  void clearCachedRefusalIfDocumentChanged(bool documentNeedsPrepare);
  /// Re-check admitted interaction promotions after tile rasterization when retained memory grew
  /// past their settled post-admission baseline at a fixed canvas size and content scale.
  /// Returns true if any interaction promotion was withdrawn and layers/segments must re-sync.
  bool withdrawMemoryGrownAdmissions(Registry& registry, const RenderViewport& viewport,
                                     const Transform2d& surfaceFromCanvas,
                                     const ResolveOptions& resolveOptions);
  /// Re-rasterize any dirty or missing layers and resync static segments after withdrawing an
  /// interaction promotion mid-frame.
  void rasterizeAfterAdmissionWithdrawal(const RenderViewport& viewport,
                                         const Transform2d& surfaceFromCanvas,
                                         const Vector2i& currentCanvasSize);
  /// Update `splitStaticLayersEntity_` and `splitStaticLayersViewport_` for the current live hints.
  void updateSplitStaticLayersTarget(const Vector2i& currentCanvasSize);
  /// Record or lower the settled post-admission retained memory baseline for admitted interaction
  /// layers whose raster matches @p viewport and @p surfaceFromCanvas.
  void recordSettledAdmissionMemory(const RenderViewport& viewport,
                                    const Transform2d& surfaceFromCanvas);
  /// Finish the frame after static segments are rasterized: re-check memory-grown admissions,
  /// update the split drag target, compose layers, record settled memory, and verify identity.
  void finishFrameAfterStaticSegments(Registry& registry, const RenderViewport& viewport,
                                      const Transform2d& surfaceFromCanvas,
                                      const ResolveOptions& resolveOptions,
                                      const Vector2i& currentCanvasSize);
  bool shouldRecheckInteractionHints(Registry& registry, bool firstViewport, bool surfaceChanged,
                                     bool viewportSizeChanged,
                                     const std::vector<Entity>& dirtyEntities,
                                     const std::vector<Entity>& transformDirtyEntities,
                                     bool boundsMayHaveChanged) const;
  void dropOversizedInteractionHintsForViewport(
      Registry& registry, const RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
      bool firstViewport, bool surfaceChanged, bool viewportSizeChanged,
      const std::vector<Entity>& dirtyEntities, const std::vector<Entity>& transformDirtyEntities,
      bool allowAffineDragPreview = true, bool boundsMayHaveChanged = false);
  void markDirtyStaticSegmentOrRoot(Registry& registry,
                                    const DirtyEntityInvalidation& invalidation);
  void refreshLayerRangeAndFallbacks(Registry& registry, CompositorLayer& layer);
  bool assignInteractionLayer(Registry& registry, Entity entity, InteractionHint interactionKind,
                              bool needsExclusiveLayer, bool suspendBucketAncestors);
  bool remapAncillaryInteractionEntities(const std::unordered_map<Entity, Entity>& remap);
  void invalidateMovedMandatoryLayersAfterRemap();
  /// Roll back a failed exclusive promotion before a partial tile set can be published.
  void recoverFailedExclusivePromotion();

  /// Age `pendingDemotions_` by one frame and
  /// flush any entries that hit zero. Called once per `renderFrame`
  /// before the dirty-flag snapshot so an expired demotion's
  /// `resyncSegmentsToLayerSet` runs inside the normal render's
  /// resolve+reconcile pass (one batched cost for any number of
  /// expirations in the same frame). The pending entity stays in
  /// `activeHints_` and `layers_` for the whole window - a
  /// re-`promoteEntity` for the same entity erases it from
  /// `pendingDemotions_` and reuses the cached bitmap.
  void processPendingDemotions(Registry& registry);

  /// Drop interaction hints for entities that can no longer own a safe independent layer.
  ///
  /// Demotion hysteresis deliberately keeps released drag layers alive for a short window, but an
  /// entity that just became `display:none` has left paint order. A selected entity whose ancestor
  /// just became an opacity/blend/filter/mask/isolation context must likewise rejoin that context
  /// instead of remaining extracted. An interaction layer also cannot overlap a newly assigned
  /// ancestor or descendant layer. Returns true when the layer assignment must be re-resolved and
  /// every static segment should be rebuilt.
  bool dropUnsafeInteractionHints(Registry& registry);

  /// Returns true when @p entity has a non-pending ActiveDrag interaction hint.
  bool isActiveDragTarget(Entity entity) const;

  /// Returns true when @p layer's cached bitmap can be reused across the fast-path transform
  /// delta @p bitmapEntityFromEntity without missing canvas-edge filter updates.
  bool canReuseTranslatedLayerForFastPath(Registry& registry, Entity entity,
                                          const CompositorLayer& layer,
                                          const components::RenderingInstanceComponent& instance,
                                          const RenderViewport& viewport,
                                          const Transform2d& surfaceFromCanvas,
                                          const Transform2d& bitmapEntityFromEntity) const;

  /// Returns true when @p entity's dirty flags represent only a settled transform writeback whose
  /// current translation already matches its cached unfiltered layer's active compose offset.
  bool isAlreadyComposedSettledLayerTransform(Registry& registry, Entity entity, uint16_t flags,
                                              const RenderViewport& viewport,
                                              const Transform2d& surfaceFromCanvas) const;

  /// Drops entities from the frame's dirty set when their settled transform writeback is already
  /// represented by an unfiltered, non-clipped cached layer at the same translation.
  void pruneAlreadyComposedSettledTransforms(Registry& registry, const RenderViewport& viewport,
                                             const Transform2d& surfaceFromCanvas,
                                             bool needsFullRebuild,
                                             std::vector<Entity>& dirtyEntitySnapshot,
                                             std::vector<Entity>& transformDirtyEntities,
                                             bool& hadUnrenderedChanges,
                                             bool& unrenderedNonPositionDirty);

  /// Returns true when a filtered non-interaction layer translated by @p translation after
  /// document preparation stays wholly inside `[0, viewport.size]` (with padding) at both stamp
  /// and current positions.
  bool canReuseTranslatedNonInteractionLayer(Registry& registry, const CompositorLayer& layer,
                                             const RenderViewport& viewport,
                                             const Transform2d& surfaceFromCanvas,
                                             const Vector2d& translation) const;

  /// Updates `canvasFromBitmap` for layers whose stamped transform differs from their current
  /// rendering instance transform by a pure translation, invalidating canvas-clipped filtered
  /// non-interaction layers so they re-rasterize instead of sliding a clipped bitmap.
  void updateTranslatedLayerComposeTransforms(Registry& registry, const RenderViewport& viewport,
                                              const Transform2d& surfaceFromCanvas);

  /// Returns true if the entity is currently within the layer's cached render range.
  bool layerContainsEntity(const CompositorLayer& layer, Entity entity) const;

  /// Compute the entity range for a promoted entity.
  static std::pair<Entity, Entity> computeEntityRange(Registry& registry, Entity entity);

  /// Inspect a RenderingInstanceComponent and return which fallback reasons apply.
  /// The registry is needed to reach the instance's computed style, which is
  /// where mix-blend-mode lives.
  static FallbackReason detectFallbackReasons(
      Registry& registry, const components::RenderingInstanceComponent& instance);

  /// Fast-path helper: a promoted subtree layer's root just moved by a
  /// world-space delta (translation, scale, or rotation). Descendants' local
  /// transforms are unchanged, so their world transforms change by the same
  /// delta. Pre-multiply every descendant RIC's `worldFromEntityTransform` by
  /// @p worldFromPreviousWorld - the per-frame world-from-world delta that
  /// maps a point at its previous frame's world position to its current world
  /// position - so subsequent reads (e.g. the settle re-rasterize after the
  /// drag, which draws the layer's entity range straight from the RICs, or
  /// the next frame's fast-path delta computation against a descendant-rooted
  /// layer) see up-to-date world positions. Skipping this for non-translation
  /// deltas made the settle re-raster bake the pre-gesture child positions
  /// (the "first resize of a group pops back" editor bug - see
  /// `GroupScaleDragSettleRerasterUsesCurrentChildTransforms`).
  static void propagateFastPathDeltaToSubtree(Registry& registry, Entity root,
                                              const Transform2d& worldFromPreviousWorld);

  std::reference_wrapper<SVGDocument> document_;
  std::reference_wrapper<RendererInterface> renderer_;
  /// Most recent render viewport. Used to validate remapped layer caches
  /// against the same raster geometry they were originally rendered with.
  RenderViewport lastViewport_;
  bool hasLastViewport_ = false;
  CompositorConfig config_;
  /// Shared only across synchronous draws within this controller's current work invocation.
  std::shared_ptr<components::StyleResourceBudget> styleWork_;
  LayerResolver resolver_;
  MandatoryHintDetector mandatoryDetector_;
  ComplexityBucketer complexityBucketer_;
  std::unordered_map<Entity, ScopedCompositorHint> renderTargetHints_;
  std::unordered_map<Entity, ScopedCompositorHint> activeHints_;
  /// A selected parent rendered as one layer in place of its nested mandatory child layers.
  /// The child hints are preserved and their assignments resume immediately on target switch.
  Entity exclusiveInteractionRoot_ = entt::null;
  /// Selected descendant whose optional complexity-bucket ancestors are temporarily dissolved.
  Entity selectedBucketDescendant_ = entt::null;
  Entity failedExclusiveInteractionRoot_ = entt::null;
  Vector2i failedExclusiveCanvasSize_ = Vector2i::Zero();
  Transform2d failedExclusiveSurfaceFromCanvas_;
  PromoteRefusalReason failedInteractionRefusalReason_ = PromoteRefusalReason::MemoryLimit;
  std::vector<CompositorLayer> layers_;

  /// Layer-set hysteresis. Entity → frames
  /// remaining before the demote actually fires. `demoteEntity` adds
  /// an entry here instead of running the resolver / reconcileLayers
  /// immediately; the layer + hint stay in `layers_` /
  /// `activeHints_` so a `promoteEntity` for the same entity inside
  /// the window cancels the demotion and reuses the cached
  /// bitmap/segments (no `resyncSegmentsToLayerSet` churn). The
  /// counter ages once per `renderFrame`; entries that hit zero are
  /// removed from `activeHints_` and the deferred resolver pass
  /// runs in a batch.
  std::unordered_map<Entity, uint32_t> pendingDemotions_;

public:
  /// Frames the demotion waits before actually firing. ~0.5s at 60Hz
  /// - long enough to absorb the typical "click-deselect-click"
  /// rhythm (a few hundred ms), short enough that an actual
  /// commit-to-demote stays inside one human reaction time. Public
  /// so tests can drive `renderFrame` exactly the right number of
  /// times to observe the expiry transition.
  static constexpr uint32_t kDemotionHysteresisFrames = 30;

  /// Test-only: bypass the hysteresis window and process every
  /// pending demotion immediately. Provided so unit tests can keep
  /// using the "promote → demote → assert layer gone" pattern
  /// without having to render `kDemotionHysteresisFrames` frames in
  /// the middle. Production code calls happen via the normal
  /// `renderFrame` flow, which ages the queue one frame at a time.
  void flushPendingDemotionsForTesting();

private:
  /// Cached static segments - N+1 bitmaps, one per paint-order gap between
  /// promoted layers, plus the pre-first and post-last slots. Together
  /// with `layers_` (interleaved) this reproduces the full document in
  /// correct paint order without ever baking promoted content into the
  /// static caches. Empty vector means segments need (re)rasterization.
  std::vector<RendererBitmap> staticSegments_;
  /// Completeness provenance, moved with each retained segment's payload and generation.
  std::vector<bool> staticSegmentStyleWorkIncomplete_;
  /// Optional GPU texture payloads parallel to \ref staticSegments_.
  std::vector<std::shared_ptr<const RendererTextureSnapshot>> staticSegmentTextures_;
  /// Per-segment dirty flags. When a non-promoted entity mutates we mark
  /// just the segment whose paint-order slot contains it; `rasterizeDirty
  /// StaticSegments` only re-rasterizes segments with `true` here, so the
  /// other segments (and every promoted layer bitmap) stay cached. Always
  /// kept the same size as `staticSegments_`.
  std::vector<bool> staticSegmentDirty_;
  /// Monotonic version counter per static segment, parallel to
  /// `staticSegments_`. Bumps every time a segment's bitmap is re-
  /// rasterized. Used by `snapshotTilesForUpload` to emit a stable
  /// `generation` value per tile so the editor can skip redundant
  /// GL texture uploads when a segment survived the layer-set change
  /// untouched.
  std::vector<uint64_t> staticSegmentGeneration_;
  /// Per-segment wall-clock duration (ms) of the most recent rasterize,
  /// parallel to `staticSegments_`. Diagnostic-only - surfaced via
  /// `snapshotSegmentInspectorRows` to the layer-inspector panel. Zero for
  /// slots that have never rasterized in the
  /// current session.
  std::vector<double> staticSegmentLastRasterizeMs_;
  /// Test-only static-span rasterize duration override. Production uses the
  /// steady-clock measurement so immediate/cached presentation can adapt to
  /// real render cost.
  std::optional<double> staticSpanRasterizeElapsedMsForTesting_;
  /// Test-only flag that bypasses `dropOversizedInteractionHintsForViewport`.
  bool skipInteractionBoundsRecheckForTesting_ = false;
  /// Per-segment immediate-vs-cached presentation plan, parallel to
  /// `staticSegments_` after the first segment raster pass.
  std::vector<StaticSpanPlan> staticSpanPlans_;
  /// Process-monotonic counter that seeds the `generation` of any freshly
  /// rasterized tile - both static segments (`staticSegmentGeneration_[i]`)
  /// and promoted layers (`CompositorLayer::setGeneration`). Survives
  /// layer-set shuffles AND `resetAllLayers` document replaces, so a tile id
  /// reused across a document swap never reuses a previously-published
  /// generation (which the editor's GL texture cache keys uploads on). A
  /// per-object counter would reset to 1 on replace and collide; see
  /// `CompositorLayer::setGeneration`.
  uint64_t nextTileGeneration_ = 1;
  /// Raster work charged to the current/most recent render frame.
  RenderFrameStats lastRenderFrameStats_;
  /// Boundary identity for each segment in `staticSegments_`. Segment
  /// `i`'s identity is `(left, right)` - the entity ids of the promoted
  /// layers immediately to its left and right in paint order.
  /// `entt::null` in a slot means "document start" (left of `segment[0]`)
  /// or "document end" (right of `segment[N]`). When the layer set
  /// changes (user promotes a drag target, demote on drag-end, etc.),
  /// segments whose boundary pair survives in the new layer set keep
  /// their cached bitmaps; the ones whose boundaries changed (typically
  /// the single segment that the new layer splits) get re-rasterized.
  /// This is what keeps click-to-first-pixel under the 100 ms budget
  /// when the drag target's ancestor segment would otherwise have to
  /// rebuild every cached filter / background bitmap on the first click.
  std::vector<std::pair<Entity, Entity>> staticSegmentBoundaries_;
  /// Per-segment top-left offset in canvas pixels. When the segment's
  /// paint-order range admits a tight canvas-space bound via
  /// `RendererDriver::computeEntityRangeBounds` (accounts for filter
  /// regions, isolated-layer composite halos, stroke extents, etc.),
  /// the segment is rasterized into a pixmap sized to those bounds
  /// with `Translate(-topLeft)` as the base transform. The offset
  /// tells `composeLayers` / `recomposeSplitBitmaps` where on the
  /// canvas to blit the bitmap back.
  ///
  /// `Vector2d::Zero()` means the segment was rasterized full-canvas
  /// (bounds-compute returned `nullopt`, the segment is empty, or the
  /// bounds covered too much of the canvas to be worth the tight
  /// path).
  std::vector<Vector2d> staticSegmentOffsets_;
  /// Canvas size the cached segments were rasterized at. Invalidates on
  /// zoom / window resize so stale bitmaps at the old resolution don't
  /// get composed into a new-sized canvas.
  Vector2i staticSegmentsCanvas_ = Vector2i::Zero();
  /// Number of promoted layers when segments were last rasterized. Changing
  /// the promoted set changes segment boundaries, so segments invalidate.
  size_t staticSegmentsLayerCount_ = 0;

  /// Entity tracking the active editor-promoted drag target - used by
  /// `snapshotTilesForUpload` to mark the corresponding `CompositorTile`
  /// with `isDragTarget = true`. `entt::null` when no editor-promoted
  /// drag target is active (selection-only state, no editor selection,
  /// or multiple active hints). There are no pre-flattened
  /// bg/fg bitmaps gated on this - the field only drives the tile-list
  /// drag-target flag.
  Entity splitStaticLayersEntity_ = entt::null;
  /// Canvas size bg/fg were composited at. Mirrors `staticSegmentsCanvas_`
  /// but tracks bg/fg independently so a no-op frame can skip recompositing.
  Vector2i splitStaticLayersViewport_ = Vector2i::Zero();
  /// Only payloads actually used by the current composition contribute to this decision.
  bool composedStyleWorkIncomplete_ = false;
  bool rootDirty_ = true;
  bool documentPrepared_ = false;
  /// True once `MandatoryHintDetector` and `ComplexityBucketer` have run
  /// against a populated `RenderingInstanceComponent` view. The first
  /// `renderFrame` call can't scan (RICs don't exist yet), so we defer the
  /// first scan until just after the initial `prepareDocumentForRendering`.
  bool hintsScanned_ = false;
  /// The first correct main-renderer frame has already been produced, while its offscreen retained
  /// caches are intentionally waiting for a lower-priority worker turn.
  bool firstFrameWarmupPending_ = false;
  bool offscreenSupportKnown_ = false;
  bool offscreenSupported_ = false;
  /// Single-slot pool for tile-rasterization offscreen renderers. See
  /// `acquireOffscreen`. Destroyed with the controller (one teardown per
  /// compositor lifetime instead of one per tile).
  std::unique_ptr<RendererInterface> pooledOffscreen_;
  /// Set when a tile allocation was rejected by the per-frame surface budget. The budget
  /// latches its rejection until the next frame scope, so remaining tiles skip allocation.
  bool surfaceBudgetExhaustedThisFrame_ = false;
  /// Whether a tile payload was allocated in the current frame. A budget rejection before any is
  /// the tile's own: it does not fit beside the frame target even with no other tile.
  bool tileAllocatedThisFrame_ = false;
  /// Surface bytes the frame had reserved when it attempted its first tile: its target, when the
  /// frame drew flat first, and nothing otherwise. Unset until the frame attempts a tile.
  std::optional<std::uint64_t> bytesBeforeFirstTile_;
  /// Whether this frame's compose ran and allocated its frame target.
  bool mainFrameComposedThisFrame_ = false;
  /// Whether the main frame holds a flat draw of the whole document from this frame that no
  /// compose has replaced since.
  bool flatFrameDrawnThisFrame_ = false;
  /// Consecutive frames in which the main renderer declined each static segment's texture
  /// payload; a slot stops re-rasterizing after two strikes. Sized lazily in `composeLayers`.
  std::vector<uint8_t> staticSegmentComposeDeclines_;
  /// When true, `composeLayers` skips the main-renderer draw calls while
  /// the split bg/drag/fg cache is populated - the editor reads those
  /// bitmaps directly, so the main-renderer output would go unconsumed.
  /// See `setSkipMainComposeDuringSplit`.
  bool skipMainComposeDuringSplit_ = false;

  /// Active cancellation token for the current
  /// cancellable `renderFrame` call. Empty outside the cancellable
  /// render window; `isCancelled()` returns false in that state.
  std::optional<std::reference_wrapper<const CancellationToken>> cancelToken_;

  /// Cheap inline check used by the rasterize loops in `renderFrame`.
  /// Returns false when there's no active token (the non-cancellable
  /// `renderFrame` overload) so the cancellation paths add zero cost
  /// to that hot path.
  [[nodiscard]] bool isCancelled() const {
    return cancelToken_.has_value() && cancelToken_->get().isCancelled();
  }

  /// Render live identities under document access, then discover and warm retained layers.
  void renderWithoutPromotedLayers(const RenderViewport& viewport,
                                   const Transform2d& surfaceFromCanvas,
                                   const ResolveOptions& resolveOptions, bool needsLayerPlanning);

  /// Finish a flat frame after preparation removes the final promoted layer.
  void renderAfterLastLayerRemoved(const RenderViewport& viewport,
                                   const Transform2d& surfaceFromCanvas);

  /// Publish animation hints for directly rendered elements with bound render targets, dropping
  /// hints for cleared or ineligible elements.
  void reconcileRenderTargetHints(Registry& registry);

  /// Drop held render-target hints without touching the old registry and reconcile the new one.
  void rebuildRenderTargetHints(Registry& registry);

  /// Per-layer fast path for pure `DirtyFlagsComponent::ContentFrame` marks on promoted layer
  /// roots. Marks only those layers dirty and clears the marks so preparation and segment redraws
  /// are skipped.
  bool tryContentFrameFastPath(Registry& registry, const std::vector<Entity>& dirtyEntitySnapshot);

  void renderFrameImpl(const RenderViewport& viewport, const Transform2d& surfaceFromCanvas);

  /// A complete main frame has been rendered since the last reset. Viewport changes retain it
  /// while tile-only callers re-rasterize their own payloads; snapshot callers disable the skip.
  bool mainRendererHasCachedFrame_ = false;

  FastPathCounters fastPathCounters_;

  /// Most-recent promote refusal - sticky on failure, cleared on next
  /// successful `promoteEntity`. Diagnostic only.
  PromoteRefusalReason lastPromoteRefusalReason_ = PromoteRefusalReason::None;
  Entity lastPromoteRefusalEntity_ = entt::null;
  Transform2d lastSurfaceFromCanvas_;
  bool hasLastSurfaceFromCanvas_ = false;
  Transform2d staticSegmentsSurfaceFromCanvas_;
  bool hasStaticSegmentsSurfaceFromCanvas_ = false;

  /// Entity under an active drag whose promotion was answered with
  /// `PromoteResult::OwningTilesRequired`: it moves inside a compositing ancestor's tile rather
  /// than in a layer of its own. Cleared when this entity is requested with any other hint or its
  /// active-drag request gets any other answer, when an active drag of another entity is
  /// requested, when it is demoted, or when layers are reset or remapped. A selection of another
  /// entity alongside the drag, or a frame with no promotion request at all, leaves it in place;
  /// such a frame does not continue the drag, so \ref owningTilesDragHeldThisFrame_ stays false.
  Entity owningTilesDragTarget_ = entt::null;

  /// Unmasked pieces of a masked owner layer, rasterized around a held-drag child. Each held frame
  /// rebuilds the owner's tile from them under the owner's mask, with the child's piece shifted,
  /// instead of re-rendering the owner's subtree.
  struct MaskedChildDragPieces {
    Entity owner = entt::null;   //!< Owner layer entity, the masked compositing ancestor.
    Entity target = entt::null;  //!< The dragged child.
    /// Content painted before the target's subtree; null when there is none.
    std::shared_ptr<const RendererTextureSnapshot> below;
    /// The target's subtree at the position it had when the pieces were drawn.
    std::shared_ptr<const RendererTextureSnapshot> targetPiece;
    /// Content painted after the target's subtree; null when there is none.
    std::shared_ptr<const RendererTextureSnapshot> above;
    /// Owner-bitmap-from-canvas transform of the owner tile the pieces were drawn for.
    Transform2d ownerBitmapFromCanvas;
    /// Owner-bitmap-from-target-entity transform when `targetPiece` was drawn.
    Transform2d ownerBitmapFromTargetAtStamp;
    /// Owner tile size the pieces were drawn at.
    Vector2i ownerSize = Vector2i::Zero();
    /// Canvas size and surface transform the pieces were drawn under.
    Vector2i canvasSize = Vector2i::Zero();
    Transform2d surfaceFromCanvas;
    /// Owner payload generation the pieces describe; any other raster of the owner invalidates
    /// them.
    uint64_t ownerGeneration = 0;
    /// True once the owner's tile has been rebuilt from the pieces, so it must render from source
    /// again when the drag ends.
    bool composed = false;
    /// Aggregate completeness of the retained below/target/above pieces.
    bool styleWorkIncomplete = false;
  };
  std::optional<MaskedChildDragPieces> maskedChildDragPieces_;
  /// Held-drag target whose owner tile could not be rebuilt from pieces; the rest of its drag
  /// keeps the full render.
  Entity maskedChildDragRefused_ = entt::null;
  /// Entities promoted with an active-drag hint since the last frame.
  std::vector<Entity> activeDragPromotesSinceFrame_;
  /// Whether the current frame continues the owning-tiles drag: its target, and no other entity,
  /// was promoted with an active-drag hint since the previous frame. Only such a frame may be
  /// presented from tiles without a split.
  bool owningTilesDragHeldThisFrame_ = false;
};

}  // namespace donner::svg::compositor
