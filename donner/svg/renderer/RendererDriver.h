#pragma once
/// @file

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/FontResourceGraph.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shape/BoundsGeometry.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StylePassScheduler.h"
#include "donner/svg/core/MarkerOrient.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/renderer/RenderSnapshot.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/common/RenderingInstanceView.h"

namespace donner::svg {

class SVGDocument;
namespace components {
class StyleResourceBudget;
struct ComputedStyleComponent;
struct LoadedImageComponent;
struct LoadedSVGImageComponent;
struct MaskComponent;
}  // namespace components

struct RendererDriverTextFrameCache;

/**
 * Backend-agnostic renderer driver that prepares documents for rendering and
 * emits drawing commands through a \ref RendererInterface implementation.
 */
class RendererDriver {
public:
  /// Aggregate limits for frame-wide filter graph preparation and feImage snapshots.
  static constexpr std::size_t kMaximumPreparedFilterGraphs =
      RendererFilterPreparationBudget::kMaximumGraphs;

  /// Maximum filter nodes admitted during render preparation.
  static constexpr std::size_t kMaximumPreparedFilterNodes =
      RendererFilterPreparationBudget::kMaximumNodes;

  /// Maximum decoded filter-image bytes admitted during preparation.
  static constexpr std::uint64_t kMaximumPreparedFilterImageBytes =
      RendererFilterPreparationBudget::kMaximumImageBytes;

  /// Maximum filter materialization bytes admitted during preparation.
  static constexpr std::uint64_t kMaximumPreparedFilterMaterializationBytes =
      RendererFilterPreparationBudget::kMaximumMaterializationBytes;

  /// Maximum retained filter payload bytes admitted during preparation.
  static constexpr std::uint64_t kMaximumPreparedFilterPayloadBytes =
      RendererFilterPreparationBudget::kMaximumPayloadBytes;

  /// Maximum shadow entities admitted for prepared filter content.
  static constexpr std::size_t kMaximumPreparedFilterShadowEntities =
      RendererFilterPreparationBudget::kMaximumShadowEntities;
  /// Clip-path shapes copied per frame.
  static constexpr std::size_t kMaximumClipGeometryPaths = 1024;
  /// Per-frame limits on clip-path geometry copies, independent of the text budget's.
  static constexpr RendererTextMaterializationBudget::Cost kClipGeometryCopyLimits{
      .uniqueOutlines = kMaximumClipGeometryPaths,
      .commands = 4 * 1024 * 1024,
      .points = 8 * 1024 * 1024,
      .bytes = 64ULL * 1024 * 1024,
      .decodeWork = 64 * 1024 * 1024};
  /// Per-frame aggregate work budget for CPU rasterization of CSS mask image layers
  /// (charged as `pixels * stopCount` across all masked elements and sub-documents in a frame).
  static constexpr std::uint64_t kMaxCssMaskRasterWorkUnitsPerFrame =
      RendererCssMaskRasterWorkBudget::kMaxWorkUnitsPerFrame;

  /// Alias for the frame-shared CPU CSS mask rasterization work budget.
  using CssMaskRasterWorkBudget = RendererCssMaskRasterWorkBudget;

  /// Optional diagnostics for structured fuzzers and embedders auditing rejected preparation.
  struct SecurityStats {
    std::size_t clipGeometryPathsPreflighted = 0;
    bool clipGeometryCopyRejected = false;
    bool cssMaskRasterRejected = false;
    /// Instances scanned or skipped while measuring scale-invariant range bounds, with repeats.
    std::size_t boundsInstancesReached = 0;
    /// Clip records expanded while measuring scale-invariant range bounds.
    std::size_t clipBoundsPathsExpanded = 0;
    std::size_t filterPreparationAttempts = 0;
    std::size_t preparedFilterGraphs = 0;
    std::size_t preparedFilterNodes = 0;
    std::uint64_t preparedFilterImageBytes = 0;
    std::uint64_t preparedFilterMaterializationBytes = 0;
    std::uint64_t preparedFilterPayloadBytes = 0;
    std::size_t preparedFilterShadowEntities = 0;
    bool filterPreparationRejected = false;
    components::FontResourceGraphCache::Stats nestedFontResources;
  };

  /// CPU preparation work performed by this driver, for text-effect regression tests.
  struct TextPreparationStats {
    /// Full text-root layout/style preparations across rendered frames.
    std::size_t fullElementStylePasses = 0;
    /// Span entries visited while resolving renderer-facing paints and decoration.
    std::size_t spanStyleVisits = 0;
    /// Host font overlays built for external-use occurrences; one per host and frame.
    std::size_t hostFontOverlayBuilds = 0;
  };

  /// Cumulative text preparation work for this driver's lifetime.
  [[nodiscard]] TextPreparationStats textPreparationStatsForTesting() const {
    return textPreparationStats_;
  }

  /**
   * Create a renderer driver that will forward traversal output to the given
   * backend implementation.
   *
   * @param renderer Backend receiving prepared draw calls.
   * @param verbose Whether to emit verbose diagnostics, including printing render warnings to
   *   stderr when no @p warningSink is given.
   * @param securityStats Optional preparation diagnostics destination.
   * @param externalUseStyleWork Optional shared owner-frame work admission context. Current-frame
   * callers share one fresh context for every backend beginFrame/endFrame pair; persistent drivers
   * must establish an OwnerScope on that context or be reconstructed for the next frame.
   * @param scheduler Optional scheduler borrowed for document preparation. It must outlive the
   * driver.
   * @param warningSink Optional destination for warnings found while preparing and drawing
   *   documents. When null, warnings are printed to stderr in verbose mode and discarded
   *   otherwise; \ref drawDocumentIntoCurrentFrame always discards them. Must outlive the driver.
   *   A call that takes the document's access itself delivers its warnings at its end, after it has
   *   released that access.
   */
  explicit RendererDriver(
      RendererInterface& renderer, bool verbose = false, SecurityStats* securityStats = nullptr,
      std::shared_ptr<components::StyleResourceBudget> externalUseStyleWork = nullptr,
      ParseWarningSink* warningSink = nullptr, StylePassScheduler scheduler = {});

  ~RendererDriver();

  /**
   * Render the given \ref SVGDocument using the configured backend.
   */
  void draw(SVGDocument& document);

  /**
   * Acquire write access to \p document after prefetching any pending external resources outside
   * document write access when \p document uses \ref ThreadingMode::ConcurrentDom and this thread
   * does not already hold access.
   *
   * When the check finds no uncached external URLs, the returned write guard remains held with no
   * lock gap before preparation.
   *
   * @param document Document to lock and prefetch for.
   * @param shouldCancel Optional cancellation callback polled between fetch batches.
   * @param warningSink Optional buffered warning sink (must be safe to write under write access,
   *   such as \ref DeferredWarnings).
   * @return Held write access, or `std::nullopt` if cancelled.
   */
  [[nodiscard]] static std::optional<DocumentWriteAccess> acquireWriteAccessWithPrefetchedResources(
      SVGDocument& document, const std::function<bool()>& shouldCancel = {},
      ParseWarningSink* warningSink = nullptr);

  /**
   * Collect the next batch of uncached external resources for \p document while the caller already
   * holds document write access. Used by multi-document renderers (such as atlas rendering) to
   * avoid releasing locks out of order or introducing a check-then-render gap.
   *
   * When all imports are cached, cached `@import`s are installed before inspecting fonts so
   * imported `@font-face` rules are discovered.
   *
   * @param document Document whose write lock is currently held.
   * @param warningSink Optional buffered warning sink.
   * @param fontWarnings Optional sink accumulating font warnings to merge only once no fetches
   *   remain.
   * @return Pending batch to fetch outside document locks, or an empty batch when ready to render.
   */
  [[nodiscard]] static components::ResourceManagerContext::PendingExternalFetches
  collectPendingExternalResources(SVGDocument& document, ParseWarningSink* warningSink = nullptr,
                                  ParseWarningSink* fontWarnings = nullptr);

