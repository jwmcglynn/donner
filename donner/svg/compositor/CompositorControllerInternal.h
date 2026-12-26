#pragma once
/// @file
/// Shared helpers behind `CompositorController`: layer raster geometry,
/// DOM-tree ancestry checks, and the static-span cost/immediate-promotion
/// heuristics. Split out of CompositorController.cc so the controller file
/// stays focused on layer lifecycle, rasterization, and composition.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/renderer/RendererInterface.h"

namespace donner::svg::compositor {

/// @cond INTERNAL

/// Raster geometry for one layer/segment: the viewport to rasterize with and
/// where the resulting bitmap lands on the canvas.
struct LayerRasterGeometry {
  RenderViewport viewport;
  Transform2d surfaceFromCanvas;
  Vector2d canvasOffset = Vector2d::Zero();
  std::optional<Box2d> boundsCanvas;
  bool tight = false;
  /// The full selected object exceeds the bounded drag-tile allocation; never publish a clipped
  /// substitute as a complete interaction frame.
  bool interactionBoundsRejected = false;
  /// No conservative full-object bound is available for the selected content.
  bool interactionBoundsUnavailable = false;
  /// The content is provably empty or bounded wholly outside the canvas, so it has no pixels to
  /// retain.
  bool offCanvas = false;
  /// Bitmask of canvas edges (`CompositorLayer::kClipEdge*`) that clipped the rasterized region
  /// (or `kClipEdgeAll` for off-canvas placeholders and unbounded fallback tiles).
  uint8_t clippedCanvasEdges = CompositorLayer::kClipEdgeNone;
};

inline constexpr std::uint64_t kMaximumInteractionTilePixels = 4ULL * 1024 * 1024;
inline constexpr int kMaximumInteractionTileSidePx = 4096;
/// Padding in pixels added around tight layer bounds for AA and filter-edge halos before snapping.
inline constexpr double kLayerEdgePaddingPx = 2.0;

/// Deterministic cost estimate for a static paint-order span.
struct StaticSpanCostEstimate {
  int drawOps = 0;
  int pathVerbs = 0;
  bool hasExpensiveEffect = false;
  /// True when any draw in the span fills with a gradient, whose rasterize cost
  /// scales with covered area. Feeds the area term of the immediate estimate.
  bool usesAreaCostlyPaint = false;
};

/// Cached-tile vs redraw cost trade-off for a static span.
struct StaticSpanPresentationCost {
  uint64_t retainedBytes = 0;
  double redrawCost = 0.0;
  double cacheOverheadCost = 0.0;
};

bool HasCompositingBreakingAncestor(Registry& registry, Entity entity);
bool IsDomDescendantOf(Registry& registry, Entity maybeDescendant, Entity root);

/// True when the document draws @p target or its content a second time, anywhere: inside its
/// compositing owner, in that owner's mask or outside it. An instantiated copy, such as a `use`
/// copy, draws from its own instances, which a held drag of @p target leaves in place. An
/// `feImage` reference to the target, one of its ancestors or one of its content elements draws the
/// live instances into another element's filter result. Either way, redrawing only the target's
/// own coverage would leave a stale copy.
bool DrawsCopyOf(Registry& registry, Entity target);
bool IsEntityInLiveTree(Registry& registry, Entity entity, Entity rootEntity);

Vector2i LayerPayloadDimensions(const CompositorLayer& layer);
Vector2i BitmapDimensionsForViewport(const RenderViewport& viewport);
LayerRasterGeometry ComputeLayerRasterGeometry(RendererInterface& renderer, Registry& registry,
                                               Entity firstEntity, Entity lastEntity,
                                               const RenderViewport& viewport,
                                               const Transform2d& surfaceFromCanvas,
                                               bool retainFullInteractionBounds = false);
bool SameTransformNear(const Transform2d& lhs, const Transform2d& rhs);
bool IsIntegerTranslation(const Transform2d& transform, Vector2d* roundedTranslation);

StaticSpanCostEstimate EstimateStaticSpanCost(Registry& registry,
                                              const std::vector<Entity>& paintOrder,
                                              size_t startIdx, size_t endIdx);
StaticSpanCostEstimate EstimateEntityRangeCost(Registry& registry, Entity firstEntity,
                                               Entity lastEntity);
StaticSpanPresentationCost EstimateStaticSpanPresentationCost(
    const StaticSpanCostEstimate& spanCost, const Box2d& boundsCanvas);
bool IsImmediateSafe(bool visible, bool hasExpensiveEffect, int estimatedDrawOps);
bool IsCheapDirectGeometry(const StaticSpanCostEstimate& cost);
double EstimateStaticSpanRasterizeMs(int estimatedDrawOps, int estimatedPathVerbs,
                                     bool usesAreaCostlyPaint, double coveredAreaPixels);
bool ShouldDirectComposeLayer(const CompositorLayer& layer);

/// True when some computed `<filter>` under @p rootEntity reads `BackgroundImage` or
/// `BackgroundAlpha`. Such a filter needs everything painted before it, which no cached layer or
/// tile can supply.
bool DocumentReadsFilterBackdrop(Registry& registry, Entity rootEntity);
double ImmediateStaticSpanBudgetMs();
double ImmediateStaticSpanBudgetChargeMs(double measuredRasterizeMs);

bool IsStaticSpanImmediateSafe(const CompositorController::StaticSpanPlan& spanPlan);
bool IsBoundedMultiDrawStaticSpan(const CompositorController::StaticSpanPlan& spanPlan);
bool HasPublicTileBitmap(const RendererBitmap& bitmap);
/// The transparent 1x1 bitmap a slot holds when it has nothing to draw on the current raster, so
/// that `RendererBitmap::empty()` keeps meaning "not rasterized yet".
RendererBitmap TransparentPlaceholderBitmap();
/// True when @p bounds are finite and, grown by @p paddingPx on every side and snapped outward to
/// whole pixels, still miss a canvas of @p canvasSize: the content has no pixels on the canvas.
bool PaddedBoundsMissCanvas(const Box2d& bounds, double paddingPx, const Vector2d& canvasSize);
/// True when @p unclippedBounds are non-finite or, grown by @ref kLayerEdgePaddingPx on every
/// side, extend past `[0, viewport.size]` on either axis.
bool PaddedLayerBoundsCrossCanvas(const Box2d& unclippedBounds, const RenderViewport& viewport);
/// The layer's CPU bitmap when it holds publishable pixels, without reading a texture back; null
/// for a texture payload, a placeholder, or no payload.
const RendererBitmap* PublicLayerBitmap(const CompositorLayer& layer);
bool BitmapPixelsEqual(const RendererBitmap& a, const RendererBitmap& b);
std::string SpanRangeLabel(const Registry& registry, Entity firstEntity, Entity lastEntity);

/// World-from-entity transform the next render-tree preparation would stamp on @p entity's
/// rendering instance, computed from the live layout state without preparing the document.
Transform2d CurrentWorldFromEntity(Registry& registry, Entity entity);
/// True when every node from @p child up through @p owner supports stable damage bounds.
bool HasStableDamageContext(Registry& registry, Entity child, Entity owner);
/// True when every rendered instance in @p owner uses normal blending and no filter/markers.
bool OwnerSupportsDamagePatching(Registry& registry, const CompositorLayer& owner);

/// Tile-id bit distinguishing promoted-layer tiles from static-segment tiles
/// in `snapshotTilesForUpload`.
inline constexpr uint64_t kLayerTileBit = 1ull << 63;

/// @endcond

}  // namespace donner::svg::compositor