  /**
   * Render the given \ref SVGDocument into @p viewport after applying
   * @p surfaceFromCanvas to every canvas-space draw command.
   *
   * This is used by editor-style camera rendering: SVG layout can still use
   * the document's semantic full canvas, while the backend only allocates the
   * visible output surface.
   *
   * @param document Document to render.
   * @param viewport Output viewport for the backend frame.
   * @param surfaceFromCanvas Transform from document canvas coordinates to the
   *   output surface.
   */
  void draw(SVGDocument& document, const RenderViewport& viewport,
            const Transform2d& surfaceFromCanvas);

  /// Optional per-phase wall-clock timings captured by \ref drawInterruptibly.
  struct InterruptibleDrawTimings {
    /// Time spent preparing the document for rendering, in milliseconds.
    double prepareMs = 0.0;
    /// Time spent drawing the prepared entity range, in milliseconds.
    double drawMs = 0.0;
  };

  /**
   * Prepare and render a document while polling @p shouldCancel during preparation and between
   * rendered entities.
   *
   * The document write guard and renderer frame are always balanced before this method returns.
   * A cancelled partial frame is safe for a background worker to discard.
   *
   * @param document Document to render.
   * @param viewport Output viewport for the backend frame.
   * @param surfaceFromCanvas Transform from document canvas coordinates to the output surface.
   * @param shouldCancel Cancellation callback polled during preparation and entity traversal.
   * @param timings Optional destination for prepare/draw wall-clock timings.
   * @return True when the complete document rendered, false when cancellation stopped work.
   */
  [[nodiscard]] bool drawInterruptibly(SVGDocument& document, const RenderViewport& viewport,
                                       const Transform2d& surfaceFromCanvas,
                                       const std::function<bool()>& shouldCancel,
                                       InterruptibleDrawTimings* timings = nullptr);

  /**
   * Capture an immutable render snapshot from the given \ref SVGDocument.
   *
   * Snapshot capture prepares the live render tree under document access, then
   * records backend-agnostic draw commands that can be replayed after access is
   * released.
   *
   * @param document Document to snapshot.
   */
  [[nodiscard]] RenderSnapshot captureRenderSnapshot(SVGDocument& document);

  /**
   * Replay an already-captured render snapshot into the configured backend.
   *
   * @param snapshot Snapshot to render.
   */
  void draw(const RenderSnapshot& snapshot);

  /**
   * Render a range of entities from an already-prepared document's render tree.
   * The document must have been prepared via RendererUtils::prepareDocumentForRendering()
   * before calling this method.
   *
   * @param registry The registry containing the prepared render tree.
   * @param firstEntity First entity in the range to render (inclusive).
   * @param lastEntity Last entity in the range to render (inclusive).
   * @param viewport Viewport for the render pass.
   * @param surfaceFromCanvas Transform that maps canvas coords to the render
   *     surface (`Translate(-topLeft)` for tight-bounded compositor segments,
   *     identity for full-canvas layers/segments). Named with `destFromSource`
   *     convention; composed with each entity's `worldFromEntityTransform` as
   *     `worldFromEntityTransform * surfaceFromCanvas` (donner's left-first
   *     `operator*`: "apply entity-to-canvas, then canvas-to-surface").
   */
  void drawEntityRange(Registry& registry, Entity firstEntity, Entity lastEntity,
                       const RenderViewport& viewport, const Transform2d& surfaceFromCanvas);

  /**
   * Draw documents as having no canvas of their own, so a root `background-color` is not painted.
   * An OpenType SVG glyph document is drawn this way: it is a glyph, not a page.
   *
   * @param withoutCanvas True to skip the root canvas background in every later draw.
   */
  void setDrawsWithoutCanvas(bool withoutCanvas) { drawingWithoutCanvas_ = withoutCanvas; }

  /**
   * Render a prepared entity range while polling @p shouldCancel between shapes.
   *
   * The renderer frame is always balanced and ended before this method returns. A cancelled
   * partial frame is safe to discard, which lets editor workers release their document guard
   * without waiting for an entire complex compositor segment to finish.
   *
   * @return True when the complete range was rendered, false when cancellation stopped traversal.
   */
  [[nodiscard]] bool drawEntityRangeInterruptibly(Registry& registry, Entity firstEntity,
                                                  Entity lastEntity, const RenderViewport& viewport,
                                                  const Transform2d& surfaceFromCanvas,
                                                  const std::function<bool()>& shouldCancel);

  /**
   * Render a range of entities into the renderer's already-active frame.
   *
   * This is the current-frame form of \ref donner::svg::RendererDriver::drawEntityRange
   * "drawEntityRange": the caller owns `RendererInterface::beginFrame()` / `endFrame()`, and this
   * method only emits the entity-range draw commands. It is used by the compositor when an
   * immediate-mode span should be drawn directly into the composition render
   * target instead of first being rasterized into an offscreen tile.
   *
   * @param registry The registry containing the prepared render tree.
   * @param firstEntity First entity in the range to render (inclusive).
   * @param lastEntity Last entity in the range to render (inclusive).
   * @param viewport Viewport for the active render pass.
   * @param surfaceFromCanvas Transform that maps canvas coords to the active
   *     render surface.
   */
  void drawEntityRangeIntoCurrentFrame(Registry& registry, Entity firstEntity, Entity lastEntity,
                                       const RenderViewport& viewport,
                                       const Transform2d& surfaceFromCanvas);

  /**
   * Render a prepared entity range into the active frame while polling for cancellation.
   *
   * This is the interruptible form of \ref drawEntityRangeIntoCurrentFrame. The caller still owns
   * the renderer frame and may discard its partial output when this returns false.
   *
   * @param registry The registry containing the prepared render tree.
   * @param firstEntity First entity in the range to render (inclusive).
   * @param lastEntity Last entity in the range to render (inclusive).
   * @param viewport Viewport for the active render pass.
   * @param surfaceFromCanvas Transform from canvas coordinates to the active surface.
   * @param cullingBounds Surface-space bounds that can receive new pixels.
   * @param shouldCancel Called between prepared entities; true stops traversal.
   * @return True when the complete range was rendered.
   */
  [[nodiscard]] bool drawEntityRangeIntoCurrentFrameInterruptibly(
      Registry& registry, Entity firstEntity, Entity lastEntity, const RenderViewport& viewport,
      const Transform2d& surfaceFromCanvas, const Box2d& cullingBounds,
      const std::function<bool()>& shouldCancel);

  /**
   * Draw caller-supplied content under one entity's mask, into the renderer's already-active
   * frame.
   *
   * Replays the mask pass the entity would get in a range draw: the mask region, the mask content
   * and its coverage mode. Between `RendererInterface::transitionMaskToContent()` and
   * `RendererInterface::popMask()` it calls @p drawContent with the renderer transform reset to
   * identity, so the callback draws in surface pixels. The entity's own opacity, blend mode,
   * clip-path and filter are not applied; callers use this only for entities whose mask is their
   * sole compositing context.
   *
   * @param registry The registry containing the prepared render tree.
   * @param maskedEntity Entity whose `RenderingInstanceComponent` carries the mask.
   * @param viewport Viewport for the active render pass.
   * @param surfaceFromCanvas Transform that maps canvas coords to the active render surface.
   * @param drawContent Draws the masked content; returns false if any draw failed.
   * @return False, with nothing drawn, when the entity has no renderable mask; otherwise the
   *     result of @p drawContent.
   */
  [[nodiscard]] bool drawUnderEntityMaskIntoCurrentFrame(Registry& registry, Entity maskedEntity,
                                                         const RenderViewport& viewport,
                                                         const Transform2d& surfaceFromCanvas,
                                                         const std::function<bool()>& drawContent);

  /**
   * Prepare and draw a whole document into the renderer's already-open frame,
   * using the same main-entity selection as `drawInterruptibly` (traversal
   * order, offscreen feImage shadow entities excluded). Use this instead of
   * deriving an entity range by hand: a range computed from a different
   * ordering can cross `drawEntityRange`'s first/last walk and unbalance
   * layer bookkeeping.
   *
   * The caller owns beginFrame/endFrame and holds the document's write access.
   *
   * @param document Document to draw; prepared for rendering by this call.
   * @param viewport Viewport for the active render pass.
   * @param surfaceFromCanvas Transform that maps canvas coords to the active
   *     render surface.
   */
  void drawDocumentIntoCurrentFrame(SVGDocument& document, const RenderViewport& viewport,
                                    const Transform2d& surfaceFromCanvas);

  /// Skip fully off-viewport path leaves before resolving paint and clip resources. Enabled only
  /// for bounded damage renders after their caller rules out nonlocal effects in the owner tree.
  void setConservativeEarlyLeafCulling(bool enabled) { earlyLeafViewportCulling_ = enabled; }

  /// Opt in only for a fresh cropped damage render with normal blending and no filters.
  void setDamageMaskElisionEnabled(bool enabled) { damageMaskElisionEnabled_ = enabled; }

  /// Defer @p entity's root opacity (when in `(0, 1)` with normal blend mode) out of the offscreen
  /// render pass so the compositor can apply it once during final layer composition.
  void setDeferredRootOpacityEntity(Entity entity) { deferredRootOpacityEntity_ = entity; }

  /// Opacity deferred from the root entity configured via \ref setDeferredRootOpacityEntity during
  /// the most recent entity-range draw (`1.0` when no root opacity was deferred).
  [[nodiscard]] double deferredRootOpacity() const { return deferredRootOpacity_; }

  /**
   * Draw order of the last instance among the mask, marker and pattern content drawn for an
   * instance, or the instance's own draw order when it draws none. That content is instantiated
   * after the instance, so it can follow the last entity of the instance's own subtree in paint
   * order. A caller that slices paint order around an instance must keep that content with it:
   * drawn as a range of its own, it would paint as ordinary content.
   *
   * @param registry Registry holding the rendering instances.
   * @param instance Instance to inspect.
   */
  [[nodiscard]] static int LastDrawOrderOfDrawnContent(
      Registry& registry, const components::RenderingInstanceComponent& instance);

  /**
   * Canvas rectangle, in canvas coordinates, of the root background that an entity range
   * beginning at @p firstEntity paints into the root element group. The root's own effects may
   * reduce what reaches the output. Empty when the range begins below the root or the root paints
   * no background.
   *
   * @param registry Registry holding the document.
   * @param firstEntity First entity of the range.
   */
  [[nodiscard]] static std::optional<Box2d> CanvasBackgroundRect(Registry& registry,
                                                                 Entity firstEntity);

  /**
   * Rectangle that the raster or SVG image of an `<image>` instance paints, in the coordinates of
   * the instance: the image as placed by `preserveAspectRatio`, clipped to the viewport of the
   * element. Empty when the instance draws no image.
   *
   * @param registry Registry holding the prepared document.
   * @param entity Entity holding the rendering instance.
   * @param instance Instance to inspect.
   */
  [[nodiscard]] static std::optional<Box2d> ImagePaintedRect(
      Registry& registry, Entity entity, const components::RenderingInstanceComponent& instance);

  /// Controls visibility and transform handling when computing an entity range's bounds.
  struct EntityRangeBoundsOptions {
    /// Ordinary scene tiles are bounded by the current raster viewport. A selected drag tile may
    /// retain geometry outside it so those pixels can move into view without another raster pass.
    bool clipToCanvas = true;
    /// A mask can remove source pixels but cannot expand their geometric extent. When enabled,
    /// accumulate the unmasked geometry as a conservative upper bound instead of giving up.
    bool allowMaskSuperset = false;
    /// Optional output flag set to `true` when `computeEntityRangeBounds` returned `std::nullopt`
    /// because an entity uses unmodeled/unbounded content or the viewport is invalid, and `false`
    /// when the range was bounded (including an empty range that draws no pixels).
    bool* outUnknown = nullptr;
  };

  /**
   * Compute the canvas-space bounding box of every pixel a subsequent
   * `drawEntityRange(registry, firstEntity, lastEntity, viewport,
   * baseTransform)` call would write to. Runs the same entity traversal
   * as `drawEntityRange` but with a bounds-accumulating visitor; no
   * side effects on the renderer or registry.
   *
   * The bounds include the effect of:
   *   - Per-entity transforms (including the base transform).
   *   - Filter regions (via `computeFilterRegion`; the filter's output
   *     rectangle is taken as the entity subtree's contribution).
   *   - Stroke widths on stroked paths (expanded by `strokeWidth / 2`
   *     plus a miter margin).
   *   - Isolated layers - child bounds accumulate into the parent.
   *   - Clip-rects (intersect, shrink only).
   *
   * Returns `std::nullopt` when:
   *   - The range is empty / renders nothing.
   *   - Any entity uses a bound-expander the visitor doesn't yet model
   *     precisely (text, marker geometry, images, external `<use>`
   *     content, and masks unless `allowMaskSuperset` is set) and no
   *     filter region bounds it. Callers must treat `nullopt` as "fall
   *     back to full-canvas render", NOT as "empty segment"; the
   *     compositor refuses an interaction promotion of such a range,
   *     since its layer must hold the complete raster.
   *
   * Safe to call on a `RendererDriver` whose renderer holds persistent
   * state - the traversal never invokes renderer methods.
   */
  [[nodiscard]] std::optional<Box2d> computeEntityRangeBounds(Registry& registry,
                                                              Entity firstEntity, Entity lastEntity,
                                                              const RenderViewport& viewport,
                                                              const Transform2d& surfaceFromCanvas);

  /**
   * Compute conservative canvas-space bounds of a prepared entity range that remain valid when
   * the same range is later drawn under any uniform or per-axis scale, without a renderer.
   *
   * Subtree bounds are intersected with enclosing viewport clip rectangles, `clip-path` geometry,
   * and `<mask>` regions and content bounds. The result is unknown, and no bounds are returned,
   * when the range or a referenced mask holds text, an image, marker geometry, external `<use>`
   * content, a filtered element, or a painted stroke whose width does not scale with its geometry,
   * when its `clip-path` geometry is past \ref kClipGeometryCopyLimits, or when the scan reaches
   * its fixed work limit.
   * Bounds are exact unions of path boxes and stroke reach: nothing is padded.
   *
   * @param registry Registry containing the prepared render tree.
   * @param firstEntity First entity in the traversal range.
   * @param lastEntity Last entity in the traversal range.
   * @param outUnknown Set when some content in the range could not be bounded.
   * @param securityStats Optional diagnostics destination for the work the scan did.
   * @return The bounds, or no value when the range draws nothing or is unknown.
   */
  [[nodiscard]] static std::optional<Box2d> ComputeScaleInvariantRangeBounds(
      Registry& registry, Entity firstEntity, Entity lastEntity, bool& outUnknown,
      SecurityStats* securityStats = nullptr);

  /// Compute conservative range bounds with explicit clipping and mask policy; no value requires
  /// full-canvas fallback.
  /// @param registry Registry containing the prepared render tree.
  /// @param firstEntity First entity in the traversal range.
  /// @param lastEntity Last entity in the traversal range.
  /// @param viewport Viewport for the bounds calculation.
  /// @param surfaceFromCanvas Transform from canvas to destination-surface coordinates.
  /// @param options Clipping and conservative-mask policies.
  [[nodiscard]] std::optional<Box2d> computeEntityRangeBounds(Registry& registry,
                                                              Entity firstEntity, Entity lastEntity,
                                                              const RenderViewport& viewport,
                                                              const Transform2d& surfaceFromCanvas,
                                                              EntityRangeBoundsOptions options);

  /**
   * Capture a snapshot from the underlying backend after rendering.
   */
  [[nodiscard]] RendererBitmap takeSnapshot() const;

private:
  /**
   * Resolve and pre-render the filter graph for every entity with a resolved filter in `entities`,
   * caching each result in \ref preparedFilterGraphs_. Must be called BEFORE any `traverse` pass
   * so that `traverse` does not mutate \ref components::RenderingInstanceComponent storage while
   * iterating it (which would invalidate iterators and references held by the traverse loop).
   *
   * `entities` is the ordered snapshot of main-tree entities that will be rendered. The pre-pass
   * iterates this list rather than a live view so it is robust against storage mutation caused by
   * `preRenderFeImageFragments` (which creates offscreen shadow trees and globally sorts the
   * `RenderingInstanceComponent` pool).
   */
  void prepareFilterGraphs(Registry& registry, std::span<const Entity> entities);
  bool configureFilterStages(std::vector<components::FilterGraph>& stages, const Box2d& viewBox,
                             const std::optional<Box2d>& elementBounds);
  bool materializeFilterStages(std::vector<components::FilterGraph>& stages, Registry& registry,
                               Entity entity);
  const components::RenderingInstanceComponent* beginPreparingFilterEntity(Registry& registry,
                                                                           Entity entity);
  bool reservePreparedFilterGraph(const components::FilterGraph& filterGraph);
  bool reservePreparedFilterMaterialization(const components::FilterGraph& filterGraph);
  std::optional<std::uint64_t> reservePreparedFilterImage(Vector2i size);
  bool reservePreparedFilterShadowTree(Registry& registry, Entity targetEntity);
  std::shared_ptr<const std::vector<std::uint8_t>> adoptPreparedFilterSnapshot(
      RendererBitmap snapshot, std::uint64_t reservedBytes, Registry& registry);
  /**
   * Store the raster \p offscreen just finished on \p image. A renderer that composites texture
   * snapshots keeps it as a texture on the GPU, charged to the document's computed-filter budget;
   * any other renderer reads it back to CPU pixels. A capture or admission that fails leaves the
   * image empty, so it paints transparent.
   *
   * @param offscreen Renderer whose ended frame holds the raster.
   * @param image Primitive that receives the raster.
   * @param reservedBytes Bytes the frame's preparation budget reserved for the raster.
   * @param registry Registry of the document being prepared.
   */
  void adoptPreparedFilterRaster(RendererInterface& offscreen,
                                 components::filter_primitive::Image& image,
                                 std::uint64_t reservedBytes, Registry& registry);
  using RendererFilterImageCacheKey = renderer_detail::RendererFilterImageCacheKey;
  using RendererFilterPreparedImage = renderer_detail::RendererFilterPreparedImage;

  struct PreparedFilterImageCacheWrite {
    RendererFilterImageCacheKey key;
    RendererFilterPreparedImage image;
    std::uint64_t bytes = 0;
  };
  struct PreparedFilterImageDependencyObservation {
    std::weak_ptr<const void> rootDocument;  ///< Immediate source the candidate key covers.
    bool cannotReuse = false;  ///< Revision drift, a descendant document or borrowed styles.
  };
  [[nodiscard]] std::optional<RendererFilterPreparedImage> findPreparedFilterImage(
      const RendererFilterImageCacheKey& key);
  void stagePreparedFilterImage(RendererFilterImageCacheKey key, RendererFilterPreparedImage image,
                                std::uint64_t bytes);
  [[nodiscard]] bool beginPreparedFilterImageCacheWrites();
  void finishPreparedFilterImageCacheWrites(bool commit, bool ownsCacheWrites);
  [[nodiscard]] bool reusePreparedFilterImage(const RendererFilterImageCacheKey& key,
                                              components::filter_primitive::Image& image);
  void publishPreparedFilterImage(RendererFilterImageCacheKey key,
                                  const components::filter_primitive::Image& image,
                                  std::uint64_t bytes);
  [[nodiscard]] bool beginPreparedFilterImageDependencyObservation(
      PreparedFilterImageDependencyObservation& observation);
  void finishPreparedFilterImageDependencyObservation(
      PreparedFilterImageDependencyObservation& observation, bool ownsObservations);
  void finishPreparedFilterImageCandidate(PreparedFilterImageDependencyObservation& observation,
                                          bool ownsObservations, RendererFilterImageCacheKey key,
                                          const components::filter_primitive::Image& image,
                                          std::uint64_t bytes);
  void observePreparedFilterImageDocument(const std::weak_ptr<const void>& document);

  /// Return prepared stages whose storage remains valid until the next preparation pass.
  /// A missing entry indicates preparation failed; an empty vector disables filtering.
  const std::vector<components::FilterGraph>* preparedFilterStagesFor(Entity entity) const;
  /// Pushes \p entity's prepared filter stages, outermost first. \p elementLayers counts the
  /// isolated and mask layers \p entity pushed before them, which a stage reading the backdrop
  /// skips together with the stages that wrap it.
  void pushFilterStages(Entity entity, std::uint32_t elementLayers);
  void popFilterStages(std::size_t count);

  void drawPreparedDocument(SVGDocument& document);
  void drawPreparedDocument(SVGDocument& document, const RenderViewport& viewport,
                            const Transform2d& surfaceFromCanvas);
  void resetOwnedSecurityBudgets();
  [[nodiscard]] bool drawPreparedEntityRange(Registry& registry, Entity firstEntity,
                                             Entity lastEntity,
                                             const std::function<bool()>& shouldCancel);
  int renderRangeMask(RenderingInstanceView& view, Registry& registry,
                      const components::RenderingInstanceComponent& instance,
                      const components::ComputedStyleComponent& style, Entity entity, Entity first,
                      Entity last);
  [[nodiscard]] bool skipOpaqueDamageMask(RenderingInstanceView& view, Registry& registry,
                                          const components::RenderingInstanceComponent& instance);
  /// Clip \p instance and its subtree to the viewport it establishes. Returns whether a clip was
  /// pushed. `overflow` clips the content that the instance's filter, clip path, mask and opacity
  /// apply to, so push it after those layers and pop it before them. The document's root gets its
  /// clip from \ref resolveElementClip instead.
  [[nodiscard]] bool pushViewportClip(Registry& registry,
                                      const components::RenderingInstanceComponent& instance);
  void traverse(RenderingInstanceView& view, Registry& registry);
  void traverseRange(RenderingInstanceView& view, Registry& registry, Entity startEntity,
                     Entity endEntity);
  void skipUntil(RenderingInstanceView& view, Entity endEntity);
  /// Skip a subtree that will not be drawn, together with the mask, marker and pattern content its
  /// instances draw, which can be instantiated after the subtree's last entity.
  void skipDrawnContent(RenderingInstanceView& view, Registry& registry,
                        const components::SubtreeInfo& subtree);
  /// After a shape draws its markers, skip the inline marker subtrees it instantiated, including
  /// nested markers and the pattern and mask content their elements draw.
  void skipInlineMarkerContent(RenderingInstanceView& view, Registry& registry,
                               const components::RenderingInstanceComponent& instance);
  /// For a shape the traversal does not draw (hidden, hidden by its filter, or culled), skip the
  /// inline marker content it instantiated; a drawn shape does this in drawMarkers.
  void skipUndrawnMarkerContent(RenderingInstanceView& view, Registry& registry,
                                const components::RenderingInstanceComponent& instance,
                                bool filterHidesElement, bool cullDraw);
  /// Draw a shape's fill, stroke, and markers honoring the resolved `paint-order`
  /// property. `paint` is the shape's resolved paint state; `drawFillComponent` /
  /// `drawStrokeComponent` are toggled per pass so a single shape draw emits one
  /// paint component at a time.
  void drawPathWithPaintOrder(RenderingInstanceView& view, Registry& registry,
                              const components::RenderingInstanceComponent& instance,
                              const components::ComputedPathComponent& path,
                              const components::ComputedStyleComponent& style,
                              const PaintParams& paint, const Transform2d& deviceFromLocalForShape);
  /// Draw a `vector-effect: non-scaling-stroke` stroke by transforming the centerline into host
  /// (root canvas) space and stroking it there, so an anisotropic CTM or shear cannot distort the
  /// width or dash geometry. \p strokePaint is the shape's paint with only the stroke component
  /// enabled. Leaves the renderer transform on the shape's own
  /// `worldFromEntity * surfaceFromCanvas`, so a following fill pass draws in the shape's space.
  void drawHostSpaceStroke(const components::RenderingInstanceComponent& instance,
                           const components::ComputedPathComponent& path,
                           const PathShape& pathShape, const PaintParams& strokePaint);
  void drawMarkers(RenderingInstanceView& view, Registry& registry,
                   const components::RenderingInstanceComponent& instance,
                   const components::ComputedPathComponent& path,
                   const components::ComputedStyleComponent& style);
  void drawMarker(RenderingInstanceView& view, Registry& registry,
                  const components::RenderingInstanceComponent& instance,
                  const components::ResolvedMarker& marker, const Vector2d& vertexPosition,
                  const Vector2d& direction, MarkerOrient::MarkerType markerOrientType,
                  const components::ComputedStyleComponent& style);
  /// Render one mask occurrence while preserving the caller's cursor for shared content.
  void renderMaskContents(RenderingInstanceView& view, Registry& registry,
                          const components::RenderingInstanceComponent& instance,
                          const components::ResolvedMask& mask, const Box2d& shapeLocalBounds);
  int renderMask(RenderingInstanceView& view, Registry& registry,
                 const components::RenderingInstanceComponent& instance,
                 const components::ResolvedMask& mask);
  int renderSingleMaskElement(RenderingInstanceView& view, Registry& registry,
                              const components::RenderingInstanceComponent& instance,
                              const components::ResolvedMask& mask);
  int renderCssImageMask(Registry& registry, const components::RenderingInstanceComponent& instance,
                         std::span<const components::ResolvedMaskLayer> layers,
                         const Box2d& fillBox, const Box2d& strokeBox,
                         const Transform2d& surfaceFromEntity);
  void replayMaskSubtree(RenderingInstanceView& view, Registry& registry,
                         const components::SubtreeInfo& subtree, const Box2d& bounds);
  bool renderMaskLayerIntoActiveTarget(RenderingInstanceView& view, Registry& registry,
                                       const components::RenderingInstanceComponent& instance,
                                       const components::ResolvedMaskLayer& layer,
                                       const Box2d& fillBox, const Box2d& strokeBox,
                                       const Box2d& coverRect,
                                       const Transform2d& surfaceFromEntity);
  int renderMultiLayerMask(RenderingInstanceView& view, Registry& registry,
                           const components::RenderingInstanceComponent& instance,
                           const components::ResolvedMask& mask, const Box2d& fillBox,
                           const Box2d& strokeBox, const Transform2d& surfaceFromEntity);
  void skipAheadMaskSubtrees(RenderingInstanceView& view, Registry& registry,
                             const components::RenderingInstanceComponent& instance,
                             const components::ResolvedMask& mask);
  /// The surface that the content of a pattern tile is drawn into, in tile units.
  struct PatternTileSurface {
    Box2d visibleBounds;              ///< Bounds outside which content is not drawn.
    Transform2d surfaceFromCanvas;    ///< Transform from the pattern's content.
    Vector2d rasterFromSurfaceScale;  ///< Raster pixels per tile unit.
  };
  /// Render a pattern tile's content subtree into \p surface with \p pattern on the active chain.
  void renderPatternTileContents(RenderingInstanceView& view, Registry& registry, Entity pattern,
                                 const components::SubtreeInfo& subtree, bool subtreeAhead,
                                 const PatternTileSurface& surface);
  /// One pattern tile and its content, placed for one paint.
  struct PlacedPatternTile {
    Entity pattern;                   ///< The pattern element.
    components::SubtreeInfo subtree;  ///< The content.
    bool subtreeAhead;                ///< Whether the view has not passed the content yet.
    Box2d bounds;                     ///< Tile bounds at the origin.
    Transform2d tileFromContent;      ///< Transform from the content to the tile.
    Transform2d targetFromPattern;    ///< Transform from the tile to the painted element.
  };
  /// Render \p tile, or the part of the pattern that \p instance can show when the tile is too
  /// large. Ends with the pattern still open in the renderer.
  /// @return False if the renderer refused it and nothing was drawn.
  bool drawPatternTile(RenderingInstanceView& view, Registry& registry,
                       const components::RenderingInstanceComponent& instance,
                       const PlacedPatternTile& tile);
  /// \ref drawPatternTile for a tile that is too large. @p rasterFromTile maps to raster pixels.
  bool drawPatternWindow(RenderingInstanceView& view, Registry& registry,
                         const components::RenderingInstanceComponent& instance,
                         const PlacedPatternTile& tile, const Transform2d& rasterFromTile);
  /// Surface-space bounds that a paint of an element can reach in a full draw of the frame.
  struct PaintBounds {
    Box2d box;      ///< The bounds.
    bool filtered;  ///< Whether a filter can move the paint, so \ref box may exceed the surface.
  };
  PaintBounds paintBounds(Registry& registry,
                          const components::RenderingInstanceComponent& instance) const;
  /// True when \p pattern of \p registry's document is already being rendered further up the
  /// active chain.
  bool isActivePatternTile(const Registry& registry, Entity pattern) const;
  /**
   * Render the tile of the pattern \p ref names for \p instance and stage it for the next draw.
   *
   * @param forStroke True for a stroke paint, false for a fill paint.
   * @param spanSlot Text span pattern slot to stage the tile in, or nullopt for the instance's own
   *   fill or stroke.
   */
  void renderPattern(RenderingInstanceView& view, Registry& registry,
                     const components::RenderingInstanceComponent& instance,
                     const components::PaintResolvedReference& ref, bool forStroke,
                     std::optional<std::uint64_t> spanSlot);

  /**
   * Render the pattern tiles \p instance paints with before its draw: those of its own fill and
   * stroke, and, when \p drawsElement, those of its text spans' own patterns. When the element is
   * not drawn the span pattern content is skipped instead, so the view stays in step with the
   * instances and no span tile is left staged for a later draw.
   */
  void renderPaintPatterns(RenderingInstanceView& view, Registry& registry,
                           const components::RenderingInstanceComponent& instance,
                           bool drawsElement);

  /// Skip the tile content of the pattern \p ref names when it lies ahead of \p instance.
  void skipPatternContent(RenderingInstanceView& view, Registry& registry,
                          const components::RenderingInstanceComponent& instance,
                          const components::PaintResolvedReference& ref);

  /**
   * Resolve a context-paint remap's `entityFromContextTransform` for the current draw. Same-world
   * remaps (from `<use>` shadow trees) already carry a concrete transform; marker-hosted remaps
   * are resolved against the active \ref MarkerPaintContext, which encodes the per-placement
   * marker transform.
   *
   * @param remap The remap to resolve.
   * @param surfaceFromEntity Transform mapping the consuming entity's local space to the current
   *   render surface (`worldFromEntityTransform * surfaceFromCanvasTransform_`).
   */
  Transform2d resolveRemapEntityFromContextTransform(const components::PaintContextRemap& remap,
                                                     const Transform2d& surfaceFromEntity) const;

  /**
   * Return a copy of @p paint whose context remap (if any) carries a concrete
   * `entityFromContextTransform` for the current draw, so backends never see
   * `resolveAtDrawTime` remaps.
   *
   * @param paint The paint to resolve.
   * @param surfaceFromEntity Transform mapping the consuming entity's local space to the current
   *   render surface.
   */
  components::ResolvedPaintServer resolvePaintContextRemap(
      const components::ResolvedPaintServer& paint, const Transform2d& surfaceFromEntity) const;

  /// Apply \ref resolvePaintContextRemap to the fill and stroke of @p paint for @p instance.
  void applyDrawTimeContextRemaps(PaintParams& paint,
                                  const components::RenderingInstanceComponent& instance) const;
  /**
   * The fonts @p host lends @p child's occurrences this frame, built at most once per host, and
   * per overlay the host was itself lent, each frame. Nothing is lent to a document without text
   * or `<use>` elements of its own, since nothing there would read it, nor in builds without
   * text.
   */
  std::shared_ptr<const FontManager::HostFontOverlay> hostFontOverlay(Registry& host,
                                                                      Registry& child);

  /**
   * Draw what \p entity itself paints: its path with markers, its text, the image or SVG image it
   * places in its viewport, the external `<use>` content it references, or the frame a host bound
   * to a `foreignObject`. Shared by every traversal, so each draws an element kind the same way.
   */
  void drawElementContent(RenderingInstanceView& view, Registry& registry,
                          const components::RenderingInstanceComponent& instance, Entity entity,
                          const components::ComputedStyleComponent& style, const PaintParams& paint,
                          const std::function<bool()>& shouldCancel = {});
  /// Draw the SVG document an `<image>` references into its viewport.
  void drawElementSvgImage(Registry& registry,
                           const components::RenderingInstanceComponent& instance, Entity entity,
                           const components::LoadedSVGImageComponent& svgImage);
  /// Draw a raster `<image>` placed in, and clipped to, its viewport.
  void drawElementImage(Registry& registry, const components::RenderingInstanceComponent& instance,
                        Entity entity, const components::ComputedStyleComponent& style,
                        const components::LoadedImageComponent& image);

  /**
   * Draw the frame a host bound to the `foreignObject` element @p instance draws, stretched over
   * its rectangle and clipped to it when its `overflow` hides content. Draws nothing when no
   * frame is bound. A GPU frame paints nothing and is counted.
   */
  void drawRenderTarget(Registry& registry, const components::RenderingInstanceComponent& instance,
                        Entity entity, const components::ComputedStyleComponent& style);

  void drawExternalUse(SVGDocument& subDocument, std::string_view fragment,
                       const components::RenderingInstanceComponent& instance,
                       const components::ComputedStyleComponent& style, Registry& hostRegistry,
                       Entity hostEntity);
  /// Draw a whole sub-document into @p viewportBounds. The referencing element's own opacity is
  /// applied by its caller's layer, not here.
  void drawSubDocument(SVGDocument& subDocument, const Box2d& viewportBounds,
                       const PreserveAspectRatio& aspectRatio,
                       const Transform2d& parentAbsoluteTransform, Registry& hostRegistry,
                       Entity hostEntity);
  void drawAdmittedSubDocument(SVGDocument& subDocument, const Box2d& viewportBounds,
                               const PreserveAspectRatio& aspectRatio,
                               const Transform2d& parentAbsoluteTransform, Registry& hostRegistry,
                               Entity hostEntity);
  /**
   * Draw the instance an external `<use>` references. Requires the occurrence's external-use style
   * and instance contexts, under which the sub-document's render tree holds only that instance and
   * its layout is relative to the `<use>`. The `<use>` element's own opacity is applied by its
   * caller's layer, not here.
   */
  void drawExternalUseInstance(SVGDocument& subDocument, std::string_view fragmentId,
                               const Transform2d& parentAbsoluteTransform, Registry& hostRegistry,
                               Entity hostEntity);
  /**
   * Draw a sub-document's whole render tree into the current frame.
   *
   * Prepared filter graphs and pending subtree pops are keyed by entity, and a sub-document's
   * entity ids overlap its host's. The sub-document therefore draws with its own prepared filter
   * graphs, pending-pop stack and feImage recursion guard, and the host's are restored afterwards.
   * Surface culling stays off while a host filter layer is open.
   */
  void traverseSubDocument(Registry& registry);
  /**
   * The object bounding box of @p entity, which filters, masks and clip paths resolve against.
   *
   * Content an external `<use>` fragment in the subtree draws lives in another document, so it is
   * added from that document's geometry, laid out with the occurrence's styles, including the
   * fragment's own external uses. A `<use>` of a whole external document contributes nothing.
   * Results are kept for the frame, or until the registry's layout changes for another occurrence.
   */
  std::optional<Box2d> objectBoundingBox(Registry& registry, Entity entity);
  /**
   * Collect the geometry \ref objectBoundingBox bounds for @p entity, including the external
   * content in its subtree, placed in a measurement space by @p spaceFromEntity.
   *
   * @param registry Registry holding @p entity.
   * @param entity Element to collect the geometry of.
   * @param spaceFromEntity Transform from the element's space to the measurement space.
   * @param pieces Receives the geometry.
   */
  void collectObjectGeometry(Registry& registry, Entity entity, const Transform2d& spaceFromEntity,
                             std::vector<components::BoundsGeometryPiece>& pieces);
  /// The object bounding box for @p instance's filter, or nothing when no referenced filter uses
  /// objectBoundingBox units, so units that do not need it measure nothing.
  std::optional<Box2d> filterObjectBounds(Registry& registry, Entity entity,
                                          const components::RenderingInstanceComponent& instance);
  /// The box @p mask resolves against: the full object bounding box only for objectBoundingBox
  /// mask or content units.
  Box2d maskObjectBounds(Registry& registry, const components::RenderingInstanceComponent& instance,
                         const components::MaskComponent& mask);
  /// Instances in @p registry that draw an external `<use>`, as (draw order, entity) in draw order.
  /// Built once per frame per registry.
  const std::vector<std::pair<int, Entity>>& externalUseInstances(Registry& registry);
  /// The \ref externalUseInstances entries inside @p instance's subtree.
  std::span<const std::pair<int, Entity>> externalUsesInSubtree(
      Registry& registry, const components::RenderingInstanceComponent& instance);
  /// Forget bounds and instance lists measured in @p registry.
  void forgetEffectBounds(const Registry& registry);
  /// Forget bounds and instance lists measured in every registry.
  void forgetAllEffectBounds();
  /// Reset prepared filters, measured bounds and the pushed filter layer count for a new frame.
  void resetFrameEffectState();
  /// Resolve objectBoundingBox clip units of @p instance over the content external `<use>`
  /// elements in its subtree draw, which @p clip's own resolution cannot see.
  void applyExternalUseClipBounds(ResolvedClip& clip, Registry& registry,
                                  const components::RenderingInstanceComponent& instance);
  /// Resolves the clip that applies to the filtered result of @p instance: its clip paths and, for
  /// the document's root, its viewport. CSS Overflow 3 applies the root's `overflow` to
  /// the viewport instead of the element.
  [[nodiscard]] ResolvedClip resolveElementClip(
      const components::RenderingInstanceComponent& instance,
      const components::ComputedStyleComponent& style, Registry& registry);
  /**
   * Geometry of the fragment an external `<use>` draws, in the `<use>` element's user space, or
   * none when @p hostEntity is not an external fragment reference. Measured once per frame; its
   * bounds in any effect owner's space follow from \ref components::BoundGeometryPieces, which
   * keeps them tight when the fragment's own transforms and the owner's combine.
   *
   * @param hostRegistry Registry holding the `<use>`.
   * @param hostEntity The `<use>` element's rendering instance.
   */
  const std::vector<components::BoundsGeometryPiece>& externalUseGeometry(Registry& hostRegistry,
                                                                          Entity hostEntity);
  /// A collector of external `<use>` geometry into @p pieces, sharing this frame's path copies.
  components::BoundsGeometryCollector geometryCollector(
      std::vector<components::BoundsGeometryPiece>& pieces);
  /// Measure \ref externalUseGeometry without the frame cache.
  std::vector<components::BoundsGeometryPiece> measureExternalUseGeometry(Registry& hostRegistry,
                                                                          Entity hostEntity);
  bool beginSubDocumentFontTraversal(const SVGDocumentHandle& child, Registry& hostRegistry,
                                     Entity hostEntity);
  void materializeSvgFeImage(SVGDocument& subDocument, components::filter_primitive::Image& image,
                             RendererFilterImageCacheKey cacheKey, Vector2i targetSize,
                             std::uint64_t imageBytes, Registry& hostRegistry, Entity hostEntity);
  void preRenderSvgFeImages(components::FilterGraph& filterGraph, Registry& registry,
                            Entity hostEntity);
  void preRenderFeImageFragments(components::FilterGraph& filterGraph, Registry& registry,
                                 Entity hostEntity, const std::optional<Box2d>& filterRegion);
  void renderFeImageFragmentNode(components::FilterGraph& filterGraph, components::FilterNode& node,
                                 components::filter_primitive::Image& imageNode, Registry& registry,
                                 Entity hostEntity, Entity targetEntity,
                                 const std::optional<Box2d>& hostVisible,
                                 const std::optional<Box2d>& hostWidened,
                                 const std::optional<Box2d>& filterRegion);
  void setSubDocumentContextPaint(SVGDocument& subDocument,
                                  const components::ResolvedPaintServer& contextFill,
                                  const components::ResolvedPaintServer& contextStroke);

  struct DeferredPop {
    Entity lastEntity{};
    bool hasViewportClip = false;
    bool hasIsolatedLayer = false;
    std::size_t filterLayerCount = 0;
    bool hasEntityClip = false;
    int maskDepth = 0;
  };
  void popEndedSubtrees(std::vector<DeferredPop>& markers, Entity entity);
  /// True when one of @p markers, or a host of the document being drawn, has a filter layer open.
  /// Surface culling is unsafe then: a filter can move content from outside the surface into view.
  bool hasOpenFilterLayer(const std::vector<DeferredPop>& markers) const;
  [[nodiscard]] bool shouldCullEarlyLeaf(Registry& registry,
                                         const components::RenderingInstanceComponent& instance,
                                         const components::ComputedStyleComponent& style,
                                         const std::vector<DeferredPop>& markers) const;

  /**
   * Draw-time context-paint state for a marker subtree: maps the coordinate spaces in which the
   * referencing shape's context paints were defined to the current render surface. Pushed by
   * \ref drawMarkers around the marker placement loop and consumed by
   * \ref resolveRemapEntityFromContextTransform for `context-fill` / `context-stroke` paints
   * inside marker content. A stack, because marker content may itself contain markers.
   */
  struct MarkerPaintContext {
    /// Maps the space of the shape's fill paint's originating context to the surface.
    Transform2d surfaceFromFillContextTransform;
    /// Maps the space of the shape's stroke paint's originating context to the surface.
    Transform2d surfaceFromStrokeContextTransform;
  };

  components::FontResourceGraphCache& fontCollectionCache();
  void recordChildFontDependencies(SVGDocument& child, Entity target, Registry& hostRegistry,
                                   Entity host);
  void prepareSubDocument(SVGDocument& document);
  /// Prepare @p document, routing its warnings as described for the constructor's warning sink.
  void prepareDocument(SVGDocument& document);
  /// Prepare @p document while polling @p shouldCancel between preparation phases and nodes.
  [[nodiscard]] bool prepareDocumentInterruptibly(SVGDocument& document,
                                                  const std::function<bool()>& shouldCancel);
  std::shared_ptr<components::FontResourceGraphCache> fontCollectionCache_;
  std::shared_ptr<std::vector<const DocumentState*>> activeFontSubDocuments_;
  std::shared_ptr<std::vector<const DocumentState*>> visitedFontSubDocuments_;
  RendererInterface& renderer_;
  bool verbose_ = false;
  std::vector<DeferredPop> subtreeMarkers_;
  /// Active marker context-paint frames; see \ref MarkerPaintContext.
  std::vector<MarkerPaintContext> markerPaintContexts_;
  /// Post-entity transform composed onto the CTM for every entity drawn via
  /// `drawEntityRange`/`traverse`. Named with `destFromSource` convention: it
  /// maps canvas coords to the render surface we're drawing into. For the
  /// compositor's tight-bounded segment path this is `Translate(-topLeft)`
  /// (canvas -> tight-bitmap). For sub-document rendering it is
  /// `hostEntityFromSubCanvas * parentAbsoluteTransform`: each sub-document
  /// entity's `worldFromEntityTransform` already maps entity coords to the
  /// sub-document canvas, so post-composing with this maps the sub-document
  /// canvas (including its root background) to the active render surface.
  ///
  /// Composition order matters. `Transform2d::operator*` is left-first
  /// (`A * B` means "apply A, then B"), so the correct CTM is
  /// `worldFromEntityTransform * surfaceFromCanvasTransform_`: first map
  /// entity-local to canvas via `worldFromEntityTransform`, then canvas to
  /// surface via this. Swapping the two silently mis-renders rotated
  /// paths (translations commute, rotations don't) - see
  /// `TightBoundsRotatedEllipseWithRotatingGradient`.
  Transform2d surfaceFromCanvasTransform_;
  /// True while the root background is not painted: an OpenType SVG glyph document (set with
  /// \ref setDrawsWithoutCanvas) or an external `<use>` target has no canvas of its own, whereas
  /// whole-document renders and `<image>` / `<feImage>` SVG sub-documents paint their canvas
  /// background.
  bool drawingWithoutCanvas_ = false;
  Vector2i renderingSize_ = Vector2i::Zero();
  /// Extent of the surface this driver draws into when it is not the canvas. An feImage fragment
  /// raster window can be larger than the canvas or offset from it, so viewport culling tests
  /// against that surface while filter user-to-pixel scales keep the canvas size.
  std::optional<Vector2i> drawSurfaceSize_;

  /// Surface extent used for viewport culling.
  [[nodiscard]] Vector2i cullingSurfaceSize() const {
    return drawSurfaceSize_.value_or(renderingSize_);
  }
  /// Surface-space bounds used for early leaf culling and damage-mask proofs.
  [[nodiscard]] Box2d cullingSurfaceBounds() const {
    const Vector2i size = cullingSurfaceSize();
    return cullingBounds_.value_or(Box2d(Vector2d::Zero(), Vector2d(size.x, size.y)));
  }
  /// Surface-space bounds that a full draw of the frame can show.
  [[nodiscard]] Box2d fullSurfaceBounds() const {
    const Vector2i size = cullingSurfaceSize();
    return fullSurfaceBounds_.value_or(Box2d(Vector2d::Zero(), Vector2d(size.x, size.y)));
  }
  /// Whether a draw with these surface-space bounds cannot change a pixel.
  [[nodiscard]] bool cullsSurfaceBox(const Box2d& surfaceBox) const;
  std::optional<Box2d> cullingBounds_;
  /// Set only inside a pattern tile; see \ref fullSurfaceBounds.
  std::optional<Box2d> fullSurfaceBounds_;
  /// Raster pixels per surface unit. It differs from one only inside a pattern tile.
  Vector2d rasterFromSurfaceScale_ = Vector2d(1.0, 1.0);
  bool earlyLeafViewportCulling_ = false;
  bool damageMaskElisionEnabled_ = false;
  bool allowDamageMaskElisionInRange_ = false;
  TextPreparationStats textPreparationStats_;
  std::unique_ptr<RendererDriverTextFrameCache> textFrameCache_;
  std::shared_ptr<components::StyleResourceBudget> externalUseStyleWork_;

  /// Recursion guard for feImage fragment rendering. Tracks entity IDs currently being rendered
  /// as feImage fragments to prevent infinite recursion. Shared across nested RendererDriver
  /// instances via pointer.
  std::vector<entt::id_type>* feImageFragmentGuard_ = nullptr;

  /// Filter layers currently pushed on the renderer by this driver.
  std::size_t pushedFilterLayers_ = 0;

  /// True while drawing a sub-document under a filter layer its host opened. Culling against the
  /// surface is unsafe there, as it is under the sub-document's own filter layers.
  bool insideEnclosingFilterLayer_ = false;

  /// Nesting depth of the current feImage fragment pre-render. The visited-set above stops a
  /// *cyclic* reference (A→A, A→B→A) because it keys on the light-tree entity, but a sufficiently
  /// long *acyclic* chain (filter1→rect3→filter2→rect4→...) still recurses once per link and could
  /// exhaust the native stack - observed as a segfault on macOS/Metal CI (issue #552), where every
  /// nested fragment pre-render also stands up a GPU offscreen instance and amplifies per-frame
  /// stack usage. This counter caps the chain length so an over-deep fragment renders as empty
  /// (transparent) rather than crashing, matching Donner's never-crash-on-untrusted-input
  /// invariant. Shared across nested `RendererDriver` instances by copying the parent's value into
  /// the sub-driver (see `preRenderFeImageFragments`).
  int feImageFragmentDepth_ = 0;

  /// A pattern element on the active render chain, keyed by its document's registry because this
  /// driver also traverses sub-documents, whose entity ids overlap the host's.
  struct ActivePatternTile {
    const Registry* registry;  ///< Registry of the pattern's document.
    Entity pattern;            ///< The pattern element.
  };

  /// Pattern elements whose tiles are being rendered, outermost first. A pattern reference that
  /// revisits one of them closes a cycle on the active render chain, so that paint layer draws
  /// nothing (SVG 2 Linking, circular references; Painting, invalid paint server). Each nested
  /// tile adds a pattern not yet on the chain, so a cycle stops when it revisits one.
  /// \ref renderPatternTileContents adds and removes entries with a scoped guard, so the chain is
  /// empty between frames.
  std::vector<ActivePatternTile> activePatternTiles_;

  RendererFilterPreparationBudget ownedFilterPreparationBudget_;
  RendererFilterPreparationBudget* filterPreparationBudget_ = &ownedFilterPreparationBudget_;
  std::vector<PreparedFilterImageCacheWrite> ownedPreparedFilterImageCacheWrites_;
  std::vector<PreparedFilterImageCacheWrite>* preparedFilterImageCacheWrites_ = nullptr;
  std::vector<PreparedFilterImageDependencyObservation*>
      ownedPreparedFilterImageDependencyObservations_;
  std::vector<PreparedFilterImageDependencyObservation*>*
      preparedFilterImageDependencyObservations_ = nullptr;
  /// Charges each clip shape as one outline within \ref kClipGeometryCopyLimits.
  RendererTextMaterializationBudget ownedClipGeometryCopyBudget_{kClipGeometryCopyLimits};
  RendererTextMaterializationBudget* clipGeometryCopyBudget_ = &ownedClipGeometryCopyBudget_;
  CssMaskRasterWorkBudget ownedCssMaskRasterWorkBudget_;
  CssMaskRasterWorkBudget* cssMaskRasterWorkBudget_ = &ownedCssMaskRasterWorkBudget_;
  const std::function<bool()>* activeCancelPoll_ = nullptr;
  SecurityStats* securityStats_ = nullptr;
  class DeferredWarnings;

  /// Host destination for render warnings, or null to print them only in verbose mode.
  ParseWarningSink* warningSink_ = nullptr;
  StylePassScheduler scheduler_ = {};

  void syncFilterPreparationStats();
  bool pushRangeEntityIsolatedLayer(Entity entity, const components::ComputedStyleComponent& style,
                                    bool filterHidesElement);
  /// Paints the canvas background as the first draw of the root element group when @p entity is
  /// the root, inside its pushed opacity, mask, clip-path and filter layers, then restores the
  /// entity's transform and @p paint. Paints nothing when @p filterHidesElement is set. Called once
  /// before the filter layers are pushed, with @p belowFilter set, and once after; a root whose
  /// filter is a `url()` reference with the default objectBoundingBox region paints in the first
  /// call (following Chromium, as the spec is ambiguous there), every other root in the second.
  void paintRootGroupBackground(Registry& registry, Entity entity,
                                const components::RenderingInstanceComponent& instance,
                                const PaintParams& paint, bool filterHidesElement,
                                bool belowFilter);

  Entity deferredRootOpacityEntity_ = entt::null;
  double deferredRootOpacity_ = 1.0;

  /// Filter graphs resolved and pre-rendered by \ref prepareFilterGraphs. Keyed by the entity
  /// whose filter produced the graph. Populated in a pre-pass before \ref traverse so the main
  /// traversal never mutates \ref components::RenderingInstanceComponent storage mid-iteration.
  std::unordered_map<Entity, std::vector<components::FilterGraph>> preparedFilterGraphs_;

  /// Per-registry object bounding boxes measured this frame; see \ref objectBoundingBox.
  std::unordered_map<const Registry*, std::unordered_map<Entity, std::optional<Box2d>>>
      objectBoundsCache_;
  /// Per-registry external `<use>` content geometry measured this frame; see
  /// \ref externalUseGeometry.
  std::unordered_map<const Registry*,
                     std::unordered_map<Entity, std::vector<components::BoundsGeometryPiece>>>
      externalUseGeometryCache_;
  /// Path copies the measured external `<use>` geometry shares this frame.
  components::BoundsGeometryPaths externalUseGeometryPaths_;
  /// Per-registry external `<use>` instances in draw order; see \ref externalUseInstances.
  std::unordered_map<const Registry*, std::vector<std::pair<int, Entity>>> externalUseInstances_;
};

}  // namespace donner::svg
