#include "donner/svg/compositor/CompositorController.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/heap.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/editor/TracyWrapper.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/ReferenceInvalidation.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/RenderTargetComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/SelectorDependencySummary.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/compositor/CompositorControllerInternal.h"
#include "donner/svg/compositor/CompositorHintComponent.h"
#include "donner/svg/compositor/ComputedLayerAssignmentComponent.h"
#include "donner/svg/compositor/DrawnContent.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/common/RenderingInstanceView.h"
#include "donner/svg/resources/ImageResource.h"

namespace donner::svg::compositor {

namespace {

/// Surface pixels per canvas unit of @p surfaceFromCanvas.
double ContentScale(const Transform2d& surfaceFromCanvas) {
  return std::sqrt(std::abs(surfaceFromCanvas.data[0] * surfaceFromCanvas.data[3] -
                            surfaceFromCanvas.data[1] * surfaceFromCanvas.data[2]));
}

/// True when @p raster is larger than @p admitted along either canvas axis or in content scale.
bool RasterOutgrows(const CompositorLayer::AdmissionRaster& raster,
                    const CompositorLayer::AdmissionRaster& admitted) {
  constexpr double kScaleTolerance = 1e-9;
  return raster.canvasSize.x > admitted.canvasSize.x ||
         raster.canvasSize.y > admitted.canvasSize.y ||
         raster.contentScale > admitted.contentScale * (1.0 + kScaleTolerance);
}

/// True when @p a and @p b have the same canvas size and content scale within tolerance.
bool SameAdmissionRaster(const CompositorLayer::AdmissionRaster& a,
                         const CompositorLayer::AdmissionRaster& b) {
  return !RasterOutgrows(a, b) && !RasterOutgrows(b, a);
}

/// True when @p admitted has recorded a settled post-admission memory baseline and the current
/// retained pixel bytes have grown past it.
bool RetainedMemoryExceedsSettledAdmission(const CompositorLayer::AdmissionRaster& admitted,
                                           size_t retainedBytes, size_t heapBitmapBytes) {
  if (!admitted.settledRetainedBytes.has_value()) {
    return false;
  }
  return retainedBytes > *admitted.settledRetainedBytes ||
         (admitted.settledHeapBitmapBytes.has_value() &&
          heapBitmapBytes > *admitted.settledHeapBitmapBytes);
}

struct UnrenderedChangeSummary {
  bool hadUnrenderedChanges = false;
  bool needsFullRebuild = false;
  bool nonPositionDirty = false;
};

bool NeedsFullRebuildForFrame(const Registry& registry, const UnrenderedChangeSummary& unrendered) {
  return unrendered.needsFullRebuild ||
         (registry.ctx().contains<components::RenderTreeState>() &&
          registry.ctx().get<components::RenderTreeState>().needsFullRebuild);
}

bool CanAttemptPrePrepareFastPath(bool documentPrepared, bool needsFullRebuild,
                                  const UnrenderedChangeSummary& unrendered,
                                  const std::vector<Entity>& dirtyEntitySnapshot,
                                  bool hintsScanned) {
  return documentPrepared && !needsFullRebuild && !unrendered.hadUnrenderedChanges &&
         !dirtyEntitySnapshot.empty() && hintsScanned;
}

bool IsFrameCleanBeforePrepare(const std::vector<Entity>& dirtyEntitySnapshot,
                               bool needsFullRebuild, const UnrenderedChangeSummary& unrendered) {
  return dirtyEntitySnapshot.empty() && !needsFullRebuild && !unrendered.hadUnrenderedChanges;
}

UnrenderedChangeSummary CollectUnrenderedChanges(Registry& registry,
                                                 std::vector<Entity>& dirtyEntitySnapshot,
                                                 std::vector<Entity>& transformDirtyEntities) {
  UnrenderedChangeSummary summary;
  const auto* renderState = registry.ctx().find<components::RenderTreeState>();
  if (renderState == nullptr || !renderState->hasUnrenderedChanges) {
    return summary;
  }
  summary.hadUnrenderedChanges = true;
  summary.needsFullRebuild =
      renderState->unrenderedNeedsFullRebuild || renderState->unrenderedDirtyFlags.empty();
  constexpr uint16_t kPositionFlags = components::DirtyFlagsComponent::Layout |
                                      components::DirtyFlagsComponent::Transform |
                                      components::DirtyFlagsComponent::WorldTransform |
                                      components::DirtyFlagsComponent::RenderInstance;
  for (const auto& [entity, flags] : renderState->unrenderedDirtyFlags) {
    if (!registry.valid(entity) ||
        !registry.all_of<components::RenderingInstanceComponent>(entity)) {
      summary.needsFullRebuild = true;
      continue;
    }
    if (std::find(dirtyEntitySnapshot.begin(), dirtyEntitySnapshot.end(), entity) ==
        dirtyEntitySnapshot.end()) {
      dirtyEntitySnapshot.push_back(entity);
    }
    if ((flags & (components::DirtyFlagsComponent::Transform |
                  components::DirtyFlagsComponent::WorldTransform)) != 0 &&
        std::find(transformDirtyEntities.begin(), transformDirtyEntities.end(), entity) ==
            transformDirtyEntities.end()) {
      transformDirtyEntities.push_back(entity);
    }
    if ((flags & ~kPositionFlags) != 0) {
      summary.nonPositionDirty = true;
    }
  }
  return summary;
}

/// Whether any entity still carries a `Style` dirty flag from a write the next prepare has not
/// consumed yet.
bool HasPendingStyleWrite(const Registry& registry) {
  const auto dirtyView = registry.view<const components::DirtyFlagsComponent>();
  for (const Entity entity : dirtyView) {
    if ((dirtyView.get<const components::DirtyFlagsComponent>(entity).flags &
         components::DirtyFlagsComponent::Style) != 0) {
      return true;
    }
  }
  return false;
}

class ScopedFrameResourceBudget {
public:
  explicit ScopedFrameResourceBudget(RendererInterface& renderer) : renderer_(renderer) {
    renderer_.beginFrameResourceScope();
  }

  ~ScopedFrameResourceBudget() { renderer_.endFrameResourceScope(); }

private:
  RendererInterface& renderer_;
};

bool InteractionRasterFitsBudget(const LayerRasterGeometry& geometry) {
  const double pixelWidth = geometry.viewport.size.x * geometry.viewport.devicePixelRatio;
  const double pixelHeight = geometry.viewport.size.y * geometry.viewport.devicePixelRatio;
  return !geometry.interactionBoundsRejected && !geometry.interactionBoundsUnavailable &&
         !geometry.offCanvas && std::isfinite(pixelWidth) && std::isfinite(pixelHeight) &&
         pixelWidth > 0.0 && pixelHeight > 0.0 && pixelWidth <= kMaximumInteractionTileSidePx &&
         pixelHeight <= kMaximumInteractionTileSidePx &&
         pixelWidth * pixelHeight <= static_cast<double>(kMaximumInteractionTilePixels);
}

bool FilterOutputCrossesCanvas(Registry& registry, Entity entity,
                               const LayerRasterGeometry& geometry,
                               const RenderViewport& viewport) {
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
  if (instance == nullptr || !instance->resolvedFilter || !geometry.boundsCanvas.has_value()) {
    return false;
  }
  const Box2d& bounds = *geometry.boundsCanvas;
  return bounds.topLeft.x < 0.0 || bounds.topLeft.y < 0.0 ||
         bounds.bottomRight.x > viewport.size.x || bounds.bottomRight.y > viewport.size.y;
}

bool HasAssignedDescendant(Registry& registry, Entity entity) {
  using TreeComponent = donner::components::TreeComponent;
  std::vector<Entity> stack;
  if (const auto* tree = registry.try_get<TreeComponent>(entity)) {
    for (Entity child = tree->firstChild(); child != entt::null;
         child = registry.get<TreeComponent>(child).nextSibling()) {
      stack.push_back(child);
    }
  }
  while (!stack.empty()) {
    const Entity descendant = stack.back();
    stack.pop_back();
    const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(descendant);
    if (assignment != nullptr && assignment->layerId != 0) {
      return true;
    }
    if (const auto* tree = registry.try_get<TreeComponent>(descendant)) {
      for (Entity child = tree->firstChild(); child != entt::null;
           child = registry.get<TreeComponent>(child).nextSibling()) {
        stack.push_back(child);
      }
    }
  }
  return false;
}

// A parent can temporarily own its promoted descendants' pixels only when rasterizing the whole
// subtree against transparency has the same result as the regular paint-order walk. Masks, clips,
// gradients and opacity are evaluated by drawEntityRange inside the parent tile. A non-normal
// blend reads the external backdrop, while a filter may read BackgroundImage, so keep those on
// their existing owning tiles until they can be proven safe individually.
bool CanFlattenInteractionSubtree(Registry& registry, Entity root) {
  using TreeComponent = donner::components::TreeComponent;
  std::vector<Entity> stack{root};
  while (!stack.empty()) {
    const Entity entity = stack.back();
    stack.pop_back();
    if (const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity)) {
      const auto* style =
          instance->styleHandle(registry).try_get<components::ComputedStyleComponent>();
      if (style == nullptr || !style->properties() ||
          style->properties()->mixBlendMode.get().value() != MixBlendMode::Normal ||
          instance->resolvedFilter.has_value()) {
        return false;
      }
    }
    if (const auto* tree = registry.try_get<TreeComponent>(entity)) {
      for (Entity child = tree->firstChild(); child != entt::null;
           child = registry.get<TreeComponent>(child).nextSibling()) {
        stack.push_back(child);
      }
    }
  }
  return true;
}

bool HasAssignedAncestor(Registry& registry, Entity entity) {
  const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
  Entity cursor = tree != nullptr ? tree->parent() : entt::null;
  while (cursor != entt::null && registry.valid(cursor)) {
    const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(cursor);
    if (assignment != nullptr && assignment->layerId != 0) {
      return true;
    }
    const auto* ancestorTree = registry.try_get<donner::components::TreeComponent>(cursor);
    cursor = ancestorTree != nullptr ? ancestorTree->parent() : entt::null;
  }
  return false;
}

bool HasOnlyBucketAssignedAncestors(Registry& registry, Entity entity) {
  const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
  Entity cursor = tree != nullptr ? tree->parent() : entt::null;
  bool found = false;
  while (cursor != entt::null && registry.valid(cursor)) {
    const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(cursor);
    if (assignment != nullptr && assignment->layerId != 0) {
      const auto* hints = registry.try_get<CompositorHintComponent>(cursor);
      if (hints == nullptr || hints->entries.empty() ||
          !std::all_of(hints->entries.begin(), hints->entries.end(), [](const HintEntry& entry) {
            return entry.source == HintSource::ComplexityBucket;
          })) {
        return false;
      }
      found = true;
    }
    const auto* ancestorTree = registry.try_get<donner::components::TreeComponent>(cursor);
    cursor = ancestorTree != nullptr ? ancestorTree->parent() : entt::null;
  }
  return found;
}

// World-from-entity transform the next render-tree preparation would stamp on @p entity's
// rendering instance, computed from the live layout state without preparing the document.
Transform2d CurrentWorldFromEntity(Registry& registry, Entity entity) {
  const auto& absolute =
      components::LayoutSystem().getAbsoluteTransformComponent(EntityHandle(registry, entity));
  const Transform2d canvasFromDocument =
      components::LayoutSystem().getCanvasFromDocumentTransform(registry);
  return absolute.worldFromEntity * (absolute.worldIsCanvas ? canvasFromDocument : Transform2d());
}

bool HasStableDamageMask(const components::RenderingInstanceComponent& instance) {
  if (!instance.mask.has_value() || !instance.mask->valid()) {
    return true;
  }
  // An active animation can switch the units, so read the presented mask.
  const EntityHandle maskHandle = instance.mask->reference.handle;
  const std::optional<components::MaskComponent> mask =
      components::PresentedMaskComponent(*maskHandle.registry(), maskHandle.entity());
  return mask.has_value() && mask->maskUnits == MaskUnits::UserSpaceOnUse &&
         mask->maskContentUnits == MaskContentUnits::UserSpaceOnUse;
}

bool HasStableDamageNode(const components::RenderingInstanceComponent& instance) {
  const bool unsupportedClip =
      instance.basicClipPath || (instance.clipPath.has_value() && instance.clipPath->valid() &&
                                 instance.clipPath->units != ClipPathUnits::UserSpaceOnUse);
  return !instance.resolvedFilter.has_value() && !instance.markerStart.has_value() &&
         !instance.markerMid.has_value() && !instance.markerEnd.has_value() && !unsupportedClip &&
         HasStableDamageMask(instance);
}

bool HasStableDamageContext(Registry& registry, Entity child, Entity owner) {
  Entity cursor = child;
  while (cursor != entt::null && registry.valid(cursor)) {
    const auto* instance = registry.try_get<components::RenderingInstanceComponent>(cursor);
    if (instance == nullptr || !HasStableDamageNode(*instance)) {
      return false;
    }
    if (cursor == owner) {
      return true;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(cursor);
    cursor = tree != nullptr ? tree->parent() : entt::null;
  }
  return false;
}

bool OwnerSupportsDamagePatching(Registry& registry, const CompositorLayer& owner) {
  RenderingInstanceView view(registry);
  while (!view.done() && view.currentEntity() != owner.firstEntity()) {
    view.advance();
  }
  while (!view.done()) {
    const Entity entity = view.currentEntity();
    const auto& instance = view.get();
    if (instance.resolvedFilter.has_value() || instance.markerStart.has_value() ||
        instance.markerMid.has_value() || instance.markerEnd.has_value()) {
      return false;
    }
    const auto* style =
        instance.styleHandle(registry).try_get<components::ComputedStyleComponent>();
    if (style == nullptr || !style->properties() ||
        style->properties()->mixBlendMode.get().value() != MixBlendMode::Normal) {
      return false;
    }
    if (entity == owner.lastEntity()) {
      return true;
    }
    view.advance();
  }
  return false;
}

/// Compose translations at or below this many device pixels are rounding in the stamp product, not
/// motion.
constexpr double kComposeTranslationResiduePx = 1e-6;

/// Returns \p canvasFromBitmap, a translation-only compose transform, with a translation within
/// \ref kComposeTranslationResiduePx replaced by exact identity. The inverse stamp times the
/// current transform is exact only at some surface scales, and tile patching requires an identity
/// compose transform.
Transform2d WithoutComposeTranslationResidue(const Transform2d& canvasFromBitmap) {
  const Vector2d translation = canvasFromBitmap.translation();
  if (std::abs(translation.x) <= kComposeTranslationResiduePx &&
      std::abs(translation.y) <= kComposeTranslationResiduePx) {
    return Transform2d();
  }
  return canvasFromBitmap;
}

bool CanReuseImmediateDragLayer(const CompositorLayer& layer, bool rootDirty) {
  return !rootDirty && layer.isImmediate() && !layer.isDirty() && layer.hasRenderablePayload() &&
         layer.bitmapEntityFromWorldTransform().has_value();
}

}  // namespace

CompositorController::CompositorController(
    SVGDocument& document, RendererInterface& renderer, CompositorConfig config,
    std::shared_ptr<components::StyleResourceBudget> styleWork)
    : document_(document),
      renderer_(renderer),
      config_(config),
      styleWork_(styleWork ? std::move(styleWork)
                           : std::make_shared<components::StyleResourceBudget>()),
      mandatoryDetector_(config.mandatoryHintScope),
      // Only carve subtrees into bucket layers when they're actually
      // expensive to re-rasterize. `filterPenalty = 16` (default) plus the
      // subtree's own entity cost puts any filter group well above this
      // threshold, so filter-heavy subtrees still auto-bucket, while a lone
      // `<rect>` or two-element `<g>` stays in the root where it belongs.
      // `ComplexityBucketerConfig`'s docstring calls out the drawEntityRange
      // edge case that the `minCostToBucket = 1` default can expose; this
      // production value sidesteps it.
      complexityBucketer_(ComplexityBucketerConfig{.minCostToBucket = 5}) {}

CompositorController::~CompositorController() = default;

CompositorController::CompositorController(CompositorController&&) noexcept = default;
CompositorController& CompositorController::operator=(CompositorController&&) noexcept = default;

CompositorController::PromoteResult CompositorController::refusePromotion(
    Entity entity, PromoteRefusalReason reason) {
  lastPromoteRefusalReason_ = reason;
  lastPromoteRefusalEntity_ = entity;
  switch (reason) {
    case PromoteRefusalReason::InvalidEntity: return PromoteResult{PromoteResult::InvalidEntity};
    case PromoteRefusalReason::LayerLimit: return PromoteResult{PromoteResult::LayerLimit};
    case PromoteRefusalReason::MemoryLimit: return PromoteResult{PromoteResult::MemoryLimit};
    case PromoteRefusalReason::DescendantPromoted:
      return PromoteResult{PromoteResult::DescendantPromoted};
    case PromoteRefusalReason::None: return PromoteResult{PromoteResult::OwningTilesRequired};
  }
  return PromoteResult{PromoteResult::OwningTilesRequired};
}

void CompositorController::clearTransientInteractionOwner(Entity entity) {
  if (exclusiveInteractionRoot_ == entity) {
    exclusiveInteractionRoot_ = entt::null;
  }
  if (selectedBucketDescendant_ == entity) {
    selectedBucketDescendant_ = entt::null;
  }
}

std::optional<CompositorController::PromoteResult> CompositorController::validatePromotionTarget(
    Registry& registry, Entity entity) {
  if (!registry.valid(entity) || !registry.all_of<components::ElementTypeComponent>(entity)) {
    return refusePromotion(entity, PromoteRefusalReason::InvalidEntity);
  }
  const auto* state = registry.ctx().find<components::RenderTreeState>();
  // Structural and selector edits can invalidate cached subtree ranges and style handles.
  if (state && state->hasBeenBuilt &&
      (state->needsFullRebuild || state->needsFullStyleRecompute || state->needsInstanceRebuild)) {
    return refusePromotion(entity, PromoteRefusalReason::None);
  }
  // A retained attribute write (for example `opacity`) restyles only the written subtree at the
  // next prepare and sets neither flag above, so pending style-dirty entities mean the same thing:
  // computed styles and instances are stale until the document is prepared again.
  if (state && state->hasBeenBuilt && HasPendingStyleWrite(registry)) {
    return refusePromotion(entity, PromoteRefusalReason::None);
  }
  return std::nullopt;
}

void CompositorController::prepareColdFilterOnlyPromotion(Registry& registry) {
  if (documentPrepared_ || config_.mandatoryHintScope != MandatoryHintScope::FilterOnly) {
    return;
  }
  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document(), /*verbose=*/false, warningSink,
                                             renderer_.get().preparationScheduler());
  documentPrepared_ = true;
  if (registry.ctx().contains<components::RenderTreeState>()) {
    registry.ctx().get<components::RenderTreeState>().needsFullRebuild = false;
  }
  mandatoryDetector_.reconcile(registry);
  reconcileRenderTargetHints(registry);
  if (config_.complexityBucketing) {
    complexityBucketer_.reconcile(registry);
  }
  hintsScanned_ = true;
  const ResolveOptions resolveOptions{
      .enableInteractionHints = config_.autoPromoteInteractions,
      .enableAnimationHints = config_.autoPromoteAnimations,
      .enableComplexityBucketHints = config_.complexityBucketing,
  };
  resolveLayerAssignments(registry, resolveOptions);
  reconcileLayers(registry);
  refreshLayerMetadata();
}

std::optional<CompositorController::PromoteResult> CompositorController::classifyPromotionContext(
    Registry& registry, Entity entity, bool* suspendBucketAncestors) {
  const bool hasAssignedAncestor = HasAssignedAncestor(registry, entity);
  *suspendBucketAncestors = hasAssignedAncestor && HasOnlyBucketAssignedAncestors(registry, entity);
  const bool otherLiveInteraction =
      std::any_of(activeHints_.begin(), activeHints_.end(), [&](const auto& entry) {
        return entry.first != entity && !pendingDemotions_.contains(entry.first);
      });
  if (HasCompositingBreakingAncestor(registry, entity) || documentReadsFilterBackdrop(registry) ||
      (hasAssignedAncestor && !*suspendBucketAncestors) ||
      (*suspendBucketAncestors &&
       (otherLiveInteraction ||
        (selectedBucketDescendant_ != entt::null && selectedBucketDescendant_ != entity)))) {
    return refusePromotion(entity, PromoteRefusalReason::None);
  }
  return std::nullopt;
}

bool CompositorController::refreshExistingInteraction(Entity entity,
                                                      InteractionHint interactionKind) {
  auto activeHintIt = activeHints_.find(entity);
  if (activeHintIt == activeHints_.end()) {
    return false;
  }
  if (config_.autoPromoteInteractions) {
    const std::optional<InteractionHint> activeKind = activeHintIt->second.interactionKind();
    if (!activeKind.has_value() || *activeKind != interactionKind) {
      activeHintIt->second.setInteractionKind(interactionKind);
    }
  }
  lastPromoteRefusalReason_ = PromoteRefusalReason::None;
  lastPromoteRefusalEntity_ = entt::null;
  return true;
}

std::optional<CompositorController::PromoteResult> CompositorController::validateExclusiveParent(
    Registry& registry, Entity entity, bool* needsExclusiveLayer) {
  *needsExclusiveLayer = HasAssignedDescendant(registry, entity);
  if (!*needsExclusiveLayer) {
    return std::nullopt;
  }
  const bool anotherExclusiveLayer =
      exclusiveInteractionRoot_ != entt::null && exclusiveInteractionRoot_ != entity;
  const bool anotherLiveInteraction =
      std::any_of(activeHints_.begin(), activeHints_.end(), [&](const auto& entry) {
        return entry.first != entity && !pendingDemotions_.contains(entry.first);
      });
  if (!documentPrepared_ || anotherExclusiveLayer || anotherLiveInteraction ||
      !CanFlattenInteractionSubtree(registry, entity)) {
    return refusePromotion(entity, PromoteRefusalReason::DescendantPromoted);
  }
  return std::nullopt;
}

std::optional<CompositorController::PromoteResult>
CompositorController::validateFullInteractionBounds(Registry& registry, Entity entity) {
  if (!hasLastViewport_ || !hasLastSurfaceFromCanvas_) {
    return std::nullopt;
  }
  if (const auto reason =
          interactionRefusalForViewport(registry, entity, lastViewport_, lastSurfaceFromCanvas_)) {
    return refusePromotion(entity, *reason);
  }
  return std::nullopt;
}

std::optional<CompositorController::PromoteRefusalReason>
CompositorController::interactionRefusalForViewport(Registry& registry, Entity entity,
                                                    const RenderViewport& viewport,
                                                    const Transform2d& surfaceFromCanvas,
                                                    bool* filterCrossesCanvas) {
  if (filterCrossesCanvas != nullptr) {
    *filterCrossesCanvas = false;
  }
  const auto [firstEntity, lastEntity] = computeEntityRange(registry, entity);
  const LayerRasterGeometry geometry = ComputeLayerRasterGeometry(
      renderer(), registry, firstEntity, lastEntity, viewport, surfaceFromCanvas,
      /*retainFullInteractionBounds=*/true);
  if (FilterOutputCrossesCanvas(registry, entity, geometry, viewport)) {
    if (filterCrossesCanvas != nullptr) {
      *filterCrossesCanvas = true;
    }
    return PromoteRefusalReason::None;
  }
  if (InteractionRasterFitsBudget(geometry)) {
    return std::nullopt;
  }
  return geometry.interactionBoundsUnavailable ? PromoteRefusalReason::None
                                               : PromoteRefusalReason::MemoryLimit;
}

bool CompositorController::canKeepAffineFilterDragPreview(
    Entity entity, bool filterCrossesCanvas, const RenderViewport& viewport,
    const Transform2d& surfaceFromCanvas) const {
  if (!filterCrossesCanvas) {
    return false;
  }
  const auto hint = activeHints_.find(entity);
  const CompositorLayer* layer = findLayer(entity);
  const Vector2i canvasSize = BitmapDimensionsForViewport(viewport);
  return hint != activeHints_.end() &&
         hint->second.interactionKind() == InteractionHint::ActiveDrag && layer != nullptr &&
         !layer->isDirty() && layer->hasRenderablePayload() &&
         !layer->canvasFromBitmap().isTranslation() && layer->payloadRaster().has_value() &&
         layer->payloadRaster()->canvasSize == canvasSize &&
         SameTransformNear(layer->payloadRaster()->surfaceFromCanvas, surfaceFromCanvas);
}

std::optional<CompositorController::PromoteRefusalReason>
CompositorController::interactionRefusalForFrame(Registry& registry, Entity entity,
                                                 const RenderViewport& viewport,
                                                 const Transform2d& surfaceFromCanvas,
                                                 bool allowAffineDragPreview) {
  if (!registry.valid(entity)) {
    return PromoteRefusalReason::InvalidEntity;
  }
  bool filterCrossesCanvas = false;
  const auto reason = interactionRefusalForViewport(registry, entity, viewport, surfaceFromCanvas,
                                                    &filterCrossesCanvas);
  if (allowAffineDragPreview &&
      canKeepAffineFilterDragPreview(entity, filterCrossesCanvas, viewport, surfaceFromCanvas)) {
    return std::nullopt;
  }
  return reason;
}

namespace {

uint8_t LayerClippedCanvasEdges(const CompositorLayer& layer) {
  return layer.payloadRaster().has_value() ? layer.payloadRaster()->clippedCanvasEdges
                                           : CompositorLayer::kClipEdgeNone;
}

bool TranslationRevealsClippedEdge(uint8_t clippedEdges, const Vector2d& translation) {
  constexpr double kEpsilon = 1e-6;
  return ((clippedEdges & CompositorLayer::kClipEdgeLeft) != 0 && translation.x > kEpsilon) ||
         ((clippedEdges & CompositorLayer::kClipEdgeTop) != 0 && translation.y > kEpsilon) ||
         ((clippedEdges & CompositorLayer::kClipEdgeRight) != 0 && translation.x < -kEpsilon) ||
         ((clippedEdges & CompositorLayer::kClipEdgeBottom) != 0 && translation.y < -kEpsilon);
}

bool CanReuseClippedOrFilteredMovedBounds(bool filtered, bool unclippedInteractionLayer,
                                          const Box2d& stampBounds, const Box2d& newBounds,
                                          const RenderViewport& viewport) {
  if (!filtered) {
    return PaddedBoundsMissCanvas(newBounds, kLayerEdgePaddingPx, viewport.size);
  }
  if (PaddedLayerBoundsCrossCanvas(newBounds, viewport)) {
    return false;
  }
  return unclippedInteractionLayer || !PaddedLayerBoundsCrossCanvas(stampBounds, viewport);
}

}  // namespace

bool CompositorController::canReuseTranslatedLayerForFastPath(
    Registry& registry, Entity entity, const CompositorLayer& layer,
    const components::RenderingInstanceComponent& instance, const RenderViewport& viewport,
    const Transform2d& surfaceFromCanvas, const Transform2d& bitmapEntityFromEntity) const {
  const uint8_t clippedEdges = LayerClippedCanvasEdges(layer);
  const bool clipped = clippedEdges != CompositorLayer::kClipEdgeNone;
  const bool unclippedInteractionLayer = activeHints_.contains(entity) && !clipped;
  const bool filtered = instance.resolvedFilter.has_value();
  if (!filtered && !clipped) {
    return true;
  }
  if (!bitmapEntityFromEntity.isTranslation()) {
    return unclippedInteractionLayer;
  }
  if (!filtered &&
      !TranslationRevealsClippedEdge(clippedEdges, bitmapEntityFromEntity.translation())) {
    return true;
  }
  const Transform2d prevCanvasFromBitmap = layer.bitmapEntityFromWorldTransform()->inverse() *
                                           (instance.worldFromEntityTransform * surfaceFromCanvas);
  if (!prevCanvasFromBitmap.isTranslation()) {
    return unclippedInteractionLayer;
  }
  if (WithoutComposeTranslationResidue(bitmapEntityFromEntity).isIdentity() &&
      WithoutComposeTranslationResidue(prevCanvasFromBitmap).isIdentity()) {
    return true;
  }

  RendererDriver boundsDriver(renderer());
  const std::optional<Box2d> currentRicBounds = boundsDriver.computeEntityRangeBounds(
      registry, layer.firstEntity(), layer.lastEntity(), viewport, surfaceFromCanvas,
      RendererDriver::EntityRangeBoundsOptions{
          .clipToCanvas = false,
          .allowMaskSuperset = true,
      });
  if (!currentRicBounds.has_value()) {
    return false;
  }
  const Vector2d prevOffset = prevCanvasFromBitmap.translation();
  const Vector2d newOffset = bitmapEntityFromEntity.translation();
  const Box2d stampBounds(currentRicBounds->topLeft - prevOffset,
                          currentRicBounds->bottomRight - prevOffset);
  const Box2d newBounds(stampBounds.topLeft + newOffset, stampBounds.bottomRight + newOffset);
  return CanReuseClippedOrFilteredMovedBounds(filtered, unclippedInteractionLayer, stampBounds,
                                              newBounds, viewport);
}

namespace {

bool HasOnlySettledTransformFlags(uint16_t flags) {
  constexpr uint16_t kSettledTransformFlags =
      components::DirtyFlagsComponent::Layout | components::DirtyFlagsComponent::Transform |
      components::DirtyFlagsComponent::WorldTransform |
      components::DirtyFlagsComponent::RenderInstance | components::DirtyFlagsComponent::Paint;
  return flags != 0 && (flags & ~kSettledTransformFlags) == 0;
}

bool IsReusableSingleEntityLayer(const CompositorLayer* layer, Entity entity) {
  if (layer == nullptr || layer->firstEntity() != entity || layer->lastEntity() != entity) {
    return false;
  }
  return layer->hasRenderablePayload() && !layer->isDirty() &&
         layer->bitmapEntityFromWorldTransform().has_value();
}

bool HasFullRebuildRenderState(const components::RenderTreeState* renderState) {
  return renderState != nullptr &&
         (renderState->needsFullStyleRecompute || renderState->needsInstanceRebuild);
}

uint16_t ReadCombinedDirtyFlags(Registry& registry, const components::RenderTreeState* renderState,
                                Entity entity) {
  uint16_t flags = 0;
  if (const auto* liveDirty = registry.try_get<components::DirtyFlagsComponent>(entity)) {
    flags |= liveDirty->flags;
  }
  if (renderState != nullptr) {
    if (const auto it = renderState->unrenderedDirtyFlags.find(entity);
        it != renderState->unrenderedDirtyFlags.end()) {
      flags |= it->second;
    }
  }
  return flags;
}

void ClearUnrenderedRenderState(components::RenderTreeState* renderState) {
  if (renderState != nullptr) {
    renderState->hasUnrenderedChanges = false;
    renderState->unrenderedNeedsFullRebuild = false;
    renderState->unrenderedDirtyFlags.clear();
  }
}

void PruneEntityDirtyState(Registry& registry, components::RenderTreeState* renderState,
                           Entity entity) {
  registry.remove<components::DirtyFlagsComponent>(entity);
  if (renderState == nullptr) {
    return;
  }
  renderState->unrenderedDirtyFlags.erase(entity);
  if (renderState->unrenderedDirtyFlags.empty() && !renderState->unrenderedNeedsFullRebuild) {
    renderState->hasUnrenderedChanges = false;
  }
}

bool AnyEntityHasNonPositionFlags(Registry& registry,
                                  const components::RenderTreeState* renderState,
                                  const std::vector<Entity>& entities) {
  constexpr uint16_t kPositionOnlyFlags = components::DirtyFlagsComponent::Layout |
                                          components::DirtyFlagsComponent::Transform |
                                          components::DirtyFlagsComponent::WorldTransform |
                                          components::DirtyFlagsComponent::RenderInstance;
  for (const Entity entity : entities) {
    if ((ReadCombinedDirtyFlags(registry, renderState, entity) & ~kPositionOnlyFlags) != 0) {
      return true;
    }
  }
  return false;
}

bool MatchesComposedTranslation(const Transform2d& newCanvasFromBitmap,
                                const Transform2d& composedCanvasFromBitmap) {
  if (!newCanvasFromBitmap.isTranslation()) {
    return false;
  }
  const Transform2d composedCanvasFromNewCanvas =
      newCanvasFromBitmap.inverse() * composedCanvasFromBitmap;
  return composedCanvasFromNewCanvas.isTranslation() &&
         WithoutComposeTranslationResidue(composedCanvasFromNewCanvas).isIdentity();
}

}  // namespace

bool CompositorController::isAlreadyComposedSettledLayerTransform(
    Registry& registry, Entity entity, uint16_t flags, const RenderViewport& viewport,
    const Transform2d& surfaceFromCanvas) const {
  if (!HasOnlySettledTransformFlags(flags) || !registry.valid(entity) ||
      !registry.all_of<components::RenderingInstanceComponent>(entity)) {
    return false;
  }
  const CompositorLayer* layer = findLayer(entity);
  if (!IsReusableSingleEntityLayer(layer, entity)) {
    return false;
  }
  if (registry.get<components::RenderingInstanceComponent>(entity).resolvedFilter.has_value()) {
    return false;
  }

  const Transform2d currentCanvasFromEntity =
      CurrentWorldFromEntity(registry, entity) * surfaceFromCanvas;
  const Transform2d newCanvasFromBitmap =
      layer->bitmapEntityFromWorldTransform()->inverse() * currentCanvasFromEntity;
  if (!MatchesComposedTranslation(newCanvasFromBitmap, layer->canvasFromBitmap())) {
    return false;
  }
  if (WithoutComposeTranslationResidue(newCanvasFromBitmap).isIdentity()) {
    return true;
  }
  return canReuseTranslatedNonInteractionLayer(registry, *layer, viewport, surfaceFromCanvas,
                                               newCanvasFromBitmap.translation());
}

void CompositorController::pruneAlreadyComposedSettledTransforms(
    Registry& registry, const RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
    bool needsFullRebuild, std::vector<Entity>& dirtyEntitySnapshot,
    std::vector<Entity>& transformDirtyEntities, bool& hadUnrenderedChanges,
    bool& unrenderedNonPositionDirty) {
  auto* renderState = registry.ctx().find<components::RenderTreeState>();
  if (needsFullRebuild || HasFullRebuildRenderState(renderState) || dirtyEntitySnapshot.empty()) {
    return;
  }

  std::vector<Entity> remainingDirty;
  remainingDirty.reserve(dirtyEntitySnapshot.size());
  bool prunedAny = false;
  for (const Entity entity : dirtyEntitySnapshot) {
    const uint16_t flags = ReadCombinedDirtyFlags(registry, renderState, entity);
    if (isAlreadyComposedSettledLayerTransform(registry, entity, flags, viewport,
                                               surfaceFromCanvas)) {
      PruneEntityDirtyState(registry, renderState, entity);
      prunedAny = true;
    } else {
      remainingDirty.push_back(entity);
    }
  }
  if (!prunedAny) {
    return;
  }

  dirtyEntitySnapshot = std::move(remainingDirty);
  std::erase_if(transformDirtyEntities, [&](Entity entity) {
    return std::find(dirtyEntitySnapshot.begin(), dirtyEntitySnapshot.end(), entity) ==
           dirtyEntitySnapshot.end();
  });
  if (dirtyEntitySnapshot.empty()) {
    hadUnrenderedChanges = false;
    unrenderedNonPositionDirty = false;
    ClearUnrenderedRenderState(renderState);
  } else {
    hadUnrenderedChanges = renderState != nullptr && renderState->hasUnrenderedChanges;
    unrenderedNonPositionDirty =
        AnyEntityHasNonPositionFlags(registry, renderState, dirtyEntitySnapshot);
  }
}

bool CompositorController::canReuseTranslatedNonInteractionLayer(
    Registry& registry, const CompositorLayer& layer, const RenderViewport& viewport,
    const Transform2d& surfaceFromCanvas, const Vector2d& translation) const {
  const auto& instance = registry.get<components::RenderingInstanceComponent>(layer.entity());
  const bool filtered = instance.resolvedFilter.has_value();
  const uint8_t clippedEdges = LayerClippedCanvasEdges(layer);
  if (!filtered && !TranslationRevealsClippedEdge(clippedEdges, translation)) {
    return true;
  }
  RendererDriver boundsDriver(renderer());
  const std::optional<Box2d> newBounds = boundsDriver.computeEntityRangeBounds(
      registry, layer.firstEntity(), layer.lastEntity(), viewport, surfaceFromCanvas,
      RendererDriver::EntityRangeBoundsOptions{
          .clipToCanvas = false,
          .allowMaskSuperset = true,
      });
  if (!newBounds.has_value()) {
    return false;
  }
  const Box2d stampBounds(newBounds->topLeft - translation, newBounds->bottomRight - translation);
  return CanReuseClippedOrFilteredMovedBounds(filtered, /*unclippedInteractionLayer=*/false,
                                              stampBounds, *newBounds, viewport);
}

void CompositorController::updateTranslatedLayerComposeTransforms(
    Registry& registry, const RenderViewport& viewport, const Transform2d& surfaceFromCanvas) {
  for (auto& layer : layers_) {
    if (!layer.hasRenderablePayload() || !layer.bitmapEntityFromWorldTransform().has_value()) {
      continue;
    }
    if (!registry.valid(layer.entity()) ||
        !registry.all_of<components::RenderingInstanceComponent>(layer.entity())) {
      continue;
    }
    const auto& instance = registry.get<components::RenderingInstanceComponent>(layer.entity());
    const Transform2d& bitmapEntityFromWorldAtStamp = *layer.bitmapEntityFromWorldTransform();
    const Transform2d canvasFromBitmap = bitmapEntityFromWorldAtStamp.inverse() *
                                         (instance.worldFromEntityTransform * surfaceFromCanvas);
    if (!canvasFromBitmap.isTranslation()) {
      continue;
    }
    const Transform2d snappedCanvasFromBitmap = WithoutComposeTranslationResidue(canvasFromBitmap);
    const bool needsCanvasReuseCheck =
        LayerClippedCanvasEdges(layer) != CompositorLayer::kClipEdgeNone ||
        !activeHints_.contains(layer.entity());
    if (needsCanvasReuseCheck && !snappedCanvasFromBitmap.isIdentity() &&
        !canReuseTranslatedNonInteractionLayer(registry, layer, viewport, surfaceFromCanvas,
                                               snappedCanvasFromBitmap.translation())) {
      layer.markDirty();
      continue;
    }
    layer.setCanvasFromBitmap(snappedCanvasFromBitmap);
  }
}

bool CompositorController::hasDirtyFilteredInteraction(
    Registry& registry, const std::vector<Entity>& transformDirtyEntities) const {
  for (const auto& [entity, hint] : activeHints_) {
    if (std::ranges::find(transformDirtyEntities, entity) == transformDirtyEntities.end()) {
      continue;
    }
    const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
    if (instance != nullptr && instance->resolvedFilter.has_value()) {
      return true;
    }
  }
  return false;
}

bool CompositorController::hasDirtyMarkedInteraction(
    Registry& registry, const std::vector<Entity>& dirtyEntities) const {
  for (const auto& [entity, hint] : activeHints_) {
    if (std::ranges::find(dirtyEntities, entity) == dirtyEntities.end()) {
      continue;
    }
    const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
    if (instance != nullptr &&
        (instance->markerStart.has_value() || instance->markerMid.has_value() ||
         instance->markerEnd.has_value())) {
      return true;
    }
  }
  return false;
}

bool CompositorController::hasChangedInteraction(Registry& registry,
                                                 const std::vector<Entity>& dirtyEntities,
                                                 bool boundsMayHaveChanged) const {
  return boundsMayHaveChanged || hasDirtyMarkedInteraction(registry, dirtyEntities);
}

bool CompositorController::interactionBoundsMayHaveChanged(Registry& registry,
                                                           const std::vector<Entity>& dirtyEntities,
                                                           bool idsChanged,
                                                           bool renderTreeRebuilt) const {
  if (activeHints_.empty()) {
    return false;
  }
  // An `id` edit or a rebuilt render tree can retarget what any interaction entity references.
  if (idsChanged || renderTreeRebuilt) {
    return true;
  }
  // Any change beyond a position can change what an interaction entity draws: its own style,
  // paint, filter or geometry, or that of content it references, such as the target of a `<use>`.
  // A transform-only drag changes positions only, so it keeps its fast path.
  constexpr uint16_t kPositionFlags = components::DirtyFlagsComponent::Layout |
                                      components::DirtyFlagsComponent::Transform |
                                      components::DirtyFlagsComponent::WorldTransform |
                                      components::DirtyFlagsComponent::RenderInstance;
  return std::any_of(dirtyEntities.begin(), dirtyEntities.end(), [&](Entity entity) {
    const auto* dirty = registry.try_get<components::DirtyFlagsComponent>(entity);
    return dirty != nullptr && (dirty->flags & ~kPositionFlags) != 0;
  });
}

void CompositorController::clearCachedRefusalIfDocumentChanged(bool documentNeedsPrepare) {
  if (!documentNeedsPrepare) {
    return;
  }
  failedExclusiveInteractionRoot_ = entt::null;
  failedExclusiveCanvasSize_ = Vector2i::Zero();
}

void CompositorController::withdrawOutgrownAdmissions(Registry& registry,
                                                      const RenderViewport& viewport,
                                                      const Transform2d& surfaceFromCanvas,
                                                      const ResolveOptions& resolveOptions) {
  const CompositorLayer::AdmissionRaster raster{.canvasSize = BitmapDimensionsForViewport(viewport),
                                                .contentScale = ContentScale(surfaceFromCanvas)};
  std::vector<Entity> outgrown;
  for (CompositorLayer& layer : layers_) {
    if (layer.admissionRaster().has_value() && activeHints_.contains(layer.entity()) &&
        RasterOutgrows(raster, *layer.admissionRaster())) {
      layer.setAdmissionRaster(std::nullopt);
      outgrown.push_back(layer.entity());
    }
  }
  if (!outgrown.empty()) {
    // The raster change already marked every tile dirty; only the layer set changes here.
    for (const Entity entity : outgrown) {
      activeHints_.erase(entity);
      pendingDemotions_.erase(entity);
      clearTransientInteractionOwner(entity);
    }
    resolveLayerAssignments(registry, resolveOptions);
    reconcileLayers(registry);
  }
  static_cast<void>(
      withdrawMemoryGrownAdmissions(registry, viewport, surfaceFromCanvas, resolveOptions));
}

bool CompositorController::withdrawMemoryGrownAdmissions(Registry& registry,
                                                         const RenderViewport& viewport,
                                                         const Transform2d& surfaceFromCanvas,
                                                         const ResolveOptions& resolveOptions) {
  if (!retainedMemoryAtBudget()) {
    return false;
  }
  const CompositorLayer::AdmissionRaster raster{.canvasSize = BitmapDimensionsForViewport(viewport),
                                                .contentScale = ContentScale(surfaceFromCanvas)};
  const BitmapMemoryBreakdown breakdown = bitmapMemoryBreakdown();
  const size_t heapBitmapBytes = breakdown.segmentBitmapBytes + breakdown.layerBitmapBytes;
  const size_t retainedBytes =
      heapBitmapBytes + breakdown.segmentTextureBytes + breakdown.layerTextureBytes;

  std::vector<Entity> withdrawn;
  for (CompositorLayer& layer : layers_) {
    const bool eligible = layer.admissionRaster().has_value() &&
                          activeHints_.contains(layer.entity()) &&
                          !RasterOutgrows(raster, *layer.admissionRaster()) &&
                          RetainedMemoryExceedsSettledAdmission(*layer.admissionRaster(),
                                                                retainedBytes, heapBitmapBytes);
    if (eligible) {
      layer.markDirty();
      layer.setAdmissionRaster(std::nullopt);
      withdrawn.push_back(layer.entity());
    }
  }
  if (withdrawn.empty()) {
    return false;
  }
  for (const Entity entity : withdrawn) {
    activeHints_.erase(entity);
    pendingDemotions_.erase(entity);
    clearTransientInteractionOwner(entity);
    failedExclusiveInteractionRoot_ = entity;
    failedExclusiveCanvasSize_ = raster.canvasSize;
    failedExclusiveSurfaceFromCanvas_ = surfaceFromCanvas;
    failedInteractionRefusalReason_ = PromoteRefusalReason::MemoryLimit;
  }
  resolveLayerAssignments(registry, resolveOptions);
  reconcileLayers(registry);
  splitStaticLayersEntity_ = entt::null;
  splitStaticLayersViewport_ = Vector2i::Zero();
  return true;
}

void CompositorController::rasterizeAfterAdmissionWithdrawal(const RenderViewport& viewport,
                                                             const Transform2d& surfaceFromCanvas,
                                                             const Vector2i& currentCanvasSize) {
  for (auto& layer : layers_) {
    const bool immediateDragReuse = CanReuseImmediateDragLayer(layer, /*rootDirty=*/false);
    const bool needsRaster =
        (layer.isDirty() || layer.isImmediate() || !layer.hasRenderablePayload()) &&
        !immediateDragReuse;
    if (!needsRaster) {
      continue;
    }
    if (isCancelled()) {
      return;
    }
    rasterizeLayer(layer, viewport, surfaceFromCanvas);
    if (layer.isImmediate()) {
      lastRenderFrameStats_.immediateRasterizeMs += layer.lastRasterizeMs();
      ++lastRenderFrameStats_.immediateTileCount;
    } else {
      lastRenderFrameStats_.cachedRasterizeMs += layer.lastRasterizeMs();
      ++lastRenderFrameStats_.cachedTileCount;
    }
  }
  releaseLayerPayloadsOfAnotherRaster(currentCanvasSize, surfaceFromCanvas);
  if (isCancelled()) {
    return;
  }
  static_cast<void>(resyncSegmentsToLayerSet(currentCanvasSize, surfaceFromCanvas));
  rasterizeDirtyStaticSegments(viewport, surfaceFromCanvas);
}

void CompositorController::updateSplitStaticLayersTarget(const Vector2i& currentCanvasSize) {
  uint32_t liveHints = 0;
  Entity liveDragCandidate = entt::null;
  for (const auto& [hintEntity, hint] : activeHints_) {
    if (pendingDemotions_.contains(hintEntity)) {
      continue;
    }
    ++liveHints;
    liveDragCandidate = hintEntity;
  }
  if (liveHints == 1 && findLayer(liveDragCandidate) != nullptr) {
    splitStaticLayersEntity_ = liveDragCandidate;
    splitStaticLayersViewport_ = currentCanvasSize;
  } else {
    splitStaticLayersEntity_ = entt::null;
    splitStaticLayersViewport_ = Vector2i::Zero();
  }
}

void CompositorController::recordSettledAdmissionMemory(const RenderViewport& viewport,
                                                        const Transform2d& surfaceFromCanvas) {
  if (isCancelled() || !hasCompleteTileSetForPresentation()) {
    return;
  }
  const CompositorLayer::AdmissionRaster raster{.canvasSize = BitmapDimensionsForViewport(viewport),
                                                .contentScale = ContentScale(surfaceFromCanvas)};
  const BitmapMemoryBreakdown breakdown = bitmapMemoryBreakdown();
  const size_t heapBitmapBytes = breakdown.segmentBitmapBytes + breakdown.layerBitmapBytes;
  const size_t retainedBytes =
      heapBitmapBytes + breakdown.segmentTextureBytes + breakdown.layerTextureBytes;

  for (CompositorLayer& layer : layers_) {
    const bool matchesRaster = layer.admissionRaster().has_value() &&
                               activeHints_.contains(layer.entity()) &&
                               SameAdmissionRaster(raster, *layer.admissionRaster());
    if (!matchesRaster) {
      continue;
    }
    CompositorLayer::AdmissionRaster updated = *layer.admissionRaster();
    updated.settledRetainedBytes = updated.settledRetainedBytes.has_value()
                                       ? std::min(*updated.settledRetainedBytes, retainedBytes)
                                       : retainedBytes;
    updated.settledHeapBitmapBytes =
        updated.settledHeapBitmapBytes.has_value()
            ? std::min(*updated.settledHeapBitmapBytes, heapBitmapBytes)
            : heapBitmapBytes;
    layer.setAdmissionRaster(updated);
  }
}

void CompositorController::finishFrameAfterStaticSegments(Registry& registry,
                                                          const RenderViewport& viewport,
                                                          const Transform2d& surfaceFromCanvas,
                                                          const ResolveOptions& resolveOptions,
                                                          const Vector2i& currentCanvasSize) {
  // A pan or DOM edit at a fixed canvas size and content scale only materializes new tiles during
  // the rasterize passes above. Re-check settled interaction admissions now so promotions whose
  // retained tile set grew past the budget are withdrawn in the same frame and composed cleanly.
  if (!isCancelled() &&
      withdrawMemoryGrownAdmissions(registry, viewport, surfaceFromCanvas, resolveOptions)) {
    if (layers_.empty()) {
      renderAfterLastLayerRemoved(viewport, surfaceFromCanvas);
      return;
    }
    rasterizeAfterAdmissionWithdrawal(viewport, surfaceFromCanvas, currentCanvasSize);
    if (isCancelled()) {
      return;
    }
  }

  updateSplitStaticLayersTarget(currentCanvasSize);

  {
    ZoneScopedN("Compositor::composeLayers");
    composeLayers(viewport, surfaceFromCanvas);
  }

  recordSettledAdmissionMemory(viewport, surfaceFromCanvas);

  if (config_.verifyPixelIdentity) {
    verifyComposedPixelIdentity(viewport, surfaceFromCanvas);
  }
}

bool CompositorController::shouldRecheckInteractionHints(
    Registry& registry, bool firstViewport, bool surfaceChanged, bool viewportSizeChanged,
    const std::vector<Entity>& dirtyEntities, const std::vector<Entity>& transformDirtyEntities,
    bool boundsMayHaveChanged) const {
  if (skipInteractionBoundsRecheckForTesting_) {
    return false;
  }
  return firstViewport || surfaceChanged || viewportSizeChanged ||
         hasDirtyFilteredInteraction(registry, transformDirtyEntities) ||
         hasChangedInteraction(registry, dirtyEntities, boundsMayHaveChanged);
}

void CompositorController::dropOversizedInteractionHintsForViewport(
    Registry& registry, const RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
    bool firstViewport, bool surfaceChanged, bool viewportSizeChanged,
    const std::vector<Entity>& dirtyEntities, const std::vector<Entity>& transformDirtyEntities,
    bool allowAffineDragPreview, bool boundsMayHaveChanged) {
  // A style edit can add unbounded marker geometry to an already-promoted shape, and an edit of
  // what an element draws or references (a `<use>` whose target stops resolving after an `href` or
  // `id` edit, or whose target stops drawing) can leave it with no bounds at all.
  if (!shouldRecheckInteractionHints(registry, firstViewport, surfaceChanged, viewportSizeChanged,
                                     dirtyEntities, transformDirtyEntities, boundsMayHaveChanged)) {
    return;
  }
  std::vector<std::pair<Entity, PromoteRefusalReason>> refused;
  for (const auto& [entity, hint] : activeHints_) {
    const auto reason = interactionRefusalForFrame(registry, entity, viewport, surfaceFromCanvas,
                                                   allowAffineDragPreview);
    if (reason.has_value()) {
      refused.emplace_back(entity, *reason);
    }
  }
  if (refused.empty()) {
    return;
  }
  for (const auto& [entity, reason] : refused) {
    // The same entity may retain a mandatory filter/clip layer after its interaction hint is
    // removed. Its selected full-object payload has a different raster clip than the owning
    // layer, so repaint it in this frame before publishing the restored topology.
    if (CompositorLayer* layer = findLayer(entity)) {
      layer->markDirty();
    }
    activeHints_.erase(entity);
    pendingDemotions_.erase(entity);
    clearTransientInteractionOwner(entity);
    if (reason == PromoteRefusalReason::MemoryLimit) {
      failedExclusiveInteractionRoot_ = entity;
      failedExclusiveCanvasSize_ = BitmapDimensionsForViewport(viewport);
      failedExclusiveSurfaceFromCanvas_ = surfaceFromCanvas;
      failedInteractionRefusalReason_ = reason;
    }
  }
  resolveLayerAssignments(registry);
  reconcileLayers(registry);
  markAllSegmentsDirty();
  splitStaticLayersEntity_ = entt::null;
  splitStaticLayersViewport_ = Vector2i::Zero();
}

bool CompositorController::assignInteractionLayer(Registry& registry, Entity entity,
                                                  InteractionHint interactionKind,
                                                  bool needsExclusiveLayer,
                                                  bool suspendBucketAncestors) {
  if (needsExclusiveLayer) {
    exclusiveInteractionRoot_ = entity;
  }
  if (suspendBucketAncestors) {
    selectedBucketDescendant_ = entity;
  }
  ScopedCompositorHint hint =
      config_.autoPromoteInteractions
          ? ScopedCompositorHint::Interaction(registry, entity, interactionKind)
          : ScopedCompositorHint::Explicit(registry, entity);
  const auto [it, inserted] = activeHints_.try_emplace(entity, std::move(hint));
  UTILS_RELEASE_ASSERT(inserted);
  static_cast<void>(it);
  resolveLayerAssignments(registry);
  reconcileLayers(registry);
  const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(entity);
  if (assignment != nullptr && assignment->layerId != 0) {
    CompositorLayer* layer = findLayer(entity);
    if (layer != nullptr && hasLastViewport_ && hasLastSurfaceFromCanvas_) {
      layer->setAdmissionRaster(
          CompositorLayer::AdmissionRaster{.canvasSize = BitmapDimensionsForViewport(lastViewport_),
                                           .contentScale = ContentScale(lastSurfaceFromCanvas_)});
    }
    return true;
  }
  activeHints_.erase(entity);
  clearTransientInteractionOwner(entity);
  resolveLayerAssignments(registry);
  reconcileLayers(registry);
  return false;
}

CompositorController::PromoteResult CompositorController::promoteEntity(
    Entity entity, InteractionHint interactionKind) {
  Registry& registry = document().registry();
  noteActiveDragPromote(entity, interactionKind);
  endOwningTilesDragUnlessContinuedBy(entity, interactionKind);
  if (const auto refusal = validatePromotionTarget(registry, entity)) {
    return *refusal;
  }
  if (failedExclusiveInteractionRoot_ != entt::null) {
    const Vector2i currentCanvas =
        hasLastViewport_ ? BitmapDimensionsForViewport(lastViewport_) : Vector2i::Zero();
    if (failedExclusiveInteractionRoot_ == entity && failedExclusiveCanvasSize_ == currentCanvas &&
        hasLastSurfaceFromCanvas_ &&
        SameTransformNear(failedExclusiveSurfaceFromCanvas_, lastSurfaceFromCanvas_)) {
      return refusePromotion(entity, failedInteractionRefusalReason_);
    }
    failedExclusiveInteractionRoot_ = entt::null;
    failedExclusiveCanvasSize_ = Vector2i::Zero();
  }

  // Filter-only mode needs resolved ancestor styles even on a cold editor selection.
  prepareColdFilterOnlyPromotion(registry);
  bool suspendBucketAncestors = false;
  if (const auto refusal = classifyPromotionContext(registry, entity, &suspendBucketAncestors)) {
    noteRefusedPromotion(entity, *refusal, interactionKind);
    return *refusal;
  }
  endOwningTilesDragOf(entity);

  // A selection hint can upgrade to ActiveDrag without dropping its retained tile.
  pendingDemotions_.erase(entity);
  if (refreshExistingInteraction(entity, interactionKind)) {
    return PromoteResult{PromoteResult::PromotedLayer};
  }
  if (activeHints_.size() >= static_cast<size_t>(kMaxCompositorLayers)) {
    return refusePromotion(entity, PromoteRefusalReason::LayerLimit);
  }
  if (retainedMemoryAtBudget()) {
    return refusePromotion(entity, PromoteRefusalReason::MemoryLimit);
  }

  bool needsExclusiveLayer = false;
  if (const auto refusal = validateExclusiveParent(registry, entity, &needsExclusiveLayer)) {
    return *refusal;
  }
  if (const auto refusal = validateFullInteractionBounds(registry, entity)) {
    return *refusal;
  }
  if (!assignInteractionLayer(registry, entity, interactionKind, needsExclusiveLayer,
                              suspendBucketAncestors)) {
    return refusePromotion(entity, PromoteRefusalReason::DescendantPromoted);
  }

  // The preserving segment resync on the next frame retains every unaffected paint-order tile.
  lastPromoteRefusalReason_ = PromoteRefusalReason::None;
  lastPromoteRefusalEntity_ = entt::null;
  return PromoteResult{PromoteResult::PromotedLayer};
}

void CompositorController::demoteEntity(Entity entity) {
  // Layer-set hysteresis. Don't run the
  // resolver / reconcileLayers immediately; queue the demotion
  // against a frame counter and let the layer + hint linger.
  // `promoteEntity` for the same entity within the window cancels
  // the queued demotion and reuses the cached bitmap (no
  // `resyncSegmentsToLayerSet` churn). Once the counter expires,
  // `processPendingDemotions` runs the deferred cleanup in a batch.
  //
  // Only entities currently in `activeHints_` qualify. Mandatory-
  // detector hints / complexity-bucket hints live in separate maps
  // and aren't part of the explicit promote/demote API, so calling
  // `demoteEntity` for those is a silent no-op (matching the
  // pre-hysteresis behaviour, where the `activeHints_.find` miss was also
  // a no-op).
  endOwningTilesDragOf(entity);
  if (!activeHints_.contains(entity)) {
    return;
  }

  if (exclusiveInteractionRoot_ == entity || selectedBucketDescendant_ == entity) {
    // Keeping the parent through the normal 30-frame hysteresis would overlap a newly selected
    // child with its exclusive bitmap. Restore the descendants' mandatory assignments on the
    // target switch instead of keeping two views of the same pixels alive.
    exclusiveInteractionRoot_ = entt::null;
    selectedBucketDescendant_ = entt::null;
    activeHints_.erase(entity);
    pendingDemotions_.erase(entity);
    Registry& registry = document().registry();
    resolveLayerAssignments(registry);
    reconcileLayers(registry);
    splitStaticLayersEntity_ = entt::null;
    splitStaticLayersViewport_ = Vector2i::Zero();
    return;
  }

  // Hysteresis only makes sense for live entities that can be promoted again.
  // Detached entities must leave `activeHints_` immediately so stale
  // paint-order ranges cannot survive deletion.
  Registry& registry = document().registry();
  const Entity rootEntity = document().svgElement().unsafeEntityHandle().entity();
  if (!IsEntityInLiveTree(registry, entity, rootEntity)) {
    activeHints_.erase(entity);
    pendingDemotions_.erase(entity);
    if (splitStaticLayersEntity_ == entity) {
      splitStaticLayersEntity_ = entt::null;
      splitStaticLayersViewport_ = Vector2i::Zero();
    }
    return;
  }

  pendingDemotions_[entity] = kDemotionHysteresisFrames;

  // The split bg / drag / fg cache is keyed on the editor's current
  // drag entity. Even though the layer lives on through the hysteresis
  // window, the editor's view of "this entity is the drag target" is
  // over - clear `splitStaticLayersEntity_` so the next
  // `snapshotTilesForUpload` doesn't mark the about-to-be-demoted
  // layer with `isDragTarget=true`.
  splitStaticLayersEntity_ = entt::null;
  splitStaticLayersViewport_ = Vector2i::Zero();
}

void CompositorController::flushPendingDemotionsForTesting() {
  if (pendingDemotions_.empty()) {
    return;
  }
  // Drop the per-entry counters to zero so the next processing pass
  // expires all of them. We can't just `clear()` + erase from
  // `activeHints_` because the deferred resolver / reconcile work
  // still needs to run - push it through the normal path.
  for (auto& [entity, frames] : pendingDemotions_) {
    frames = 0;
  }
  processPendingDemotions(document().registry());
}

void CompositorController::processPendingDemotions(Registry& registry) {
  if (pendingDemotions_.empty()) {
    return;
  }

  std::vector<Entity> expired;
  for (auto it = pendingDemotions_.begin(); it != pendingDemotions_.end();) {
    if (it->second > 0) {
      --it->second;
      ++it;
    } else {
      expired.push_back(it->first);
      it = pendingDemotions_.erase(it);
    }
  }
  // Decrement-then-act: an entry minted this frame (count =
  // `kDemotionHysteresisFrames`) needs `kDemotionHysteresisFrames`
  // calls to this function before it fires. The `> 0` check above
  // means a fresh entry is decremented to `kDemotionHysteresisFrames
  // - 1` on the first call and only enters the `expired` bucket
  // when it would otherwise tick below zero.
  if (expired.empty()) {
    return;
  }

  for (Entity entity : expired) {
    activeHints_.erase(entity);
    if (exclusiveInteractionRoot_ == entity) {
      exclusiveInteractionRoot_ = entt::null;
    }
    if (selectedBucketDescendant_ == entity) {
      selectedBucketDescendant_ = entt::null;
    }
  }
  // Batch a single resolver + reconcile pass for all expirations
  // - the loop above might have removed several hints at once, and
  // running the resolver per-entity would N² the segment cache
  // rebuild. `resyncSegmentsToLayerSet` (called from
  // `renderFrame`'s normal flow later this tick) preserves every
  // segment whose boundary pair survived the layer removals.
  resolveLayerAssignments(registry);
  reconcileLayers(registry);
}

bool CompositorController::dropUnsafeInteractionHints(Registry& registry) {
  std::vector<Entity> droppedEntities;
  droppedEntities.reserve(activeHints_.size());
  for (const auto& [entity, hint] : activeHints_) {
    (void)hint;
    const bool hasNoRenderInstance =
        !registry.valid(entity) || !registry.all_of<components::RenderingInstanceComponent>(entity);
    const bool hasCompositingAncestor =
        !hasNoRenderInstance && HasCompositingBreakingAncestor(registry, entity);
    const bool hasPromotedAncestor = !hasNoRenderInstance && HasAssignedAncestor(registry, entity);
    const bool hasPromotedDescendant =
        !hasNoRenderInstance && HasAssignedDescendant(registry, entity);
    if (hasNoRenderInstance || hasCompositingAncestor || hasPromotedAncestor ||
        hasPromotedDescendant) {
      droppedEntities.push_back(entity);
    }
  }

  if (droppedEntities.empty()) {
    return false;
  }

  for (const Entity entity : droppedEntities) {
    activeHints_.erase(entity);
    pendingDemotions_.erase(entity);
    clearTransientInteractionOwner(entity);
    if (splitStaticLayersEntity_ == entity) {
      splitStaticLayersEntity_ = entt::null;
      splitStaticLayersViewport_ = Vector2i::Zero();
    }
  }

  return true;
}

bool CompositorController::isActiveDragTarget(Entity entity) const {
  if (entity == entt::null || pendingDemotions_.contains(entity)) {
    return false;
  }

  const auto hintIt = activeHints_.find(entity);
  return hintIt != activeHints_.end() &&
         hintIt->second.interactionKind() == InteractionHint::ActiveDrag;
}

bool CompositorController::isPromoted(Entity entity) const {
  return activeHints_.contains(entity);
}

bool CompositorController::interactionLayersCover(const std::vector<Entity>& interactionLayerRoots,
                                                  const std::vector<Entity>& entities) const {
  Registry& registry = document().registry();
  return std::ranges::all_of(entities, [&](Entity entity) {
    Entity cursor = entity;
    while (cursor != entt::null && registry.valid(cursor)) {
      if (std::ranges::find(interactionLayerRoots, cursor) != interactionLayerRoots.end()) {
        return true;
      }
      const auto* tree = registry.try_get<donner::components::TreeComponent>(cursor);
      cursor = tree != nullptr ? tree->parent() : entt::null;
    }
    return false;
  });
}

void CompositorController::markPromotedLayerDirty(Entity entity) {
  CompositorLayer* layer = findLayer(entity);
  if (layer != nullptr) {
    layer->markDirty();
  }
}

Transform2d CompositorController::layerComposeOffset(Entity entity) const {
  const CompositorLayer* layer = findLayer(entity);
  return layer ? layer->canvasFromBitmap() : Transform2d();
}

FallbackReason CompositorController::fallbackReasonsOf(Entity entity) const {
  const CompositorLayer* layer = findLayer(entity);
  return layer ? layer->fallbackReasons() : FallbackReason::None;
}

namespace {

void ScaleStraightAlphaOpacityInPlace(std::vector<uint8_t>& rgba, double opacity) {
  if (opacity >= 1.0) {
    return;
  }
  const double clampedOpacity = std::clamp(opacity, 0.0, 1.0);
  for (size_t i = 0; i + 3u < rgba.size(); i += 4u) {
    const uint8_t scaledAlpha =
        static_cast<uint8_t>(std::lround(static_cast<double>(rgba[i + 3u]) * clampedOpacity));
    rgba[i + 3u] = scaledAlpha;
    if (scaledAlpha == 0u) {
      rgba[i + 0u] = 0u;
      rgba[i + 1u] = 0u;
      rgba[i + 2u] = 0u;
    }
  }
}

/// Nearest-neighbor downsample of an RGBA8 bitmap into a straight-alpha thumbnail of at
/// most `kLayerThumbnailMaxSide` on the longer side, preserving aspect.
/// Output is tightly packed straight-alpha (`AlphaType::Unpremultiplied`, no row padding)
/// so the editor can hand it directly to `glTexImage2D` or ImGui texture uploaders.
void BuildThumbnail(const RendererBitmap& bitmap, Vector2i* outDims,
                    std::vector<uint8_t>* outPixels, double opacity = 1.0) {
  *outDims = Vector2i::Zero();
  outPixels->clear();

  if (bitmap.empty()) {
    return;
  }

  const int srcW = bitmap.dimensions.x;
  const int srcH = bitmap.dimensions.y;
  const int longSide = std::max(srcW, srcH);
  const int maxSide = CompositorController::kLayerThumbnailMaxSide;

  int thumbW;
  int thumbH;
  if (longSide <= maxSide) {
    thumbW = srcW;
    thumbH = srcH;
  } else {
    const double scale = static_cast<double>(maxSide) / static_cast<double>(longSide);
    thumbW = std::max(1, static_cast<int>(std::lround(srcW * scale)));
    thumbH = std::max(1, static_cast<int>(std::lround(srcH * scale)));
  }

  outDims->x = thumbW;
  outDims->y = thumbH;
  outPixels->resize(static_cast<size_t>(thumbW) * static_cast<size_t>(thumbH) * 4u);

  const size_t srcRowBytes =
      bitmap.rowBytes != 0u ? bitmap.rowBytes : static_cast<size_t>(srcW) * 4u;

  for (int y = 0; y < thumbH; ++y) {
    const int srcY = std::min(srcH - 1, (y * srcH) / thumbH);
    const uint8_t* srcRow = bitmap.pixels.data() + static_cast<size_t>(srcY) * srcRowBytes;
    uint8_t* dstRow = outPixels->data() + static_cast<size_t>(y) * static_cast<size_t>(thumbW) * 4u;
    for (int x = 0; x < thumbW; ++x) {
      const int srcX = std::min(srcW - 1, (x * srcW) / thumbW);
      const uint8_t* srcPx = srcRow + static_cast<size_t>(srcX) * 4u;
      uint8_t* dstPx = dstRow + static_cast<size_t>(x) * 4u;
      dstPx[0] = srcPx[0];
      dstPx[1] = srcPx[1];
      dstPx[2] = srcPx[2];
      dstPx[3] = srcPx[3];
    }
  }
  if (bitmap.alphaType == AlphaType::Premultiplied) {
    UnpremultiplyRgbaInPlace(*outPixels);
  }
  ScaleStraightAlphaOpacityInPlace(*outPixels, opacity);
}

}  // namespace

std::vector<CompositorController::CompositeTileSnapshot>
CompositorController::snapshotCompositeTiles(SnapshotThumbnails thumbnails) const {
  std::vector<CompositeTileSnapshot> tiles;
  const bool includeThumbnails = thumbnails == SnapshotThumbnails::Include;

  const auto pushPayloadTile = [&tiles, includeThumbnails](
                                   CompositeTileSnapshot::Kind kind, std::string id,
                                   std::string label, const RendererBitmap* bitmap,
                                   const std::shared_ptr<const RendererTextureSnapshot>& texture,
                                   uint64_t generation, double lastRasterizeMs, bool isDragTarget,
                                   const StaticSpanPlan* spanPlan,
                                   const ImmediateLayerPlan* layerPlan, double opacity) {
    CompositeTileSnapshot tile;
    tile.kind = kind;
    tile.id = std::move(id);
    tile.label = std::move(label);
    tile.generation = generation;
    tile.lastRasterizeMs = lastRasterizeMs;
    tile.isDragTarget = isDragTarget;
    tile.opacity = std::clamp(opacity, 0.0, 1.0);
    if (spanPlan != nullptr) {
      tile.immediate = spanPlan->mode == StaticSpanMode::Immediate;
      tile.staticHeuristicImmediate = spanPlan->staticHeuristicImmediate;
      tile.dynamicHeuristicImmediate = spanPlan->dynamicHeuristicImmediate;
      tile.demotedDynamicImmediate = spanPlan->demotedDynamicImmediate;
      tile.immediateBudgetChargeMs = spanPlan->immediateBudgetChargeMs;
      tile.immediateBudgetMs = spanPlan->immediateBudgetMs;
      tile.estimatedDrawOps = spanPlan->estimatedDrawOps;
      tile.estimatedPathVerbs = spanPlan->estimatedPathVerbs;
      tile.hasExpensiveEffect = spanPlan->hasExpensiveEffect;
      tile.visible = spanPlan->visible;
      tile.boundsCanvas = spanPlan->boundsCanvas;
      tile.estimatedRetainedBytes = spanPlan->estimatedRetainedBytes;
      tile.estimatedRedrawCost = spanPlan->estimatedRedrawCost;
      tile.estimatedCacheOverheadCost = spanPlan->estimatedCacheOverheadCost;
      tile.spanRangeLabel = spanPlan->spanRangeLabel;
    } else if (layerPlan != nullptr) {
      tile.immediate = layerPlan->immediate;
      tile.staticHeuristicImmediate = layerPlan->staticHeuristicImmediate;
      tile.dynamicHeuristicImmediate = layerPlan->dynamicHeuristicImmediate;
      tile.demotedDynamicImmediate = layerPlan->demotedDynamicImmediate;
      tile.immediateBudgetChargeMs = layerPlan->immediateBudgetChargeMs;
      tile.immediateBudgetMs = layerPlan->immediateBudgetMs;
      tile.estimatedDrawOps = layerPlan->estimatedDrawOps;
      tile.estimatedPathVerbs = layerPlan->estimatedPathVerbs;
      tile.hasExpensiveEffect = layerPlan->hasExpensiveEffect;
      tile.visible = layerPlan->visible;
      tile.boundsCanvas = layerPlan->boundsCanvas;
      tile.estimatedRetainedBytes = layerPlan->estimatedRetainedBytes;
      tile.estimatedRedrawCost = layerPlan->estimatedRedrawCost;
      tile.estimatedCacheOverheadCost = layerPlan->estimatedCacheOverheadCost;
    }
    tile.hasValidBitmap = (bitmap != nullptr && !bitmap->empty()) || texture != nullptr;
    if (tile.hasValidBitmap) {
      tile.bitmapDims = bitmap != nullptr ? bitmap->dimensions : texture->dimensions();
      if (includeThumbnails && bitmap != nullptr) {
        BuildThumbnail(*bitmap, &tile.thumbnailDims, &tile.thumbnailPixels, opacity);
      }
      tile.textureSnapshot = texture;
    }
    tiles.push_back(std::move(tile));
  };

  // Always emit the full segments+layers paint-order breakdown - even
  // when the editor's split-bitmap optimization is active. User
  // feedback on commit `74083723`: "we just split the current segment
  // into three layers and keep the other tiles surrounding it
  // unmodified" - showing only `bg/drag/fg` collapses the source-of-
  // truth structure and hides which sibling layers the drag target
  // sits among. Highlight the drag target inline; append the composed
  // bg/fg below as auxiliary views.
  const size_t layerCount = layers_.size();
  for (size_t i = 0; i <= layerCount; ++i) {
    const RendererBitmap* segmentBitmap =
        (i < staticSegments_.size() && HasPublicTileBitmap(staticSegments_[i]))
            ? &staticSegments_[i]
            : nullptr;
    const std::shared_ptr<const RendererTextureSnapshot> segmentTexture =
        i < staticSegmentTextures_.size() ? staticSegmentTextures_[i] : nullptr;
    if (segmentBitmap != nullptr || segmentTexture != nullptr) {
      char label[32];
      std::snprintf(label, sizeof(label), "segment %zu", i);
      char id[32];
      std::snprintf(id, sizeof(id), "seg:%zu", i);
      const uint64_t segGen =
          i < staticSegmentGeneration_.size() ? staticSegmentGeneration_[i] : 0u;
      const double segMs =
          i < staticSegmentLastRasterizeMs_.size() ? staticSegmentLastRasterizeMs_[i] : 0.0;
      const StaticSpanPlan* spanPlan = i < staticSpanPlans_.size() ? &staticSpanPlans_[i] : nullptr;
      pushPayloadTile(CompositeTileSnapshot::Kind::Segment, id, label, segmentBitmap,
                      segmentTexture, segGen, segMs, /*isDragTarget=*/false, spanPlan,
                      /*layerPlan=*/nullptr, 1.0);
    }
    if (i < layerCount) {
      const CompositorLayer& layer = layers_[i];
      const bool isDragTarget =
          layer.entity() == splitStaticLayersEntity_ || isActiveDragTarget(layer.entity());
      char label[64];
      if (isDragTarget) {
        std::snprintf(label, sizeof(label), "layer #%u (drag)",
                      static_cast<unsigned>(layer.entity()));
      } else {
        std::snprintf(label, sizeof(label), "layer #%u", static_cast<unsigned>(layer.entity()));
      }
      char id[48];
      std::snprintf(id, sizeof(id), "layer:%u", static_cast<unsigned>(layer.entity()));
      const RendererBitmap* layerBitmap = PublicLayerBitmap(layer);
      pushPayloadTile(CompositeTileSnapshot::Kind::Layer, id, label, layerBitmap,
                      layer.textureSnapshot(), layer.generation(), layer.lastRasterizeMs(),
                      isDragTarget, /*spanPlan=*/nullptr, &layer.immediatePlan(), layer.opacity());
    }
  }

  // Bg/fg tiles no longer exist (the compositor doesn't
  // pre-flatten - the editor blits segments and layers directly).
  // The Kind::Background / Kind::Foreground enum values are retained
  // for source compatibility but `snapshotCompositeTiles` no longer
  // emits them.
  return tiles;
}

CompositorController::StateSnapshot CompositorController::snapshotState() const {
  StateSnapshot out;
  out.activeHintsCount = static_cast<uint32_t>(activeHints_.size());
  out.layerCount = static_cast<uint32_t>(layers_.size());
  out.splitPathActive = hasSplitStaticLayers();
  out.firstFrameWarmupPending = firstFrameWarmupPending_;
  out.splitStaticLayersEntity = splitStaticLayersEntity_;
  out.canvasSize = staticSegmentsCanvas_;
  out.lastPromoteRefusalReason = lastPromoteRefusalReason_;
  out.lastPromoteRefusalEntity = lastPromoteRefusalEntity_;
  return out;
}

std::vector<CompositorController::SegmentInspectorRow>
CompositorController::snapshotSegmentInspectorRows() const {
  const size_t count = staticSegments_.size();
  std::vector<SegmentInspectorRow> rows;
  rows.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    SegmentInspectorRow row;
    row.slotIndex = i;
    const RendererBitmap& bitmap = staticSegments_[i];
    const std::shared_ptr<const RendererTextureSnapshot> texture =
        i < staticSegmentTextures_.size() ? staticSegmentTextures_[i] : nullptr;
    row.hasValidBitmap = !bitmap.empty() || texture != nullptr;
    if (!bitmap.empty()) {
      row.bitmapSize = bitmap.dimensions;
    } else if (texture != nullptr) {
      row.bitmapSize = texture->dimensions();
    }
    if (i < staticSegmentOffsets_.size()) {
      row.canvasOffset = staticSegmentOffsets_[i];
    }
    if (i < staticSegmentGeneration_.size()) {
      row.generation = staticSegmentGeneration_[i];
    }
    if (i < staticSegmentLastRasterizeMs_.size()) {
      row.lastRasterizeMs = staticSegmentLastRasterizeMs_[i];
    }
    if (i < staticSegmentDirty_.size()) {
      row.dirty = staticSegmentDirty_[i];
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

std::vector<CompositorController::LayerInspectorRow>
CompositorController::snapshotLayerInspectorRows(SnapshotThumbnails thumbnails) const {
  std::vector<LayerInspectorRow> rows;
  rows.reserve(layers_.size());
  const bool includeThumbnails = thumbnails == SnapshotThumbnails::Include;
  for (const CompositorLayer& layer : layers_) {
    LayerInspectorRow row;
    row.layerId = layer.id();
    row.entity = layer.entity();
    if (layer.hasValidBitmap()) {
      row.bitmapSize = layer.bitmap().dimensions;
      if (includeThumbnails) {
        BuildThumbnail(layer.bitmap(), &row.thumbnailDims, &row.thumbnailPixels, layer.opacity());
      }
    } else if (layer.textureSnapshot() != nullptr) {
      row.bitmapSize = layer.textureSnapshot()->dimensions();
    }
    row.generation = layer.generation();
    row.rasterizeCount = layer.rasterizeCount();
    row.lastRasterizeMs = layer.lastRasterizeMs();
    row.dirty = layer.isDirty();
    row.hasValidBitmap = layer.hasRenderablePayload();
    row.fallbackReasons = layer.fallbackReasons();
    row.fallbackReasonsText = FallbackReasonToString(layer.fallbackReasons());
    row.canvasOffset = layer.canvasOffset();
    rows.push_back(std::move(row));
  }
  return rows;
}

bool CompositorController::hasSplitStaticLayers() const {
  // The editor blits segments + layers
  // directly, no bg/fg flatten step exists anymore. "Split static
  // layers active" now means "there is at least one editor-promoted
  // drag target with a rasterized layer the editor can upload". Bucket
  // layers stay static during a drag and don't invalidate the split, so
  // we check `activeHints_` (explicit promotions) rather than
  // `layers_.size()`.
  //
  // Hysteresis wrinkle: pending-demote entries linger in `activeHints_` for
  // the hysteresis window. Counting them would mean a selection-
  // change drag (demote old → promote new) can otherwise disable the
  // `skipMainCompose` optimization for ~30 renderFrames and force
  // `composeLayers` to do 2N+1 bitmap blits every fast-path drag frame
  // at canvas scale - visible to the operator as "fast path counter
  // bumps but framerate stays low, worse at higher zoom". Count only
  // entries NOT pending demotion.
  // Split-static presentation is a SINGLE-drag-target optimization: the editor
  // blits exactly one promoted layer over the static remainder. It applies
  // only when there is exactly one live (non-pending-demote) promoted hint.
  // Count all live hints first - do NOT early-return on the first ActiveDrag
  // hint, or two simultaneously-promoted layers would both look like a split
  // when only a single drag target is allowed. Pinned by
  // `MultiplePromotedLayersDoNotBuildSplitStaticLayers` (>=2 promoted => false)
  // and `M9PendingDemoteKeepsHasSplitStaticLayersTrue` (sibling pending-demote
  // is skipped, leaving one live hint => true).
  uint32_t liveHints = 0;
  Entity liveCandidate = entt::null;
  for (const auto& [hintEntity, hint] : activeHints_) {
    if (pendingDemotions_.contains(hintEntity)) {
      continue;
    }
    ++liveHints;
    liveCandidate = hintEntity;
  }
  if (liveHints != 1) {
    return false;
  }
  const CompositorLayer* layer = findLayer(liveCandidate);
  return layer != nullptr && layer->hasRenderablePayload();
}

const RendererBitmap& CompositorController::layerBitmapOf(Entity entity) const {
  static const RendererBitmap kEmptyBitmap;
  const CompositorLayer* layer = findLayer(entity);
  return layer ? layer->bitmap() : kEmptyBitmap;
}

Vector2d CompositorController::layerCanvasOffsetOf(Entity entity) const {
  const CompositorLayer* layer = findLayer(entity);
  return layer ? layer->canvasOffset() : Vector2d::Zero();
}

std::unordered_map<Entity, Entity> BuildStructuralEntityRemap(const SVGDocument& oldDoc,
                                                              const SVGDocument& newDoc) {
  std::unordered_map<Entity, Entity> remap;

  // Recursive lockstep walk. `fail` short-circuits the walk on any
  // mismatch; callers check for an empty return map.
  struct Walker {
    std::unordered_map<Entity, Entity>& remap;
    bool fail = false;

    void step(SVGElement oldEl, SVGElement newEl) {
      if (fail) {
        return;
      }
      // Tag name must match byte-for-byte (namespace-qualified).
      if (oldEl.tagName() != newEl.tagName()) {
        fail = true;
        return;
      }
      // `id` attribute must match. Missing id on both is fine.
      if (oldEl.id() != newEl.id()) {
        fail = true;
        return;
      }
      // Record this mapping (even for elements without compositor state
      // - they may be ancestors of layer ranges).
      remap[oldEl.unsafeEntityHandle().entity()] = newEl.unsafeEntityHandle().entity();

      // Walk children in lockstep.
      auto oldChild = oldEl.firstChild();
      auto newChild = newEl.firstChild();
      while (oldChild.has_value() && newChild.has_value() && !fail) {
        step(*oldChild, *newChild);
        oldChild = oldChild->nextSibling();
        newChild = newChild->nextSibling();
      }
      if (oldChild.has_value() != newChild.has_value()) {
        // Different number of children at this level.
        fail = true;
      }
    }
  };

  Walker walker{remap};
  oldDoc.withReadAccess([&](DocumentReadAccess&) {
    newDoc.withReadAccess(
        [&](DocumentReadAccess&) { walker.step(oldDoc.svgElement(), newDoc.svgElement()); });
  });
  if (walker.fail) {
    remap.clear();
  }
  return remap;
}

bool CompositorController::remapAncillaryInteractionEntities(
    const std::unordered_map<Entity, Entity>& remap) {
  failedExclusiveInteractionRoot_ = entt::null;
  failedExclusiveCanvasSize_ = Vector2i::Zero();
  const auto remapRequired = [&](Entity* entity) {
    if (*entity == entt::null) {
      return true;
    }
    const auto it = remap.find(*entity);
    if (it == remap.end()) {
      return false;
    }
    *entity = it->second;
    return true;
  };
  if (!remapRequired(&exclusiveInteractionRoot_) || !remapRequired(&selectedBucketDescendant_)) {
    return false;
  }
  if (splitStaticLayersEntity_ != entt::null) {
    const auto it = remap.find(splitStaticLayersEntity_);
    splitStaticLayersEntity_ = it != remap.end() ? it->second : entt::null;
  }
  remapMaskedChildDrag(remap);
  return true;
}

void CompositorController::invalidateMovedMandatoryLayersAfterRemap() {
  for (auto& layer : layers_) {
    if (!activeHints_.contains(layer.entity()) && layer.hasRenderablePayload() &&
        !layer.canvasFromBitmap().isIdentity()) {
      // This layer was carried by a live gesture, even though its interaction hint may have
      // been refused and its mandatory hint remains. Source writeback is the crisp-settle
      // boundary: rerasterize just that moved owner under the new document and root clip.
      layer.markDirty();
    }
  }
}

bool CompositorController::remapAfterStructuralReplace(
    const std::unordered_map<Entity, Entity>& remap) {
  Registry& registry = document().registry();

  // Prepare the new document FIRST. `prepareDocumentForRendering` builds
  // all the component storages (`RenderingInstanceComponent`, computed
  // style caches, etc.) for the new entity space. Skipping this and
  // trying to `get_or_emplace<CompositorHintComponent>` on the bare
  // post-swap registry trips an entt assertion in `dense_map::fast_mod`
  // - the new registry's internal storage hasn't been warmed, so the
  // power-of-two capacity invariant isn't established yet. Preparing
  // the doc fixes that, plus sets `documentPrepared_=true` so the
  // post-remap `renderFrame` skips redundant prepare work.
  ParseWarningSink warningSink;
  RendererUtils::prepareDocumentForRendering(document(), /*verbose=*/false, warningSink,
                                             renderer_.get().preparationScheduler());
  documentPrepared_ = true;
  if (registry.ctx().contains<components::RenderTreeState>()) {
    registry.ctx().get<components::RenderTreeState>().needsFullRebuild = false;
  }

  // Step 1: rebuild `activeHints_` against the new entity space. The
  // underlying `ScopedCompositorHint`'s `registry_` pointer is still
  // valid (same storage address), but its `entity_` id is from the
  // old entity space; `remapToNewEntity` re-emplaces the hint on the
  // new entity without touching the stale old id.
  std::unordered_map<Entity, ScopedCompositorHint> newActiveHints;
  newActiveHints.reserve(activeHints_.size());
  for (auto& [oldEntity, hint] : activeHints_) {
    const auto it = remap.find(oldEntity);
    if (it == remap.end()) {
      return false;
    }
    hint.remapToNewEntity(registry, it->second);
    newActiveHints.emplace(it->second, std::move(hint));
  }
  activeHints_ = std::move(newActiveHints);

  // Remap the hysteresis queue alongside `activeHints_`. Entries
  // whose entity id doesn't survive the remap are dropped - the layer
  // they were guarding is already gone from the new entity space, so
  // there's nothing left to demote later.
  std::unordered_map<Entity, uint32_t> newPendingDemotions;
  newPendingDemotions.reserve(pendingDemotions_.size());
  for (const auto& [oldEntity, framesRemaining] : pendingDemotions_) {
    const auto it = remap.find(oldEntity);
    if (it != remap.end()) {
      newPendingDemotions.emplace(it->second, framesRemaining);
    }
  }
  pendingDemotions_ = std::move(newPendingDemotions);

  // Step 2: rebuild the auto-promotion detectors against the new
  // registry. `prepareDocumentForRendering` above populated RICs, so
  // `reconcile` has the data it needs to re-detect filter / bucket
  // layers and publish fresh hints keyed on the new entity ids.
  mandatoryDetector_.rebuildForReplacedDocument(registry);
  rebuildRenderTargetHints(registry);
  if (config_.complexityBucketing) {
    complexityBucketer_.rebuildForReplacedDocument(registry);
  }
  hintsScanned_ = true;

  // Step 3: remap layer entity ids. Cached `bitmap_`, `canvasFromBitmap_`,
  // `bitmapEntityFromWorldTransform_`, and `fallbackReasons_` survive
  // initially because they are keyed on the paint-order slot. After
  // reconcile refreshes assignments, the validation pass below dirties
  // interaction layers whose preserved bitmap is no longer pixel-exact
  // for the reparsed DOM.
  for (auto& layer : layers_) {
    const auto eIt = remap.find(layer.entity());
    const auto firstIt = remap.find(layer.firstEntity());
    const auto lastIt = remap.find(layer.lastEntity());
    if (eIt == remap.end() || firstIt == remap.end() || lastIt == remap.end()) {
      return false;
    }
    layer.remapEntities(eIt->second, firstIt->second, lastIt->second);
  }

  // Step 4: remap transient selection and split-cache references.
  if (!remapAncillaryInteractionEntities(remap)) {
    return false;
  }

  // Re-resolve and reconcile so `ComputedLayerAssignmentComponent`s
  // land on the new entities. `reconcileLayers` iterates the layer
  // assignment view and updates/adds layers; my `findLayer` lookup
  // (keyed on `layer.entity()` which we just remapped to new ids)
  // lets it find the existing layer entries and keep their cached
  // bitmaps.
  const ResolveOptions resolveOptions{
      .enableInteractionHints = config_.autoPromoteInteractions,
      .enableAnimationHints = config_.autoPromoteAnimations,
      .enableComplexityBucketHints = config_.complexityBucketing,
  };
  resolveLayerAssignments(registry, resolveOptions);
  reconcileLayers(registry);
  const bool droppedUnsafeHints = dropUnsafeInteractionHints(registry);
  if (droppedUnsafeHints) {
    resolveLayerAssignments(registry, resolveOptions);
    reconcileLayers(registry);
    markAllSegmentsDirty();
  }

  invalidateMovedMandatoryLayersAfterRemap();

  // The remap proves the tree shape survived, not that cached layer pixels
  // are still a pixel-exact final render. Drag writeback commonly changes
  // only a `transform` attribute: during the live drag, shifting a cached
  // bitmap is fine for interactivity, but after the DOM has been reparsed the
  // settled render must match a fresh vector raster. A non-integer
  // translation, a non-translation delta, or a changed tight raster rectangle
  // requires re-rasterizing just that layer. Limit this to interaction
  // layers: mandatory / bucket layers do not carry the editor's live drag
  // delta, and their cache validity is already governed by normal dirty
  // flags. Their resolved metadata can shift during prepare even when their
  // pixel cache is still reusable, so validating them here would throw away
  // unrelated filter caches on every source writeback.
  const RenderViewport viewport = hasLastViewport_ ? lastViewport_
                                                   : RenderViewport{
                                                         .size = Vector2d(document().canvasSize()),
                                                         .devicePixelRatio = 1.0,
                                                     };
  const Transform2d surfaceFromCanvas =
      hasLastSurfaceFromCanvas_ ? lastSurfaceFromCanvas_ : Transform2d();
  // A held affine preview may safely transform its complete cached filter image across the
  // artboard. Source writeback ends that preview: restore owning tiles before the settled
  // raster so the root clip is evaluated against the new SVG transform.
  dropOversizedInteractionHintsForViewport(registry, viewport, surfaceFromCanvas,
                                           /*firstViewport=*/true, /*surfaceChanged=*/false,
                                           /*viewportSizeChanged=*/false, {}, {},
                                           /*allowAffineDragPreview=*/false);
  for (auto& layer : layers_) {
    if (layer.isDirty() || !layer.hasRenderablePayload()) {
      continue;
    }
    if (!activeHints_.contains(layer.entity())) {
      continue;
    }

    bool cacheStillValid = false;
    if (layer.bitmapEntityFromWorldTransform().has_value() &&
        registry.all_of<components::RenderingInstanceComponent>(layer.entity())) {
      const auto& instance = registry.get<components::RenderingInstanceComponent>(layer.entity());
      const Transform2d canvasFromBitmap = layer.bitmapEntityFromWorldTransform()->inverse() *
                                           (instance.worldFromEntityTransform * surfaceFromCanvas);

      Vector2d roundedTranslation;
      if (IsIntegerTranslation(canvasFromBitmap, &roundedTranslation)) {
        const LayerRasterGeometry geometry =
            ComputeLayerRasterGeometry(renderer(), registry, layer.firstEntity(),
                                       layer.lastEntity(), viewport, surfaceFromCanvas,
                                       /*retainFullInteractionBounds=*/true);
        const Vector2i expectedBitmapDims = BitmapDimensionsForViewport(geometry.viewport);
        const Vector2d composedCanvasOffset = layer.canvasOffset() + roundedTranslation;
        cacheStillValid = LayerPayloadDimensions(layer) == expectedBitmapDims &&
                          (!geometry.tight || composedCanvasOffset == geometry.canvasOffset);

        if (cacheStillValid) {
          layer.setCanvasFromBitmap(Transform2d::Translate(roundedTranslation));
        }
      }
    }

    if (!cacheStillValid) {
      layer.markDirty();
    }
  }

  refreshLayerMetadata();

  return true;
}

void CompositorController::resetAllLayers(bool documentReplaced) {
  Registry& registry = document().registry();
  if (documentReplaced) {
    // Old Registry was destroyed-and-reconstructed in place; the hints'
    // cached `Registry*` points at a live object that knows nothing about
    // the old entity IDs. Defuse every hint before clearing so the dtors
    // don't dereference into entt sparse-set pages that don't exist in the
    // new registry. The old `CompositorHintComponent`s went down with the
    // old entity space, so there's nothing to clean up.
    for (auto& [entity, hint] : activeHints_) {
      hint.release();
    }
    for (auto& [entity, hint] : renderTargetHints_) {
      hint.release();
    }
    mandatoryDetector_.releaseAllHintsNoClean();
    complexityBucketer_.releaseAllHintsNoClean();
  } else {
    // Registry is still live - run the normal RAII cleanup so the resolver
    // can see the hints disappear and strip orphan `ComputedLayerAssignment
    // Component`s.
    mandatoryDetector_.clear();
    complexityBucketer_.clear();
  }
  renderTargetHints_.clear();
  activeHints_.clear();
  exclusiveInteractionRoot_ = entt::null;
  selectedBucketDescendant_ = entt::null;
  failedExclusiveInteractionRoot_ = entt::null;
  failedExclusiveCanvasSize_ = Vector2i::Zero();
  owningTilesDragTarget_ = entt::null;
  maskedChildDragRefused_ = entt::null;
  maskedChildDragPieces_.reset();
  // The hysteresis queue is tied to the old entity space; both
  // document-replaced and live-registry resets must drop it.
  pendingDemotions_.clear();
  resolveLayerAssignments(registry);
  reconcileLayers(registry);

  staticSegments_.clear();
  staticSegmentStyleWorkIncomplete_.clear();
  staticSegmentTextures_.clear();
  staticSegmentBoundaries_.clear();
  staticSegmentDirty_.clear();
  staticSegmentGeneration_.clear();
  staticSegmentLastRasterizeMs_.clear();
  staticSegmentOffsets_.clear();
  staticSpanPlans_.clear();
  staticSegmentsCanvas_ = Vector2i::Zero();
  hasStaticSegmentsSurfaceFromCanvas_ = false;
  staticSegmentsLayerCount_ = 0;
  splitStaticLayersEntity_ = entt::null;
  splitStaticLayersViewport_ = Vector2i::Zero();
  rootDirty_ = true;
  documentPrepared_ = false;
  hintsScanned_ = false;
  firstFrameWarmupPending_ = false;
  // Main renderer's cached frame is for the old document - invalidate
  // so the next `composeLayers` does a full first-frame compose.
  mainRendererHasCachedFrame_ = false;
  hasLastSurfaceFromCanvas_ = false;
}

void CompositorController::setTightBoundedSegmentsEnabled(bool enabled) {
  if (config_.tightBoundedSegments == enabled) {
    return;
  }
  config_.tightBoundedSegments = enabled;
  // Existing cached segments were rasterized under the previous policy
  // - a segment rasterized tight has a non-zero offset that the
  // full-canvas path would mis-apply on compose, and vice versa. Mark
  // every slot dirty so the next frame rebuilds under the new policy.
  markAllSegmentsDirty();
}

void CompositorController::warmFirstFrameCaches(const RenderViewport& viewport,
                                                const Transform2d& surfaceFromCanvas) {
  if (!offscreenSupportKnown_) {
    // Probe through the pool so a successful probe's instance is retained
    // for the tile rasterizations below instead of being torn down (the
    // teardown blocks on GPU-idle device polls on the browser backend).
    if (auto probe = acquireOffscreen()) {
      recycleOffscreen(std::move(probe));
      offscreenSupported_ = true;
    }
    offscreenSupportKnown_ = true;
  }
  if (offscreenSupported_) {
    const Vector2i currentCanvasSize = BitmapDimensionsForViewport(viewport);
    {
      uint32_t liveHints = 0;
      Entity liveDragCandidate = entt::null;
      for (const auto& [hintEntity, hint] : activeHints_) {
        if (pendingDemotions_.contains(hintEntity)) {
          continue;
        }
        ++liveHints;
        liveDragCandidate = hintEntity;
      }
      if (liveHints == 1 && findLayer(liveDragCandidate) != nullptr) {
        splitStaticLayersEntity_ = liveDragCandidate;
        splitStaticLayersViewport_ = currentCanvasSize;
      }
    }
    {
      ZoneScopedN("Compositor::eagerWarmupRasterizeLayers");
      for (auto& layer : layers_) {
        if (isCancelled()) {
          return;
        }
        if (!layer.hasRenderablePayload()) {
          rasterizeLayer(layer, viewport, surfaceFromCanvas);
          if (layer.isImmediate()) {
            lastRenderFrameStats_.immediateRasterizeMs += layer.lastRasterizeMs();
            ++lastRenderFrameStats_.immediateTileCount;
          } else {
            lastRenderFrameStats_.cachedRasterizeMs += layer.lastRasterizeMs();
            ++lastRenderFrameStats_.cachedTileCount;
          }
        }
      }
    }
    if (isCancelled()) {
      return;
    }
    // Seed segment state via the preserving resync path so
    // `staticSegmentBoundaries_` is consistent with the new layer
    // set. Nothing to preserve yet (segments are empty), so every
    // slot is marked dirty and rasterized.
    {
      ZoneScopedN("Compositor::resyncSegmentsToLayerSet (first)");
      resyncSegmentsToLayerSet(currentCanvasSize, surfaceFromCanvas);
    }
    if (isCancelled()) {
      return;
    }
    {
      ZoneScopedN("Compositor::rasterizeDirtyStaticSegments (first)");
      rasterizeDirtyStaticSegments(viewport, surfaceFromCanvas);
    }
  } else {
    offscreenSupportKnown_ = true;
  }
}

bool CompositorController::warmPendingFirstFrameCaches(CancellationToken& token) {
  if (!firstFrameWarmupPending_) {
    return true;
  }
  // Check cancellation BEFORE the first renderer_ dereference. The deferred
  // warmup can be dequeued concurrently with the owner tearing down the
  // renderer this controller is bound to (2026-08-11 linux CI SIGSEGV in this
  // frame, editor_control_session_tests: the lease-owned renderer died between
  // warmup dequeue and the offscreen-support probe); owners cancel the token
  // before teardown, so honoring it here closes the common window. The
  // structural fix - the compositor thread owning its renderer - is the
  // the single-canvas architecture ownership model.
  if (token.isCancelled()) {
    return false;
  }
  if (!hasLastViewport_ || !hasLastSurfaceFromCanvas_) {
    return false;
  }

  const components::StyleResourceBudget::OwnerScope styleScope(*styleWork_);
  lastRenderFrameStats_.firstFrameWarmupMs = 0.0;
  lastRenderFrameStats_.immediateRasterizeMs = 0.0;
  lastRenderFrameStats_.cachedRasterizeMs = 0.0;
  lastRenderFrameStats_.immediateTileCount = 0;
  lastRenderFrameStats_.cachedTileCount = 0;
  lastRenderFrameStats_.textureAllocationFailureCount = 0;
  lastRenderFrameStats_.composePayloadRefusalCount = 0;
  const auto warmupStart = std::chrono::steady_clock::now();
  cancelToken_.emplace(token);
  surfaceBudgetExhaustedThisFrame_ = false;
  tileAllocatedThisFrame_ = false;
  bytesBeforeFirstTile_.reset();
  mainFrameComposedThisFrame_ = false;
  flatFrameDrawnThisFrame_ = false;
  warmFirstFrameCaches(lastViewport_, lastSurfaceFromCanvas_);
  const bool completed = !token.isCancelled();
  cancelToken_.reset();
  lastRenderFrameStats_.firstFrameWarmupMs =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - warmupStart)
          .count();
  if (completed) {
    firstFrameWarmupPending_ = false;
  }
  return completed;
}

bool CompositorController::renderFrame(const RenderViewport& viewport, CancellationToken& token) {
  return renderFrame(viewport, token, Transform2d());
}

namespace {

std::uint8_t IdEditSelectorDependencies(const Registry& registry,
                                        const std::unordered_set<RcString>& changedIds) {
  std::uint8_t relations = 0;
  for (auto view = registry.view<const components::StylesheetComponent>(); auto entity : view) {
    const auto& sheet = view.get<const components::StylesheetComponent>(entity);
    if (!sheet.isCssType()) {
      continue;
    }
    const auto& summary = sheet.dependencySummary;
    if (summary.usesHas() || summary.usesAnyAttributeName()) {
      return components::SelectorDependency::kAll;
    }
    relations |= summary.attributeDependency("id");
    for (const RcString& id : changedIds) {
      relations |= summary.idDependency(id);
    }
  }
  return relations;
}

bool DocumentHasAnimationElements(const Registry& registry) {
  for (const auto& [entity, type] :
       registry.view<const components::ElementTypeComponent>().each()) {
    const ElementType elementType = type.type();
    if (elementType == ElementType::Animate || elementType == ElementType::AnimateMotion ||
        elementType == ElementType::AnimateTransform || elementType == ElementType::MPath ||
        elementType == ElementType::Set) {
      return true;
    }
  }
  return false;
}

void MarkChangedIdEntitiesForCompositor(Registry& registry,
                                        const std::unordered_set<Entity>& changedIdEntities,
                                        bool subjectStyleDependsOnId) {
  for (const Entity entity : changedIdEntities) {
    if (!registry.valid(entity)) {
      continue;
    }
    if (registry.all_of<components::RenderingInstanceComponent>(entity) ||
        subjectStyleDependsOnId) {
      registry.get_or_emplace<components::DirtyFlagsComponent>(entity).mark(
          components::DirtyFlagsComponent::Style | components::DirtyFlagsComponent::RenderInstance);
    }
  }
}

}  // namespace

void CompositorController::prepareIdEditsBeforeFrame(Registry& registry) {
  auto* state = registry.ctx().find<components::RenderTreeState>();
  if (state == nullptr || !state->hasChangedIds()) {
    return;
  }
  if (renderer().debugGeometryOverlay()) {
    // The debug geometry overlay renders one flat full-document frame and returns before
    // `consumeIdEdits`; clear pending id edits here so they do not leak into a later normal frame.
    state->changedIds.clear();
    state->changedIdEntities.clear();
    return;
  }
  if (!state->hasBeenBuilt) {
    return;
  }
  const std::uint8_t selectorDeps = IdEditSelectorDependencies(registry, state->changedIds);
  if ((selectorDeps & ~components::SelectorDependency::Subject) != 0 ||
      DocumentHasAnimationElements(registry)) {
    rootDirty_ = true;
    return;
  }
  components::InvalidateIdRetargetedReferences(registry, state->changedIds);
  const bool subjectStyleDependsOnId =
      (selectorDeps & components::SelectorDependency::Subject) != 0;
  MarkChangedIdEntitiesForCompositor(registry, state->changedIdEntities, subjectStyleDependsOnId);
}

bool CompositorController::renderFrame(const RenderViewport& viewport, CancellationToken& token,
                                       const Transform2d& surfaceFromCanvas) {
  // Stash the token where the rasterize loops can poll it via
  // `isCancelled()`. The reference is active only for this render attempt.
  cancelToken_.emplace(token);
  prepareIdEditsBeforeFrame(document().registry());
  renderFrameImpl(viewport, surfaceFromCanvas);
  if (!token.isCancelled()) {
    recoverFailedExclusivePromotion();
  }
  // Report the final observed cancellation state, including cancellation during recovery or
  // after the diagnostic's last checkpoint. No cancelled result may claim a comparison.
  const bool cancelled = token.isCancelled();
  if (cancelled) {
    lastRenderFrameStats_.pixelIdentityVerification = PixelIdentityVerificationStatus::NotAttempted;
  }
  cancelToken_.reset();
  return !cancelled;
}

void CompositorController::renderFrame(const RenderViewport& viewport) {
  prepareIdEditsBeforeFrame(document().registry());
  renderFrameImpl(viewport, Transform2d());
  recoverFailedExclusivePromotion();
}

void CompositorController::renderFrame(const RenderViewport& viewport,
                                       const Transform2d& surfaceFromCanvas) {
  prepareIdEditsBeforeFrame(document().registry());
  renderFrameImpl(viewport, surfaceFromCanvas);
  recoverFailedExclusivePromotion();
}

bool CompositorController::rasterizeDirtyLayer(
    CompositorLayer& layer, const RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
    const std::vector<DirtyEntityInvalidation>& dirtyInvalidations) {
  if (tryPatchDirtyLayer(layer, viewport, surfaceFromCanvas, dirtyInvalidations)) {
    // A yield after installation can cancel the frame, but this tile is already complete.
    return true;
  }
  if (isCancelled() || lastRenderFrameStats_.textureAllocationFailureCount != 0) {
    return false;
  }
  const auto generation = layer.generation();
  rasterizeLayer(layer, viewport, surfaceFromCanvas);
  return layer.generation() != generation || !isCancelled();
}

bool CompositorController::tryPatchDirtyLayer(
    CompositorLayer& layer, const RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
    const std::vector<DirtyEntityInvalidation>& dirtyInvalidations) {
  if (dirtyInvalidations.size() != 1u) {
    return false;
  }
  const DirtyEntityInvalidation& invalidation = dirtyInvalidations.front();
  if (!invalidation.damageBoundsCanvas.has_value() ||
      std::ranges::find(invalidation.containingLayerEntitiesBeforePrepare, layer.entity()) ==
          invalidation.containingLayerEntitiesBeforePrepare.end()) {
    return false;
  }
  return rasterizeLayerDamage(layer, viewport, surfaceFromCanvas, *invalidation.damageBoundsCanvas);
}

void CompositorController::renderWithoutPromotedLayers(const RenderViewport& viewport,
                                                       const Transform2d& surfaceFromCanvas,
                                                       const ResolveOptions& resolveOptions,
                                                       bool needsLayerPlanning) {
  ZoneScopedN("Compositor::firstFrameEmptyLayersPath");
  Registry& registry = document().registry();
  const auto elapsedMsSince = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };
  RendererDriver driver(renderer(), false, nullptr, styleWork_);
  {
    ZoneScopedN("Compositor::driver.draw (first-frame)");
    const auto firstFrameDrawStart = std::chrono::steady_clock::now();
    const bool completed = driver.drawInterruptibly(document(), viewport, surfaceFromCanvas,
                                                    [this]() { return isCancelled(); });
    lastRenderFrameStats_.firstFrameDrawMs = elapsedMsSince(firstFrameDrawStart);
    if (!completed) {
      mainRendererHasCachedFrame_ = false;
      return;
    }
  }
  mainRendererHasCachedFrame_ = true;
  noteFlatFrameDrawn();
  // The guarded draw runs preparation for the first frame. Defensively clear
  // the rebuild flag so the eager-warmed compositor caches survive the next
  // `renderFrame`.
  if (registry.ctx().contains<components::RenderTreeState>()) {
    registry.ctx().get<components::RenderTreeState>().needsFullRebuild = false;
  }
  staticSegments_.clear();
  staticSegmentStyleWorkIncomplete_.clear();
  staticSegmentTextures_.clear();
  staticSegmentOffsets_.clear();
  staticSegmentLastRasterizeMs_.clear();
  staticSpanPlans_.clear();
  staticSegmentsCanvas_ = Vector2i::Zero();
  hasStaticSegmentsSurfaceFromCanvas_ = false;
  staticSegmentsLayerCount_ = 0;
  splitStaticLayersEntity_ = entt::null;
  splitStaticLayersViewport_ = Vector2i::Zero();
  rootDirty_ = false;
  documentPrepared_ = true;

  // Populated RICs now exist. If the detectors haven't scanned yet, run
  // them once against the populated view and rebuild `layers_`. A newly
  // discovered mandatory filter/mask/isolated-layer promotes the affected
  // subtree immediately.
  const auto firstFramePlanningStart = std::chrono::steady_clock::now();
  if (needsLayerPlanning) {
    ZoneScopedN("Compositor::firstFrameDetectorsAndWarmup");
    {
      ZoneScopedN("Compositor::mandatoryDetector.reconcile (first)");
      mandatoryDetector_.reconcile(registry);
      reconcileRenderTargetHints(registry);
    }
    if (config_.complexityBucketing) {
      ZoneScopedN("Compositor::complexityBucketer.reconcile (first)");
      complexityBucketer_.reconcile(registry);
    }
    hintsScanned_ = true;
    {
      ZoneScopedN("Compositor::resolver.resolve (first)");
      resolveLayerAssignments(registry, resolveOptions);
    }
    {
      ZoneScopedN("Compositor::reconcileLayers (first)");
      reconcileLayers(registry);
    }
    refreshLayerMetadata();
    lastRenderFrameStats_.firstFramePlanningMs = elapsedMsSince(firstFramePlanningStart);
  }

  // The flat output above is already the correct frame. Owners that allow flat first-frame
  // presentation may defer the initial cache fill. Tile-only owners warm eagerly on every
  // transition to an empty layer set, including a later selection demotion, so the root static
  // segment remains publishable instead of disappearing until another promotion.
  if (config_.deferFirstFrameWarmup && needsLayerPlanning) {
    firstFrameWarmupPending_ = true;
  } else if (!config_.deferFirstFrameWarmup) {
    const auto firstFrameWarmupStart = std::chrono::steady_clock::now();
    warmFirstFrameCaches(viewport, surfaceFromCanvas);
    lastRenderFrameStats_.firstFrameWarmupMs = elapsedMsSince(firstFrameWarmupStart);
  }
}

namespace {

bool QualifiesForRenderTargetHint(Registry& registry, Entity entity,
                                  std::vector<std::pair<int, int>>& drawnContent,
                                  bool& drawnContentComputed) {
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
  if (instance == nullptr) {
    return false;
  }
  if (!drawnContentComputed) {
    drawnContent = DrawnContentDrawOrders(registry);
    drawnContentComputed = true;
  }
  // Mask, marker and pattern content reaches the frame only through the element that draws it,
  // and a child inside a compositing ancestor cannot be split out without changing output.
  return !InDrawOrderRanges(drawnContent, instance->drawOrder) &&
         !HasCompositingBreakingAncestor(registry, entity);
}

bool IsExclusiveLayerForEntity(const std::vector<CompositorLayer>& layers,
                               const CompositorLayer& matchedLayer, Entity entity,
                               const std::function<bool(const CompositorLayer&, Entity)>& contains) {
  for (const auto& other : layers) {
    if (&other != &matchedLayer && contains(other, entity)) {
      return false;
    }
  }
  return true;
}

bool IsPureContentFrameEntity(
    Registry& registry, Entity entity,
    const std::unordered_map<Entity, ScopedCompositorHint>& renderTargetHints) {
  const auto* dirty = registry.try_get<components::DirtyFlagsComponent>(entity);
  if (dirty == nullptr) {
    return true;
  }
  if (dirty->flags != components::DirtyFlagsComponent::ContentFrame || !registry.valid(entity) ||
      !registry.all_of<components::RenderingInstanceComponent>(entity)) {
    return false;
  }
  // A cleared render target must take the slow path so its animation hint is dropped.
  return !renderTargetHints.contains(entity) ||
         registry.all_of<components::RenderTargetComponent>(entity);
}

void RecordFastPathOutcome(CompositorController::FastPathCounters& counters,
                           bool fastPathTakenThisFrame, bool hasDirtyOrRebuild,
                           bool maskedChildFailed) {
  if (fastPathTakenThisFrame) {
    ++counters.fastPathFrames;
  } else if (hasDirtyOrRebuild || maskedChildFailed) {
    ++counters.slowPathFramesWithDirty;
  }
}

}  // namespace

void CompositorController::rebuildRenderTargetHints(Registry& registry) {
  for (auto& [entity, hint] : renderTargetHints_) {
    hint.release();
  }
  renderTargetHints_.clear();
  reconcileRenderTargetHints(registry);
}

void CompositorController::reconcileRenderTargetHints(Registry& registry) {
  std::vector<std::pair<int, int>> drawnContent;
  bool drawnContentComputed = false;
  std::unordered_set<Entity> qualifying;
  for (Entity entity : registry.view<components::RenderTargetComponent>()) {
    if (QualifiesForRenderTargetHint(registry, entity, drawnContent, drawnContentComputed)) {
      qualifying.insert(entity);
    }
  }

  std::vector<Entity> stale;
  stale.reserve(renderTargetHints_.size());
  for (const auto& [entity, hint] : renderTargetHints_) {
    if (!registry.valid(entity) || !qualifying.contains(entity)) {
      stale.push_back(entity);
    }
  }
  for (Entity entity : stale) {
    renderTargetHints_.erase(entity);
  }
  for (Entity entity : qualifying) {
    if (!renderTargetHints_.contains(entity)) {
      renderTargetHints_.emplace(entity, ScopedCompositorHint::Animation(registry, entity));
    }
  }
}

bool CompositorController::tryContentFrameFastPath(Registry& registry,
                                                   const std::vector<Entity>& dirtyEntitySnapshot) {
  std::vector<CompositorLayer*> matchedLayers;
  matchedLayers.reserve(dirtyEntitySnapshot.size());
  const auto contains = [this](const CompositorLayer& layer, Entity entity) {
    return layerContainsEntity(layer, entity);
  };
  for (Entity entity : dirtyEntitySnapshot) {
    if (registry.try_get<components::DirtyFlagsComponent>(entity) == nullptr) {
      continue;
    }
    if (!IsPureContentFrameEntity(registry, entity, renderTargetHints_)) {
      return false;
    }
    CompositorLayer* matchedLayer = findLayer(entity);
    if (matchedLayer == nullptr || matchedLayer->firstEntity() == entt::null ||
        matchedLayer->lastEntity() == entt::null ||
        !IsExclusiveLayerForEntity(layers_, *matchedLayer, entity, contains)) {
      return false;
    }
    matchedLayers.push_back(matchedLayer);
  }
  if (matchedLayers.empty()) {
    return false;
  }
  for (CompositorLayer* layer : matchedLayers) {
    layer->markDirty();
  }
  registry.clear<components::DirtyFlagsComponent>();
  return true;
}

void CompositorController::renderAfterLastLayerRemoved(const RenderViewport& viewport,
                                                       const Transform2d& surfaceFromCanvas) {
  ZoneScopedN("Compositor::emptyLayerSetAfterPrepare");
  RendererDriver driver(renderer(), false, nullptr, styleWork_);
  if (!driver.drawInterruptibly(document(), viewport, surfaceFromCanvas,
                                [this]() { return isCancelled(); })) {
    mainRendererHasCachedFrame_ = false;
    return;
  }
  noteFlatFrameDrawn();
  staticSegments_.clear();
  staticSegmentStyleWorkIncomplete_.clear();
  staticSegmentTextures_.clear();
  staticSegmentBoundaries_.clear();
  staticSegmentDirty_.clear();
  staticSegmentOffsets_.clear();
  staticSegmentLastRasterizeMs_.clear();
  staticSpanPlans_.clear();
  staticSegmentsCanvas_ = Vector2i::Zero();
  hasStaticSegmentsSurfaceFromCanvas_ = false;
  staticSegmentsLayerCount_ = 0;
  splitStaticLayersEntity_ = entt::null;
  splitStaticLayersViewport_ = Vector2i::Zero();
  rootDirty_ = false;
  mainRendererHasCachedFrame_ = true;
  if (!config_.deferFirstFrameWarmup) {
    const auto emptyLayerWarmupStart = std::chrono::steady_clock::now();
    warmFirstFrameCaches(viewport, surfaceFromCanvas);
    lastRenderFrameStats_.firstFrameWarmupMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                  emptyLayerWarmupStart)
            .count();
  }
}

void CompositorController::renderFrameImpl(const RenderViewport& viewport,
                                           const Transform2d& surfaceFromCanvas) {
  ZoneScopedN("Compositor::renderFrame");
  const components::StyleResourceBudget::OwnerScope styleScope(*styleWork_);
  const ScopedFrameResourceBudget frameResourceBudget(renderer());
  // Any foreground render supersedes the deferred cold-frame warmup. The normal frame path below
  // will populate whatever retained payloads are still missing, with the current viewport and DOM.
  firstFrameWarmupPending_ = false;
  {
    // Per-frame counters reset; the offscreen pool totals are controller-
    // lifetime monotonic (see RenderFrameStats).
    RenderFrameStats fresh;
    fresh.offscreenCreateTotal = lastRenderFrameStats_.offscreenCreateTotal;
    fresh.offscreenRecycleTotal = lastRenderFrameStats_.offscreenRecycleTotal;
    fresh.textureAllocationFailureTotal = lastRenderFrameStats_.textureAllocationFailureTotal;
    fresh.composePayloadRefusalTotal = lastRenderFrameStats_.composePayloadRefusalTotal;
    lastRenderFrameStats_ = fresh;
  }
  surfaceBudgetExhaustedThisFrame_ = false;
  tileAllocatedThisFrame_ = false;
  bytesBeforeFirstTile_.reset();
  mainFrameComposedThisFrame_ = false;
  flatFrameDrawnThisFrame_ = false;
  composedStyleWorkIncomplete_ = false;
  // Interaction promotes arrive between frames; more than one active-drag entity means a
  // multi-selection drag.
  const bool singleActiveDragThisFrame = activeDragPromotesSinceFrame_.size() <= 1;
  owningTilesDragHeldThisFrame_ = activeDragPromotesContinueOwningTilesDrag();
  activeDragPromotesSinceFrame_.clear();
  const auto elapsedMsSince = [](std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
  };

  // Geometry debug output is a frame-global visualization of the actual
  // post-vertex Slug triangles. Retained/tight-bounded tiles cannot preserve
  // that contract: tile edges can crop the dilation and later tile composition
  // can cover an earlier tile's wireframe. While the mode is active, discard
  // retained state and render one flat full-document frame into the root
  // target. No warmup or promotion is allowed to repopulate segmented output.
  if (renderer().debugGeometryOverlay()) {
    if (!activeHints_.empty() || !layers_.empty() || !staticSegments_.empty() ||
        firstFrameWarmupPending_) {
      resetAllLayers();
    }
    firstFrameWarmupPending_ = false;
    lastViewport_ = viewport;
    hasLastViewport_ = true;
    lastSurfaceFromCanvas_ = surfaceFromCanvas;
    hasLastSurfaceFromCanvas_ = true;

    RendererDriver driver(renderer(), false, nullptr, styleWork_);
    const auto drawStart = std::chrono::steady_clock::now();
    const bool drawCompleted = driver.drawInterruptibly(document(), viewport, surfaceFromCanvas,
                                                        [this]() { return isCancelled(); });
    lastRenderFrameStats_.firstFrameDrawMs = elapsedMsSince(drawStart);
    if (!drawCompleted) {
      mainRendererHasCachedFrame_ = false;
      return;
    }
    mainRendererHasCachedFrame_ = true;
    return;
  }

  const bool surfaceChanged =
      hasLastSurfaceFromCanvas_ && !SameTransformNear(lastSurfaceFromCanvas_, surfaceFromCanvas);
  const bool viewportSizeChanged = hasLastViewport_ && BitmapDimensionsForViewport(lastViewport_) !=
                                                           BitmapDimensionsForViewport(viewport);
  const bool firstViewport = !hasLastViewport_;
  if (surfaceChanged || viewportSizeChanged) {
    for (auto& layer : layers_) {
      layer.markDirty();
    }
    markAllSegmentsDirty();
    splitStaticLayersEntity_ = entt::null;
    splitStaticLayersViewport_ = Vector2i::Zero();
  }
  lastViewport_ = viewport;
  hasLastViewport_ = true;
  lastSurfaceFromCanvas_ = surfaceFromCanvas;
  hasLastSurfaceFromCanvas_ = true;
  Registry& registry = document().registry();

  // Age the hysteresis queue and flush
  // expirations before the dirty-flag snapshot. An entity that
  // expires this frame becomes a real demote whose
  // `resyncSegmentsToLayerSet` runs as part of the normal render
  // flow below; an entity that survives the frame stays in
  // `activeHints_` / `layers_` so its cached bitmap is reused.
  processPendingDemotions(registry);

  // `mandatoryDetector_.reconcile()` is O(N) over all `RenderingInstanceComponent`
  // entities. For steady-state drag (translation-only, no style mutations) it
  // produces the same hints frame after frame, so skip the walk unless the
  // document actually changed. First frame always runs (documentPrepared_ is
  // false); subsequent frames only run when something is dirty or a full
  // rebuild is pending. This keeps the per-frame drag cost O(hints), not O(N).
  // Snapshot dirty entities before the detectors / prepare step run:
  // `prepareDocumentForRendering` clears `DirtyFlagsComponent` as a side
  // effect, so reading the view later (in `consumeDirtyFlags`) would find
  // an empty set. With the snapshot we can still do precise per-layer
  // invalidation after the prepare.
  std::vector<Entity> dirtyEntitySnapshot;
  std::vector<Entity> transformDirtyEntities;
  components::InvalidateReferenceDependents(registry);
  {
    auto dirtyView = registry.view<components::DirtyFlagsComponent>();
    for (const Entity entity : dirtyView) {
      const auto& dirty = dirtyView.get<components::DirtyFlagsComponent>(entity);
      if (dirty.flags != components::DirtyFlagsComponent::Flags::None) {
        dirtyEntitySnapshot.push_back(entity);
        if ((dirty.flags & (components::DirtyFlagsComponent::Transform |
                            components::DirtyFlagsComponent::WorldTransform)) != 0) {
          transformDirtyEntities.push_back(entity);
        }
      }
    }
  }
  UnrenderedChangeSummary unrendered =
      CollectUnrenderedChanges(registry, dirtyEntitySnapshot, transformDirtyEntities);
  const bool needsFullRebuild = NeedsFullRebuildForFrame(registry, unrendered);
  pruneAlreadyComposedSettledTransforms(
      registry, viewport, surfaceFromCanvas, needsFullRebuild, dirtyEntitySnapshot,
      transformDirtyEntities, unrendered.hadUnrenderedChanges, unrendered.nonPositionDirty);
  // Consumed unconditionally, before this frame can return early, so an `id` edit is never left
  // pending.
  const bool idsChanged = consumeIdEdits(registry);
  // Read before the prepare below clears the dirty flags.
  const bool interactionBoundsMayChange =
      unrendered.nonPositionDirty ||
      interactionBoundsMayHaveChanged(registry, dirtyEntitySnapshot, idsChanged, needsFullRebuild);
  // `documentDirty` gets flipped to false further down if the fast-path
  // handles the dirty set surgically, so that the subsequent prepare /
  // detector / rasterize steps take the "nothing changed" branch.
  bool documentDirty =
      !IsFrameCleanBeforePrepare(dirtyEntitySnapshot, needsFullRebuild, unrendered);

  // Fast path: the drag-release `SetTransformCommand` mutation flips the
  // dragged entity's `DirtyFlagsComponent` with only position-related bits
  // (Layout / Transform / WorldTransform - no Style / Paint / Filter /
  // geometry). The default `prepareDocumentForRendering` handles this by
  // tearing down every `ComputedShadowTreeComponent`, every RIC, and every
  // `ComputedClipPathsComponent`, then recomputing styles / paint servers
  // / filters across the whole tree - O(N) for the splash that's ~200ms of
  // blocked UI, which is what the user saw as a "2s hang on mouse release"
  // (compounded by any queued prewarm / settle renders).
  //
  // When the only dirty entities are single-entity promoted layer roots
  // and their dirty flags are pure-position, we can skip the full tree
  // rebuild entirely: just refresh their `worldFromEntityTransform` from
  // the freshly-computed `ComputedAbsoluteTransformComponent` (invalidated
  // in place by `LayoutSystem::setTransform`) and mark the layer dirty.
  // Everything else - filter layer bitmaps, bg/fg split, style cascade -
  // stays untouched across the mutation.
  if (!documentDirty) {
    ++fastPathCounters_.noDirtyFrames;
  }
  bool fastPathTakenThisFrame = false;
  MaskedChildOutcome maskedChildOutcome = MaskedChildOutcome::None;
  // A lone translated shape inside one retained owner that cannot be split into pieces (for example
  // a crystal face inside a clipped group under the owner's mask) patches the owner instead.
  std::optional<DirtyEntityInvalidation> patchedChild;
  if (CanAttemptPrePrepareFastPath(documentPrepared_, needsFullRebuild, unrendered,
                                   dirtyEntitySnapshot, hintsScanned_) &&
      tryContentFrameFastPath(registry, dirtyEntitySnapshot)) {
    documentDirty = false;
    fastPathTakenThisFrame = true;
    dirtyEntitySnapshot.clear();
  } else if (CanAttemptPrePrepareFastPath(documentPrepared_, needsFullRebuild, unrendered,
                                          dirtyEntitySnapshot, hintsScanned_)) {
    constexpr uint16_t kTransformOnlyMask = components::DirtyFlagsComponent::Layout |
                                            components::DirtyFlagsComponent::Transform |
                                            components::DirtyFlagsComponent::WorldTransform |
                                            components::DirtyFlagsComponent::RenderInstance;

    // Pre-compute per-entity resolution so we can validate ALL dirty
    // entities before mutating any RIC or layer state. If any check fails
    // the whole block bails out cleanly and the slow path
    // (`prepareDocumentForRendering`) takes over.
    std::vector<FastPathResolution> resolutions;
    resolutions.reserve(dirtyEntitySnapshot.size());

    std::optional<MaskedChildResolution> maskedChild;

    bool eligible = true;
    const auto hasResolutionForEntity = [&resolutions](Entity entity) {
      return std::any_of(
          resolutions.begin(), resolutions.end(),
          [entity](const FastPathResolution& resolution) { return resolution.entity == entity; });
    };
    const auto appendLayerResolution = [&](Entity entity, CompositorLayer* matchedLayer) {
      if (!registry.all_of<components::RenderingInstanceComponent>(entity) ||
          matchedLayer == nullptr || !matchedLayer->hasRenderablePayload() ||
          !matchedLayer->bitmapEntityFromWorldTransform().has_value()) {
        return false;
      }

      const Transform2d newWorldFromEntity = CurrentWorldFromEntity(registry, entity);
      // `bitmapEntityFromEntity`: takes a point in the entity's CURRENT
      // frame and returns it in the bitmap's stamp-time entity frame.
      // The compositor uses this as `canvasFromBitmap` on the layer's
      // bitmap-reuse fast path: rendering the cached bitmap (which was
      // rasterized in stamp-frame coords) through this transform places
      // its pixels at the entity's current world position.
      //
      // Under donner's post-multiply convention (`A * B` applied to v
      // means "first B, then A"), `bitmapEntityFromWorld_at_stamp *
      // newWorldFromEntity_now` walks v from current entity → world →
      // stamp entity. The reverse order (`newWFE * oldEFW`) reads as a
      // direct entity-local mapping and collapses to the right answer
      // ONLY when the stamped transform's linear part is identity. For a
      // previously-resized element the reverse misreports the canvas
      // delta as `oldScale.inverse() * delta_doc`, so the cached bitmap
      // moves at `delta_doc / scale` pixels per drag step while the
      // overlay (driven by worldBounds) moves at `delta_doc`. See
      // `LayerComposeOffsetReflectsDocumentDeltaForResizedElement` for
      // the regression pin.
      const Transform2d bitmapEntityFromEntity =
          matchedLayer->bitmapEntityFromWorldTransform()->inverse() *
          (newWorldFromEntity * surfaceFromCanvas);
      const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
      if (!canReuseTranslatedLayerForFastPath(registry, entity, *matchedLayer, instance, viewport,
                                              surfaceFromCanvas, bitmapEntityFromEntity)) {
        return false;
      }

      const bool isSubtree =
          matchedLayer->firstEntity() != entity || matchedLayer->lastEntity() != entity;
      // Both single-entity AND subtree layers (e.g. a filter group like
      // `#Lighting_glow_dark`) carry a non-translation drag delta in
      // `canvasFromBitmap` and reuse their cached bitmap - the cached pixels
      // (the whole filtered result, for a filter group) are transformed as a
      // live quad in lockstep with the overlay. Re-rendering a filter every
      // rotate/scale frame is exactly the per-frame cost that made filtered
      // elements glitchy (#6/#7). The apply phase propagates the world-space
      // delta (translation OR affine) to descendant RICs so a later forced
      // re-rasterize draws the subtree at its current positions, and any
      // independently-promoted descendant layer in the subtree gets its own
      // affine compose offset via the descendant loop below. The bitmap is a
      // soft preview during the gesture and re-rasterizes crisp once the drag
      // settles. Pinned by
      // `FilterGroupRotationDragReusesCachedBitmapForLockstep` and
      // `GroupScaleDragSettleRerasterUsesCurrentChildTransforms`.

      resolutions.push_back(FastPathResolution{
          .entity = entity,
          .layer = matchedLayer,
          .newWorldFromEntity = newWorldFromEntity,
          .bitmapEntityFromEntity = bitmapEntityFromEntity,
          .isSubtree = isSubtree,
      });
      return true;
    };
    for (Entity e : dirtyEntitySnapshot) {
      const auto* dirty = registry.try_get<components::DirtyFlagsComponent>(e);
      if (dirty == nullptr) {
        continue;
      }
      if ((dirty->flags & ~kTransformOnlyMask) != 0) {
        eligible = false;
        break;
      }
      if (!registry.all_of<components::RenderingInstanceComponent>(e)) {
        eligible = false;
        break;
      }
      if (hasResolutionForEntity(e)) {
        continue;
      }

      // A promoted layer root owns the stamp transform used by the
      // translation-only fast path. Subtree layers are eligible; descendants
      // receive the per-frame translation after the root is updated.
      CompositorLayer* matchedLayer = nullptr;
      for (auto& layer : layers_) {
        if (layer.entity() == e) {
          matchedLayer = &layer;
          break;
        }
      }
      if (matchedLayer == nullptr) {
        // A descendant dirtied *by its selected promoted root* is carried by that root's
        // bitmap transform. A child edited independently inside a mandatory mask/filter layer
        // is different: moving the whole owner bitmap would move its siblings, so the owner
        // must be re-rasterized. Clearing that child's dirty flag here used to freeze masked
        // crystal faces throughout a held drag until a later full render on mouse-up.
        //
        // The moved child of a held owning-tiles drag resolves through its masked owner's cached
        // pieces when the owner can be split around it. Moving the child dirties only the child,
        // so a dirty descendant is an edit of its own and keeps the full render.
        if (claimDirtyDescendant(e, dirtyEntitySnapshot, maskedChild, patchedChild,
                                 singleActiveDragThisFrame, viewport, surfaceFromCanvas,
                                 kTransformOnlyMask)) {
          continue;
        }
        eligible = false;
        break;
      }
      if (!appendLayerResolution(e, matchedLayer)) {
        eligible = false;
        break;
      }

      if (matchedLayer->firstEntity() != e || matchedLayer->lastEntity() != e) {
        for (auto& other : layers_) {
          if (&other == matchedLayer || hasResolutionForEntity(other.entity())) {
            continue;
          }
          if (!IsDomDescendantOf(registry, other.entity(), e)) {
            continue;
          }
          // Mandatory descendants (opacity/filter/mask) may remain promoted
          // inside an editor-promoted drag subtree. A pure translation applies
          // to every cached layer in the subtree, so update each descendant
          // compose transform in the same fast-path batch instead of falling
          // back to an every-frame subtree re-rasterize.
          if (!appendLayerResolution(other.entity(), &other)) {
            eligible = false;
            break;
          }
        }
      }
      if (!eligible) {
        break;
      }
    }
    if (maskedChildOwnerHasMovingLayer(maskedChild, resolutions)) {
      eligible = false;
    }

    if (eligible) {
      std::stable_sort(resolutions.begin(), resolutions.end(),
                       [&registry](const FastPathResolution& a, const FastPathResolution& b) {
                         if (IsDomDescendantOf(registry, b.entity, a.entity)) {
                           return true;
                         }
                         if (IsDomDescendantOf(registry, a.entity, b.entity)) {
                           return false;
                         }
                         return false;
                       });
      std::vector<Entity> unhandledDirtyEntities;
      unhandledDirtyEntities.reserve(resolutions.size());
      for (const auto& res : resolutions) {
        auto& instance = registry.get<components::RenderingInstanceComponent>(res.entity);
        // Descendant RICs need only this frame's world-space delta. The
        // stamp-relative bitmap delta is cumulative and belongs only on the
        // cached bitmap's `canvasFromBitmap`.
        const Transform2d worldFromPreviousWorld =
            res.newWorldFromEntity * instance.worldFromEntityTransform.inverse();
        instance.worldFromEntityTransform = res.newWorldFromEntity;

        // Bitmap-reuse fast path: reuse the cached bitmap by updating
        // `canvasFromBitmap_` instead of re-rasterizing. Every mouse-move flips
        // the entity's transform attribute, but the compositor just writes a
        // single compose matrix rather than going back to the renderer, so the
        // presentation transforms the cached pixels as a live quad that tracks
        // the drag in lockstep with the overlay - no async-worker round trip.
        //
        // This applies to BOTH a pure-translation delta (the bitmap slides,
        // pixel-exact) AND an affine delta (rotate/scale - the bitmap is
        // transformed as a quad, a soft resample during the gesture that
        // re-rasterizes crisp once the drag settles / the entity leaves
        // ActiveDrag). Re-rasterizing the affine delta every frame instead
        // baked the rotation with `canvasFromBitmap ~= identity`, dropping the
        // shape off the live-tracking path so it lagged the overlay (#6/#7).
        res.layer->setCanvasFromBitmap(res.bitmapEntityFromEntity);
        if (res.isSubtree) {
          // Keep descendant RICs current for ANY delta shape. The dirty
          // flags are cleared below, so nothing re-syncs them before the
          // settle re-raster draws the layer's entity range from the RICs -
          // a translation-only propagation left scale/rotate gestures baking
          // the pre-gesture child positions into the settled bitmap (the
          // "first resize of a group pops back" editor bug).
          propagateFastPathDeltaToSubtree(registry, res.entity, worldFromPreviousWorld);
        }
      }
      maskedChildOutcome = applyMaskedChildDrag(registry, maskedChild, viewport, surfaceFromCanvas);
      restampPatchedChild(registry, patchedChild);
      // Clear the dirty flags ourselves since we skipped prepare. Tell
      // the rest of renderFrame that the dirty state is fully resolved
      // - no need to re-run detectors, re-prepare, or re-resolve.
      registry.clear<components::DirtyFlagsComponent>();
      documentDirty = false;
      fastPathTakenThisFrame =
          unhandledDirtyEntities.empty() && maskedChildOutcome != MaskedChildOutcome::Failed;
      dirtyEntitySnapshot = std::move(unhandledDirtyEntities);
    }
  }
  finishMaskedChildDragFrame(maskedChildOutcome);
  RecordFastPathOutcome(fastPathCounters_, fastPathTakenThisFrame,
                        !dirtyEntitySnapshot.empty() || needsFullRebuild,
                        maskedChildOutcome == MaskedChildOutcome::Failed);
  const std::vector<DirtyEntityInvalidation> dirtyInvalidationSnapshot =
      dirtyInvalidationsForFrame(std::move(patchedChild), dirtyEntitySnapshot);

  // On first renderFrame the `RenderingInstanceComponent` view is empty (it
  // gets built by `prepareDocumentForRendering` below), so the mandatory /
  // bucket detectors can't score anything useful. Defer them to the first
  // post-prepare frame by also rescanning whenever `hintsScanned_` is false.
  //
  // The same condition applies whenever the document is dirty:
  // `RenderingContext::invalidateRenderTree()` (called by
  // `SVGDocument::setCanvasSize` etc.) wipes every RIC. Running the
  // detector against either that empty view or the stale pre-mutation view
  // can incorrectly drop a still-live mandatory layer or retain one whose
  // entity just became `display:none`. Skip the pre-prepare scan in that
  // case and let the post-prepare branch below reconcile against the freshly
  // rebuilt RIC view. Pinned by `MandatoryFilterLayerSurvivesCanvasResize`
  // and the editor's same-frame display:none layer suppression test.
  const bool deferDetectorsToPostPrepare = documentDirty;
  const ResolveOptions resolveOptions{
      .enableInteractionHints = config_.autoPromoteInteractions,
      .enableAnimationHints = config_.autoPromoteAnimations,
      .enableComplexityBucketHints = config_.complexityBucketing,
  };
  {
    ZoneScopedN("Compositor::resolver.resolve");
    resolveLayerAssignments(registry, resolveOptions);
  }
  {
    ZoneScopedN("Compositor::reconcileLayers");
    reconcileLayers(registry);
  }
  // Only blow away every cached layer bitmap on a full tree rebuild
  // (`RenderTreeState::needsFullRebuild`) - that's when every entity handle
  // and RIC has been replaced and none of the old bitmaps are still keyed on
  // anything valid. Per-entity dirty flags (e.g., a single transform attribute
  // mutation from `SetTransformCommand` on drag release) intentionally do
  // NOT set `rootDirty_` here: `consumeDirtyFlags()` below inspects the
  // dirty set, marks just the affected layers, and escalates to `rootDirty_`
  // only when a dirty entity lives outside every promoted layer. Keeping
  // this fine-grained is what lets drag-release → drag-again on the same
  // entity reuse all the mandatory-filter bitmaps instead of paying the
  // full filter rasterization cost every time.
  if (needsFullRebuild) {
    rootDirty_ = true;
  }
  // A document edit can reduce retained memory or change element bounds, so clear any cached
  // refusal before either the empty-layer early return or active-hint re-evaluation.
  const bool documentNeedsPrepare = !documentPrepared_ || documentDirty || rootDirty_;
  clearCachedRefusalIfDocumentChanged(documentNeedsPrepare);

  // If no promoted layers yet, take the simple full-render path. This
  // runs `prepareDocumentForRendering` through the guarded live-document draw,
  // so by the time the detectors run afterwards they can observe RICs.
  //
  // Retained-cache warmup: after the detectors pick up mandatory / bucket layers, rasterize them
  // before the first interaction has to. Standalone callers keep the original same-call behavior;
  // interactive owners may publish the already-correct flat draw and run the offscreen-only work
  // from a later cancellable worker turn.
  if (layers_.empty()) {
    renderWithoutPromotedLayers(viewport, surfaceFromCanvas, resolveOptions,
                                !hintsScanned_ || deferDetectorsToPostPrepare);
    return;
  }

  // Only prepare the document when it hasn't been prepared yet or when
  // dirty. `prepareDocumentForRendering` rebuilds the render instance tree,
  // which is expensive. During drag (composition transform changes only),
  // we skip preparation since the document content hasn't changed.
  //
  // `documentDirty` triggers prepare whenever ANY entity changed - we need
  // RICs rebuilt so the subsequent `consumeDirtyFlags` -> rasterize pass
  // sees the updated entity transforms. `rootDirty_` is reserved for the
  // more aggressive "invalidate all caches" path used on full-tree
  // rebuilds; individual entity dirty flags now flow through
  // `consumeDirtyFlags` for precise per-layer invalidation.
  if (documentNeedsPrepare) {
    ZoneScopedN("Compositor::prepareDocumentPath");
    ParseWarningSink warningSink;
    {
      ZoneScopedN("Compositor::prepareDocumentForRendering");
      RendererUtils::prepareDocumentForRendering(document(), /*verbose=*/false, warningSink,
                                                 renderer_.get().preparationScheduler());
    }
    documentPrepared_ = true;
    refreshLayerMetadata();

    // After preparation, keep the global rebuild signal consumed. RenderingContext clears this
    // after a successful render-tree instantiation; this write is a defensive no-op for callers
    // that still reach this path with the flag set.
    if (registry.ctx().contains<components::RenderTreeState>()) {
      registry.ctx().get<components::RenderTreeState>().needsFullRebuild = false;
    }

    // First prepare completed - run detectors now if they haven't yet,
    // OR re-run them when the pre-prepare branch deferred to here
    // because RICs had just been wiped by `invalidateRenderTree()`.
    if (!hintsScanned_ || deferDetectorsToPostPrepare) {
      ZoneScopedN("Compositor::detectorsAfterFirstPrepare");
      mandatoryDetector_.reconcile(registry);
      reconcileRenderTargetHints(registry);
      if (config_.complexityBucketing) {
        complexityBucketer_.reconcile(registry);
      }
      hintsScanned_ = true;
      resolveLayerAssignments(registry, resolveOptions);
      reconcileLayers(registry);
    }
    if (dropUnsafeInteractionHints(registry)) {
      resolveLayerAssignments(registry, resolveOptions);
      reconcileLayers(registry);
      markAllSegmentsDirty();
    }
  }

  withdrawOutgrownAdmissions(registry, viewport, surfaceFromCanvas, resolveOptions);
  // Promotion used the preceding overview raster. Recheck complete selected-object geometry
  // against this frame's zoom before allocating any tiles, and restore owning tiles now if it
  // no longer fits. The old complete frame remains presentable until this frame is ready.
  dropOversizedInteractionHintsForViewport(registry, viewport, surfaceFromCanvas, firstViewport,
                                           surfaceChanged, viewportSizeChanged, dirtyEntitySnapshot,
                                           transformDirtyEntities, /*allowAffineDragPreview=*/true,
                                           interactionBoundsMayChange);

  if (layers_.empty()) {
    renderAfterLastLayerRemoved(viewport, surfaceFromCanvas);
    return;
  }

  // Update composition transforms for layers whose stamped transform
  // differs from their current RIC transform by a pure translation.
  // This covers the descendant-layer case: when a parent group drags,
  // its mandatory-promoted descendant layers (filter groups, clip-path
  // groups) get new RIC transforms via the cascade in
  // `prepareDocumentForRendering`, but aren't themselves in
  // `dirtyEntitySnapshot`, so the fast-path loop above misses them.
  // Without this pass, those layers' cached bitmaps compose at the
  // pre-drag stamp position while surrounding static segments re-
  // rasterize at the post-drag position, producing misalignment
  // crescents at the sub-layers' rendered edges (the
  // `#Clouds_with_gradients` splash artifact).
  // `worldFromEntityTransform` is stamped by `RenderingContext` as
  // `absoluteTransform × canvasFromDocument` (for worldIsCanvas
  // entities). With the canvas-from-canvas delta formula below
  // (`oldEFW * newWFE`), the result is already in canvas-pixel space
  // and feeds straight into the `setTransform` + `drawImage` compose
  // pipeline. `ScaledCanvasTranslationOnlyDragProducesCorrectPixels`
  // pins the 2× canvas (retina/zoomed) drag delta and
  // `LayerComposeOffsetReflectsDocumentDeltaForResizedElement` pins
  // the previously-resized-element drag delta.
  updateTranslatedLayerComposeTransforms(registry, viewport, surfaceFromCanvas);

  if (!offscreenSupportKnown_) {
    // Probe through the pool: a successful probe leaves its instance pooled
    // for the rasterize loop below rather than paying a teardown.
    if (auto probe = acquireOffscreen()) {
      recycleOffscreen(std::move(probe));
      offscreenSupported_ = true;
    }
    offscreenSupportKnown_ = true;
  }

  if (!offscreenSupported_) {
    RendererDriver driver(renderer(), false, nullptr, styleWork_);
    driver.draw(document(), viewport, surfaceFromCanvas);
    noteFlatFrameDrawn();
    rootDirty_ = false;
    return;
  }

  // Check dirty flags on promoted entities. Uses the snapshot captured
  // before `prepareDocumentForRendering` cleared `DirtyFlagsComponent`.
  // This marks just the layers whose range contains a mutated entity;
  // everything else stays cached. Filter layers whose subtree didn't
  // change - the common case when the user drags an unrelated element -
  // keep their bitmaps through the mutation and the next drag starts
  // with the filter cache already warm.
  {
    ZoneScopedN("Compositor::consumeDirtyFlags");
    consumeDirtyFlags(dirtyInvalidationSnapshot);
  }

  const Vector2i currentCanvasSize = BitmapDimensionsForViewport(viewport);
  {
    uint32_t liveHints = 0;
    Entity liveDragCandidate = entt::null;
    for (const auto& [hintEntity, hint] : activeHints_) {
      if (pendingDemotions_.contains(hintEntity)) {
        continue;
      }
      ++liveHints;
      liveDragCandidate = hintEntity;
    }
    if (liveHints == 1 && findLayer(liveDragCandidate) != nullptr) {
      splitStaticLayersEntity_ = liveDragCandidate;
      splitStaticLayersViewport_ = currentCanvasSize;
    }
  }

  // Re-rasterize dirty promoted layers. Dirty tracking subsumes what
  // `requiresConservativeFallback()` used to trigger here: the explicit
  // "conservative" invalidation above now flips `isDirty()` when the
  // document actually changed, so we don't need to force re-rasterization
  // of conservative-fallback layers on every frame. `rootDirty_` is
  // reserved for full-tree rebuilds; individual entity mutations flow
  // through `consumeDirtyFlags(dirtyEntitySnapshot)`. This is what keeps
  // drag-release → drag-again on the same entity from re-rasterizing
  // every mandatory filter layer.
  {
    ZoneScopedN("Compositor::rasterizeDirtyLayersLoop");
    for (auto& layer : layers_) {
      // An immediate (direct-render) layer normally re-rasterizes every frame.
      // But on a drag frame the layer's pixel content is unchanged - only its
      // compose transform drifted, which the fast path above already encoded as
      // a non-identity `canvasFromBitmap` against the still-valid rasterize-time
      // stamp. Re-rasterizing such a layer here would call `setBitmap`, which
      // resets `canvasFromBitmap_` to identity (clobbering the just-computed
      // compose offset) and bumps the texture generation (defeating bitmap
      // reuse on the editor's GL upload path).
      //
      // Reuse the cached bitmap and keep the compose offset whenever the layer
      // is clean and still has a valid rasterize-time stamp - regardless of
      // whether `canvasFromBitmap` is identity (settled / re-promote within the
      // hysteresis window), a pure translation (the bitmap slides,
      // pixel-exact), or a single-entity affine (rotate/scale - the bitmap is
      // transformed as a live quad, a soft preview that re-rasterizes crisp once
      // the drag settles). `isDirty()` (consumed above) is the genuine
      // content-change signal that forces a re-raster; the FORM of
      // `canvasFromBitmap` must not. The previous `isTranslation()` guard
      // re-rasterized every rotate/scale frame, which reset `canvasFromBitmap`
      // to identity and dropped the shape off the live-tracking path so it
      // lagged the overlay (#6/#7). See compositor
      // `LayerComposeOffsetTracksDomTranslationDelta`,
      // `RotationDragCarriesAffineInCanvasFromBitmapForLockstep`, and
      // `M9RepromoteSameEntityCancelsPendingDemote`.
      const bool immediateDragReuse = CanReuseImmediateDragLayer(layer, rootDirty_);
      const bool needsRaster =
          (layer.isDirty() || layer.isImmediate() || !layer.hasRenderablePayload() || rootDirty_) &&
          !immediateDragReuse;
      if (needsRaster) {
        // Bail between layer rasterizes. The remaining dirty
        // layers keep their `isDirty()` flag set, so the next
        // `renderFrame` finishes them. Returns directly out of
        // `renderFrame` rather than `break`-ing because subsequent
        // steps (`resyncSegmentsToLayerSet`, `composeLayers`) would
        // run against a partially-rasterized layer set and either
        // produce a torn composite snapshot or trip the dual-path
        // pixel-identity assertion.
        if (isCancelled()) {
          return;
        }
        if (!rasterizeDirtyLayer(layer, viewport, surfaceFromCanvas, dirtyInvalidationSnapshot)) {
          return;
        }
        if (layer.isImmediate()) {
          lastRenderFrameStats_.immediateRasterizeMs += layer.lastRasterizeMs();
          ++lastRenderFrameStats_.immediateTileCount;
        } else {
          lastRenderFrameStats_.cachedRasterizeMs += layer.lastRasterizeMs();
          ++lastRenderFrameStats_.cachedTileCount;
        }
      }
    }
  }
  releaseLayerPayloadsOfAnotherRaster(currentCanvasSize, surfaceFromCanvas);

  // Rasterize dirty static segments. `staticSegments_` holds one bitmap
  // per paint-order slot between promoted layers (plus the ends), and
  // `staticSegmentDirty_` tracks which slots need re-rasterization.
  // Structural changes (layer count, canvas size, `rootDirty_` from a
  // full tree rebuild) flip every slot dirty; per-entity mutations only
  // flip the containing slot dirty via `consumeDirtyFlags`.
  // Resync `staticSegments_` to the current layer set, preserving
  // cached bitmaps whose boundary identity survived. When the user
  // clicks-to-drag, the ONLY segment that structurally changes is the
  // one the drag target's paint-order range falls inside of - it
  // splits in two. Every other segment (before-first-filter-group,
  // between-filter-groups-that-didn't-contain-the-target, after-last-
  // filter-group) keeps its cached bitmap. That's what gets click-to-
  // first-pixel under 100 ms on `donner_splash.svg` instead of
  // rebuilding every filter-group's inline neighbor from scratch.
  //
  // `rootDirty_` forces a full invalidation - used for structural
  // rebuilds where we can't trust any cached state (e.g., needsFull
  // Rebuild from a reparse that didn't take the structural remap).
  if (rootDirty_) {
    staticSegments_.clear();
    staticSegmentStyleWorkIncomplete_.clear();
    staticSegmentTextures_.clear();
    staticSegmentBoundaries_.clear();
    staticSegmentDirty_.clear();
    staticSegmentOffsets_.clear();
    staticSegmentLastRasterizeMs_.clear();
    staticSpanPlans_.clear();
    staticSegmentsCanvas_ = Vector2i::Zero();
    hasStaticSegmentsSurfaceFromCanvas_ = false;
    staticSegmentsLayerCount_ = 0;
    splitStaticLayersEntity_ = entt::null;
    splitStaticLayersViewport_ = Vector2i::Zero();
    rootDirty_ = false;
  }
  bool anySegmentDirty = false;
  {
    ZoneScopedN("Compositor::resyncSegmentsToLayerSet");
    anySegmentDirty = resyncSegmentsToLayerSet(currentCanvasSize, surfaceFromCanvas);
  }
  if (anySegmentDirty) {
    // Segment set changed; clear the drag-target tracking so the
    // next snapshot re-derives it.
    splitStaticLayersEntity_ = entt::null;
    splitStaticLayersViewport_ = Vector2i::Zero();
  }
  {
    ZoneScopedN("Compositor::cascadeTransformDirtyToDescendantSegments");
    cascadeTransformDirtyToDescendantSegments(transformDirtyEntities);
  }
  {
    ZoneScopedN("Compositor::rasterizeDirtyStaticSegments");
    rasterizeDirtyStaticSegments(viewport, surfaceFromCanvas);
  }

  finishFrameAfterStaticSegments(registry, viewport, surfaceFromCanvas, resolveOptions,
                                 currentCanvasSize);
}

namespace {

bool CompatibleIdentitySnapshots(const RendererBitmap& actual, const RendererBitmap& reference) {
  return !actual.empty() && !reference.empty() && actual.dimensions == reference.dimensions &&
         actual.rowBytes == reference.rowBytes && actual.alphaType == reference.alphaType &&
         actual.pixels.size() == reference.pixels.size() &&
         actual.rowBytes >= uint64_t(actual.dimensions.x) * 4u &&
         actual.pixels.size() / actual.rowBytes >= size_t(actual.dimensions.y);
}

}  // namespace

std::unique_ptr<RendererInterface> CompositorController::createPixelIdentityReference() {
  if (isCancelled()) {
    return nullptr;
  }
  auto offscreen = renderer().createOffscreenInstance();
  if (isCancelled()) {
    return nullptr;
  }
  if (!offscreen) {
    lastRenderFrameStats_.pixelIdentityVerification =
        PixelIdentityVerificationStatus::SnapshotUnavailable;
  }
  return offscreen;
}

bool CompositorController::drawPixelIdentityReference(
    RendererInterface& reference, const std::shared_ptr<components::StyleResourceBudget>& work,
    const RenderViewport& viewport, const Transform2d& surfaceFromCanvas) {
  if (isCancelled()) {
    return false;
  }
  // Keep full-document traversal: the separate interruptible range dispatcher does not implement
  // every full-document operation. Poll around this existing bounded operation instead.
  RendererDriver driver(reference, false, nullptr, work);
  driver.draw(document(), viewport, surfaceFromCanvas);
  return !isCancelled();
}

std::optional<RendererBitmap> CompositorController::capturePixelIdentitySnapshot(
    RendererInterface& source) {
  if (isCancelled()) {
    return std::nullopt;
  }
  RendererBitmap snapshot = source.takeSnapshot();
  if (isCancelled()) {
    return std::nullopt;
  }
  if (snapshot.empty()) {
    lastRenderFrameStats_.pixelIdentityVerification =
        PixelIdentityVerificationStatus::SnapshotUnavailable;
    return std::nullopt;
  }
  return snapshot;
}

bool CompositorController::assertPixelIdentityUnlessCancelled(const RendererBitmap& actual,
                                                              const RendererBitmap& reference) {
  if (isCancelled()) {
    return false;
  }
  size_t mismatch = 0;
  for (size_t i = 0; i < actual.pixels.size(); ++i) {
    if (actual.pixels[i] != reference.pixels[i]) {
      ++mismatch;
    }
  }
  if (isCancelled()) {
    return false;
  }
  UTILS_RELEASE_ASSERT_MSG(
      mismatch == 0,
      "Compositor dual-path pixel-identity assertion failed: composited output "
      "differs from full-render reference. Check 0025 § Dual-path debug assertion.");
  return true;
}

void CompositorController::verifyComposedPixelIdentity(const RenderViewport& viewport,
                                                       const Transform2d& surfaceFromCanvas) {
  if (styleWork_->rejected() || composedStyleWorkIncomplete_) {
    lastRenderFrameStats_.pixelIdentityVerification =
        PixelIdentityVerificationStatus::InconclusiveStyleWork;
    return;
  }
  // This diagnostic owns an independent allowance with the same limits. Sharing the depleted
  // frame allowance would change which reference occurrences are admitted. Keep reference pixels
  // offscreen so a refused diagnostic cannot replace the user's presented composition.
  auto offscreen = createPixelIdentityReference();
  if (!offscreen) {
    return;
  }
  const auto actual = capturePixelIdentitySnapshot(renderer());
  if (!actual) {
    return;
  }
  auto referenceWork = std::make_shared<components::StyleResourceBudget>(styleWork_->limits());
  if (!drawPixelIdentityReference(*offscreen, referenceWork, viewport, surfaceFromCanvas)) {
    return;
  }
  if (referenceWork->rejected()) {
    lastRenderFrameStats_.pixelIdentityVerification =
        PixelIdentityVerificationStatus::InconclusiveStyleWork;
    return;
  }
  const auto reference = capturePixelIdentitySnapshot(*offscreen);
  if (!reference) {
    return;
  }
  if (!CompatibleIdentitySnapshots(*actual, *reference)) {
    lastRenderFrameStats_.pixelIdentityVerification =
        PixelIdentityVerificationStatus::SnapshotUnavailable;
    return;
  }
  if (assertPixelIdentityUnlessCancelled(*actual, *reference)) {
    lastRenderFrameStats_.pixelIdentityVerification = PixelIdentityVerificationStatus::Compared;
  }
}

size_t CompositorController::layerCount() const {
  return layers_.size();
}

size_t EffectiveCompositorMemoryBudget() {
#ifdef __EMSCRIPTEN__
  return kBrowserCompositorMemoryBytes;
#else
  return kMaxCompositorMemoryBytes;
#endif
}

size_t EffectiveCompositorHeapBitmapBudget() {
#ifdef __EMSCRIPTEN__
  const size_t heapBytes = emscripten_get_heap_size();
  return std::min(kBrowserCompositorMemoryBytes, heapBytes / 3);
#else
  return kMaxCompositorMemoryBytes;
#endif
}

bool CompositorController::retainedMemoryAtBudget() const {
  const BitmapMemoryBreakdown breakdown = bitmapMemoryBreakdown();
  const size_t heapBitmapBytes = breakdown.segmentBitmapBytes + breakdown.layerBitmapBytes;
  const size_t retainedBytes =
      heapBitmapBytes + breakdown.segmentTextureBytes + breakdown.layerTextureBytes;
  // A frame that rebuilds every tile charges each of them and its frame target, one canvas-sized
  // surface, against the renderer's per-frame surface budget. While a slot is presented directly
  // the editor also holds the composed frame it presents in place of the tiles, a second
  // canvas-sized surface.
  std::uint64_t frameTargetBytes = 0;
  if (hasLastViewport_) {
    const Vector2i canvasSize = BitmapDimensionsForViewport(lastViewport_);
    const std::uint64_t canvasBytes = static_cast<std::uint64_t>(std::max(canvasSize.x, 0)) *
                                      static_cast<std::uint64_t>(std::max(canvasSize.y, 0)) * 4u;
    frameTargetBytes = hasBudgetDirectSlot(canvasSize) ? 2u * canvasBytes : canvasBytes;
  }
  return static_cast<std::uint64_t>(retainedBytes) + frameTargetBytes >=
             static_cast<std::uint64_t>(retainedMemoryBudgetBytes()) ||
         heapBitmapBytes >= heapBitmapBudgetBytes();
}

size_t CompositorController::retainedMemoryBudgetBytes() const {
  return config_.retainedMemoryBudgetBytes.value_or(EffectiveCompositorMemoryBudget());
}

size_t CompositorController::heapBitmapBudgetBytes() const {
  return config_.heapBitmapBudgetBytes.value_or(EffectiveCompositorHeapBitmapBudget());
}

size_t CompositorController::totalBitmapMemory() const {
  const BitmapMemoryBreakdown breakdown = bitmapMemoryBreakdown();
  return breakdown.segmentBitmapBytes + breakdown.segmentTextureBytes + breakdown.layerBitmapBytes +
         breakdown.layerTextureBytes;
}

CompositorController::BitmapMemoryBreakdown CompositorController::bitmapMemoryBreakdown() const {
  BitmapMemoryBreakdown breakdown;
  for (const auto& segment : staticSegments_) {
    breakdown.segmentBitmapBytes += segment.pixels.size();
    if (!segment.pixels.empty()) {
      ++breakdown.segmentCount;
    }
  }
  for (const auto& texture : staticSegmentTextures_) {
    if (texture == nullptr) {
      continue;
    }
    const Vector2i dims = texture->dimensions();
    breakdown.segmentTextureBytes += static_cast<size_t>(dims.x) * static_cast<size_t>(dims.y) * 4u;
  }
  for (const auto& layer : layers_) {
    bool holdsPixels = false;
    // `bitmap()` may explicitly read a texture snapshot back to the CPU for diagnostics. Memory
    // accounting must remain observational and must not create a second copy of every GPU layer.
    if (layer.hasValidBitmap()) {
      breakdown.layerBitmapBytes += layer.bitmap().pixels.size();
      holdsPixels = holdsPixels || !layer.bitmap().pixels.empty();
    }
    if (layer.textureSnapshot() != nullptr) {
      const Vector2i dims = layer.textureSnapshot()->dimensions();
      breakdown.layerTextureBytes += static_cast<size_t>(dims.x) * static_cast<size_t>(dims.y) * 4u;
      holdsPixels = true;
    }
    if (holdsPixels) {
      ++breakdown.layerCount;
    }
  }
  // Pieces held for a masked-child drag are layer textures for the length of the drag.
  breakdown.layerTextureBytes += maskedChildDragPieceBytes();
  return breakdown;
}

CompositorLayer* CompositorController::findLayer(Entity entity) {
  auto it = std::find_if(layers_.begin(), layers_.end(), [entity](const CompositorLayer& layer) {
    return layer.entity() == entity;
  });
  return it != layers_.end() ? &(*it) : nullptr;
}

const CompositorLayer* CompositorController::findLayer(Entity entity) const {
  auto it = std::find_if(layers_.begin(), layers_.end(), [entity](const CompositorLayer& layer) {
    return layer.entity() == entity;
  });
  return it != layers_.end() ? &(*it) : nullptr;
}

namespace {

// Encode a segment's boundary pair into a stable 64-bit tileId. Two
// 32-bit entity ids pack into the low 63 bits; the high bit (bit 63)
// stays 0 to distinguish from layer tiles.
}  // namespace

size_t CompositorController::findSegmentForEntity(Entity entity) const {
  Registry& registry = document().registry();
  if (!registry.valid(entity) || !registry.all_of<components::RenderingInstanceComponent>(entity)) {
    return layers_.size();
  }
  const int entityDrawOrder =
      registry.get<components::RenderingInstanceComponent>(entity).drawOrder;
  for (size_t i = 0; i < layers_.size(); ++i) {
    const Entity layerFirst = layers_[i].firstEntity();
    if (!registry.valid(layerFirst) ||
        !registry.all_of<components::RenderingInstanceComponent>(layerFirst)) {
      continue;
    }
    const int layerFirstDrawOrder =
        registry.get<components::RenderingInstanceComponent>(layerFirst).drawOrder;
    if (entityDrawOrder < layerFirstDrawOrder) {
      return i;
    }
  }
  return layers_.size();
}

bool CompositorController::consumeIdEdits(Registry& registry) {
  auto* state = registry.ctx().find<components::RenderTreeState>();
  if (state == nullptr || !state->hasChangedIds()) {
    return false;
  }
  // `prepareIdEditsBeforeFrame` already marked the elements whose fragment references name a
  // changed id (and rendered elements whose own id changed, or `rootDirty_` for non-subject
  // selectors / SMIL animations) before `InvalidateReferenceDependents` and the dirty snapshot
  // ran. Clear the pending id-edit record now and rescan layer detectors after the next prepare so
  // restyled or newly-filtered layers reconcile; clearing `hintsScanned_` also keeps a drag in the
  // same frame off the transform-only fast path.
  if (!state->hasBeenBuilt) {
    rootDirty_ = true;
  }
  hintsScanned_ = false;
  state->changedIds.clear();
  state->changedIdEntities.clear();
  return true;
}

void CompositorController::markAllSegmentsDirty() {
  staticSegmentDirty_.assign(layers_.size() + 1, true);
}

namespace {

bool HasPromotedLayerAssignmentOrAncestor(Registry& registry, Entity entity) {
  using TreeComponent = donner::components::TreeComponent;
  for (Entity cur = entity; cur != entt::null && registry.valid(cur);) {
    const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(cur);
    if (assignment != nullptr && assignment->layerId != 0) {
      return true;
    }
    const auto* tree = registry.try_get<TreeComponent>(cur);
    cur = tree != nullptr ? tree->parent() : entt::null;
  }
  return false;
}

bool IsDrawOrderInsideLayer(Registry& registry, const CompositorLayer& layer, int entityDrawOrder) {
  if (!registry.valid(layer.firstEntity()) || !registry.valid(layer.lastEntity())) {
    return false;
  }
  const auto* first = registry.try_get<components::RenderingInstanceComponent>(layer.firstEntity());
  const auto* last = registry.try_get<components::RenderingInstanceComponent>(layer.lastEntity());
  return first != nullptr && last != nullptr && first->drawOrder <= entityDrawOrder &&
         entityDrawOrder <= last->drawOrder;
}

bool IsEntityInsidePromotedLayer(Registry& registry, std::span<const CompositorLayer> layers,
                                 Entity entity) {
  if (HasPromotedLayerAssignmentOrAncestor(registry, entity)) {
    return true;
  }
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
  if (instance == nullptr) {
    return false;
  }
  const int entityDrawOrder = instance->drawOrder;
  return std::any_of(layers.begin(), layers.end(), [&](const CompositorLayer& layer) {
    return IsDrawOrderInsideLayer(registry, layer, entityDrawOrder);
  });
}

size_t FindStaticSegmentIndex(Registry& registry, std::span<const CompositorLayer> layers,
                              Entity entity) {
  if (!registry.valid(entity) || !registry.all_of<components::RenderingInstanceComponent>(entity)) {
    return layers.size();
  }
  const int entityDrawOrder =
      registry.get<components::RenderingInstanceComponent>(entity).drawOrder;
  for (size_t i = 0; i < layers.size(); ++i) {
    const Entity layerFirst = layers[i].firstEntity();
    if (!registry.valid(layerFirst) ||
        !registry.all_of<components::RenderingInstanceComponent>(layerFirst)) {
      continue;
    }
    if (entityDrawOrder <
        registry.get<components::RenderingInstanceComponent>(layerFirst).drawOrder) {
      return i;
    }
  }
  return layers.size();
}

void MarkExternalShadowCopySegmentsDirty(Registry& registry,
                                         std::span<const CompositorLayer> layers, Entity target,
                                         std::vector<bool>& staticSegmentDirty) {
  for (const auto& [shadowEntity, shadow] :
       registry.view<components::ShadowEntityComponent>().each()) {
    if (shadow.lightEntity != target && !IsDomDescendantOf(registry, shadow.lightEntity, target)) {
      continue;
    }
    if (!registry.all_of<components::RenderingInstanceComponent>(shadowEntity) ||
        IsEntityInsidePromotedLayer(registry, layers, shadowEntity)) {
      continue;
    }
    const size_t segIdx = FindStaticSegmentIndex(registry, layers, shadowEntity);
    if (segIdx < staticSegmentDirty.size()) {
      staticSegmentDirty[segIdx] = true;
    }
  }
}

}  // namespace

void CompositorController::cascadeTransformDirtyToDescendantSegments(
    const std::vector<Entity>& transformDirtyEntities) {
  Registry& registry = document().registry();
  using TreeComponent = donner::components::TreeComponent;
  for (const Entity entity : transformDirtyEntities) {
    MarkExternalShadowCopySegmentsDirty(registry, layers_, entity, staticSegmentDirty_);
    // Any entity inside a promoted layer's subtree or paint-order range (either the
    // layer root or a descendant of a promoted ancestor) renders into that layer's
    // retained tile rather than a static segment. Calling `findSegmentForEntity` on
    // such an entity would match the unrelated static segment after the owning layer
    // and force unnecessary re-rasterization on every drag frame.
    if (IsEntityInsidePromotedLayer(registry, layers_, entity)) {
      continue;
    }
    if (registry.all_of<components::RenderingInstanceComponent>(entity)) {
      const size_t selfSegIdx = findSegmentForEntity(entity);
      if (selfSegIdx < staticSegmentDirty_.size()) {
        staticSegmentDirty_[selfSegIdx] = true;
      }
    }
    std::vector<Entity> stack;
    if (const auto* tree = registry.try_get<TreeComponent>(entity)) {
      for (Entity child = tree->firstChild(); child != entt::null;
           child = registry.get<TreeComponent>(child).nextSibling()) {
        stack.push_back(child);
      }
    }
    while (!stack.empty()) {
      const Entity descendant = stack.back();
      stack.pop_back();
      const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(descendant);
      if (assignment != nullptr && assignment->layerId != 0) {
        continue;  // sub-layer: handled by its own canvasFromBitmap.
      }
      if (registry.all_of<components::RenderingInstanceComponent>(descendant)) {
        const size_t segIdx = findSegmentForEntity(descendant);
        if (segIdx < staticSegmentDirty_.size()) {
          staticSegmentDirty_[segIdx] = true;
        }
      }
      if (const auto* dtree = registry.try_get<TreeComponent>(descendant)) {
        for (Entity grandchild = dtree->firstChild(); grandchild != entt::null;
             grandchild = registry.get<TreeComponent>(grandchild).nextSibling()) {
          stack.push_back(grandchild);
        }
      }
    }
  }
}

std::optional<Box2d> CompositorController::damageBoundsForDirtyEntity(
    Registry& registry, Entity entity, std::span<const Entity> containingLayers,
    std::size_t dirtyEntityCount) const {
  if (dirtyEntityCount != 1u || !hasLastViewport_ || !hasLastSurfaceFromCanvas_ ||
      containingLayers.size() != 1u || containingLayers.front() == entity) {
    return std::nullopt;
  }
  if (!canPatchDirtyEntity(registry, entity, containingLayers.front())) {
    return std::nullopt;
  }
  return translatedDamageBounds(registry, entity);
}

bool CompositorController::canPatchDirtyEntity(Registry& registry, Entity entity,
                                               Entity owner) const {
  constexpr uint16_t kPureTransformFlags = components::DirtyFlagsComponent::Layout |
                                           components::DirtyFlagsComponent::Transform |
                                           components::DirtyFlagsComponent::WorldTransform |
                                           components::DirtyFlagsComponent::RenderInstance;
  const auto* flags = registry.try_get<components::DirtyFlagsComponent>(entity);
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(entity);
  const CompositorLayer* ownerLayer = findLayer(owner);
  return flags != nullptr && instance != nullptr && ownerLayer != nullptr &&
         (flags->flags & ~kPureTransformFlags) == 0 &&
         instance->dataHandle(registry).all_of<components::ComputedPathComponent>() &&
         HasStableDamageContext(registry, entity, owner) &&
         OwnerSupportsDamagePatching(registry, *ownerLayer);
}

std::optional<Box2d> CompositorController::translatedDamageBounds(Registry& registry,
                                                                  Entity entity) const {
  const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
  RendererDriver boundsDriver(renderer());
  const std::optional<Box2d> oldBounds = boundsDriver.computeEntityRangeBounds(
      registry, entity, entity, lastViewport_, lastSurfaceFromCanvas_,
      RendererDriver::EntityRangeBoundsOptions{
          .clipToCanvas = false,
          .allowMaskSuperset = true,
      });
  if (!oldBounds.has_value()) {
    return std::nullopt;
  }
  const Transform2d newWorldFromEntity = CurrentWorldFromEntity(registry, entity);
  const Transform2d oldOutput = instance.worldFromEntityTransform * lastSurfaceFromCanvas_;
  const Transform2d newOutput = newWorldFromEntity * lastSurfaceFromCanvas_;
  for (std::size_t i = 0; i < 4; ++i) {
    if (!NearEquals(oldOutput.data[i], newOutput.data[i])) {
      return std::nullopt;
    }
  }
  const Vector2d delta = newOutput.translation() - oldOutput.translation();
  if (!std::isfinite(delta.x) || !std::isfinite(delta.y) || delta.lengthSquared() == 0.0) {
    return std::nullopt;
  }
  Box2d damage = *oldBounds;
  damage.addBox(Box2d(oldBounds->topLeft + delta, oldBounds->bottomRight + delta));
  return damage;
}

std::vector<CompositorController::DirtyEntityInvalidation>
CompositorController::captureDirtyEntityInvalidations(
    const std::vector<Entity>& dirtyEntities) const {
  Registry& registry = document().registry();
  std::vector<DirtyEntityInvalidation> result;
  result.reserve(dirtyEntities.size());

  for (const Entity entity : dirtyEntities) {
    DirtyEntityInvalidation invalidation;
    invalidation.entity = entity;

    if (registry.valid(entity) && registry.all_of<components::RenderingInstanceComponent>(entity)) {
      invalidation.staticSegmentIndexBeforePrepare = findSegmentForEntity(entity);
    }

    for (const CompositorLayer& layer : layers_) {
      if (layerContainsEntity(layer, entity)) {
        invalidation.containingLayerEntitiesBeforePrepare.push_back(layer.entity());
      }
    }
    // Only a single, independently moved path inside one already-retained owner can use an
    // incremental patch. A moving owner root itself uses the existing affine bitmap fast path.
    invalidation.damageBoundsCanvas = damageBoundsForDirtyEntity(
        registry, entity, invalidation.containingLayerEntitiesBeforePrepare, dirtyEntities.size());

    result.push_back(std::move(invalidation));
  }

  return result;
}

void CompositorController::markDirtyStaticSegmentOrRoot(
    Registry& registry, const DirtyEntityInvalidation& invalidation) {
  // Per-segment dirty: mark just the paint-order slot that contains this entity. Every other
  // segment (and every promoted layer) stays cached. Use the pre-prepare segment first so an
  // entity that just became `display:none` invalidates its prior slot; an entity with no
  // `RenderingInstanceComponent` (for example a `<defs>` target) falls back to `rootDirty_`.
  std::optional<size_t> segmentIndex = invalidation.staticSegmentIndexBeforePrepare;
  if (!segmentIndex.has_value() && registry.valid(invalidation.entity) &&
      registry.all_of<components::RenderingInstanceComponent>(invalidation.entity)) {
    segmentIndex = findSegmentForEntity(invalidation.entity);
  }
  if (segmentIndex.has_value() && *segmentIndex < staticSegmentDirty_.size()) {
    staticSegmentDirty_[*segmentIndex] = true;
  } else {
    rootDirty_ = true;
  }
}

void CompositorController::consumeDirtyFlags(
    const std::vector<DirtyEntityInvalidation>& dirtyInvalidations) {
  Registry& registry = document().registry();

  // Keep `staticSegmentDirty_` sized correctly so we can flip per-segment
  // flags below. A fresh compositor (or one whose layer set just changed)
  // arrives here with a smaller/larger vector.
  if (staticSegmentDirty_.size() != layers_.size() + 1) {
    staticSegmentDirty_.assign(layers_.size() + 1, true);
  }

  for (const DirtyEntityInvalidation& invalidation : dirtyInvalidations) {
    const Entity entity = invalidation.entity;
    bool matchedPromotedRange = false;
    for (auto& layer : layers_) {
      if (!registry.valid(layer.entity())) {
        layer.markDirty();
        continue;
      }

      const bool wasInLayerBeforePrepare =
          std::find(invalidation.containingLayerEntitiesBeforePrepare.begin(),
                    invalidation.containingLayerEntitiesBeforePrepare.end(),
                    layer.entity()) != invalidation.containingLayerEntitiesBeforePrepare.end();
      if (layerContainsEntity(layer, entity) || wasInLayerBeforePrepare) {
        layer.markDirty();
        matchedPromotedRange = true;
      }
    }

    if (!matchedPromotedRange) {
      markDirtyStaticSegmentOrRoot(registry, invalidation);
    }
  }

  // Global render tree state.
  if (registry.ctx().contains<components::RenderTreeState>()) {
    auto& state = registry.ctx().get<components::RenderTreeState>();
    if (state.needsFullRebuild) {
      rootDirty_ = true;
      markAllSegmentsDirty();
      for (auto& layer : layers_) {
        layer.markDirty();
      }
    }
  }
}

void CompositorController::refreshLayerRangeAndFallbacks(Registry& registry,
                                                         CompositorLayer& layer) {
  const auto [firstEntity, lastEntity] = computeEntityRange(registry, layer.entity());
  layer.setEntityRange(firstEntity, lastEntity);

  if (const auto* instance =
          registry.try_get<components::RenderingInstanceComponent>(layer.entity());
      instance != nullptr) {
    layer.setFallbackReasons(detectFallbackReasons(registry, *instance));
  } else {
    layer.setFallbackReasons(FallbackReason::None);
  }
}

void CompositorController::refreshLayerMetadata() {
  Registry& registry = document().registry();
  for (auto& layer : layers_) {
    if (!registry.valid(layer.entity())) {
      continue;
    }
    refreshLayerRangeAndFallbacks(registry, layer);
  }
}

bool CompositorController::documentReadsFilterBackdrop(Registry& registry) {
  return DocumentReadsFilterBackdrop(registry,
                                     document().svgElement().unsafeEntityHandle().entity());
}

void CompositorController::resolveLayerAssignments(Registry& registry, ResolveOptions options) {
  if (documentReadsFilterBackdrop(registry)) {
    // A layer rasterizes its subtree against transparency, and a tile composes source-over onto
    // whatever lies below it. Neither gives a BackgroundImage or BackgroundAlpha reader the
    // content painted before it, so such a document keeps no layers: its one static span
    // rasterizes in paint order, exactly as a full render does.
    registry.clear<ComputedLayerAssignmentComponent>();
    return;
  }
  options.exclusiveInteractionRoot = exclusiveInteractionRoot_;
  options.selectedInteractionDescendant = selectedBucketDescendant_;
  resolver_.resolve(registry, kMaxCompositorLayers, options);
}

void CompositorController::recoverFailedExclusivePromotion() {
  if (exclusiveInteractionRoot_ == entt::null ||
      lastRenderFrameStats_.textureAllocationFailureCount == 0) {
    return;
  }
  // The editor keeps its last complete published tiles when this render cannot be presented.
  // Restore the previous mandatory-layer topology now, so the next worker turn can rebuild a
  // complete owning-tile frame. Remember this refusal at the same raster size: RenderWorker may
  // retry promotion after its first render, which would otherwise repeat the failed allocation.
  failedExclusiveInteractionRoot_ = exclusiveInteractionRoot_;
  failedExclusiveCanvasSize_ =
      hasLastViewport_ ? BitmapDimensionsForViewport(lastViewport_) : Vector2i::Zero();
  failedExclusiveSurfaceFromCanvas_ = lastSurfaceFromCanvas_;
  failedInteractionRefusalReason_ = PromoteRefusalReason::MemoryLimit;
  activeHints_.erase(exclusiveInteractionRoot_);
  pendingDemotions_.erase(exclusiveInteractionRoot_);
  if (selectedBucketDescendant_ == exclusiveInteractionRoot_) {
    selectedBucketDescendant_ = entt::null;
  }
  exclusiveInteractionRoot_ = entt::null;
  Registry& registry = document().registry();
  resolveLayerAssignments(registry);
  reconcileLayers(registry);
  markAllSegmentsDirty();
  splitStaticLayersEntity_ = entt::null;
  splitStaticLayersViewport_ = Vector2i::Zero();
}

void CompositorController::reconcileLayers(Registry& registry) {
  // Step 1: drop layers whose entity no longer has a non-zero assignment.
  const auto removeIt =
      std::remove_if(layers_.begin(), layers_.end(), [&registry](const CompositorLayer& layer) {
        if (!registry.valid(layer.entity())) {
          return true;
        }
        const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(layer.entity());
        if (assignment == nullptr || assignment->layerId == 0) {
          return true;
        }
        return false;
      });
  if (removeIt != layers_.end()) {
    layers_.erase(removeIt, layers_.end());
  }

  // Step 2: add or refresh layers for entities whose assignment is non-zero.
  auto view = registry.view<ComputedLayerAssignmentComponent>();
  for (const Entity entity : view) {
    const auto& assignment = view.get<ComputedLayerAssignmentComponent>(entity);
    if (assignment.layerId == 0) {
      continue;
    }

    CompositorLayer* existing = findLayer(entity);
    if (existing != nullptr) {
      // Preserve bitmap / dirty / composition transform; update id if the
      // resolver reassigned it (e.g. a higher-weight neighbor demoted).
      if (existing->id() != assignment.layerId) {
        existing->setLayerId(assignment.layerId);
      }
      refreshLayerRangeAndFallbacks(registry, *existing);
      continue;
    }

    const auto [firstEntity, lastEntity] = computeEntityRange(registry, entity);
    layers_.emplace_back(assignment.layerId, entity, firstEntity, lastEntity);

    if (registry.all_of<components::RenderingInstanceComponent>(entity)) {
      const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
      layers_.back().setFallbackReasons(detectFallbackReasons(registry, instance));
    }

    // A layer-set change is handled by `resyncSegmentsToLayerSet`, which
    // preserves cached bitmaps for segments whose boundary identity survived.
  }

  // Sort layers by the draw order of their root entity. `composeLayers()`
  // iterates `layers_` in order when blitting, so this is what guarantees a
  // multi-layer scene composes in SVG paint order (earlier draw-order below,
  // later above). Single-layer scenes are a no-op. Stable sort preserves
  // insertion order for entities with identical `drawOrder` (shouldn't happen
  // in well-instantiated documents, but we don't want to introduce
  // nondeterminism if it does).
  std::stable_sort(layers_.begin(), layers_.end(),
                   [&registry](const CompositorLayer& a, const CompositorLayer& b) {
                     const auto* aInstance =
                         registry.try_get<components::RenderingInstanceComponent>(a.entity());
                     const auto* bInstance =
                         registry.try_get<components::RenderingInstanceComponent>(b.entity());
                     const int aDrawOrder = aInstance != nullptr ? aInstance->drawOrder : 0;
                     const int bDrawOrder = bInstance != nullptr ? bInstance->drawOrder : 0;
                     return aDrawOrder < bDrawOrder;
                   });
}

bool CompositorController::layerContainsEntity(const CompositorLayer& layer, Entity entity) const {
  Registry& registry = document().registry();
  if (!registry.valid(layer.firstEntity()) || !registry.valid(layer.lastEntity()) ||
      !registry.valid(entity)) {
    return false;
  }

  RenderingInstanceView view(registry);
  while (!view.done() && view.currentEntity() != layer.firstEntity()) {
    view.advance();
  }

  while (!view.done()) {
    const Entity current = view.currentEntity();
    if (current == entity) {
      return true;
    }
    if (current == layer.lastEntity()) {
      return false;
    }
    view.advance();
  }

  return false;
}

std::pair<Entity, Entity> CompositorController::computeEntityRange(Registry& registry,
                                                                   Entity entity) {
  if (registry.all_of<components::RenderingInstanceComponent>(entity)) {
    const auto& instance = registry.get<components::RenderingInstanceComponent>(entity);
    if (instance.subtreeInfo.has_value()) {
      return {entity, instance.subtreeInfo->lastRenderedEntity};
    }
  }

  // No `SubtreeInfo` - the entity's RIC didn't establish an isolated
  // rendering scope (plain `<g>`, e.g.). Walk the DOM tree to find
  // the last RIC-bearing descendant so the promoted layer's
  // paint-order range covers every descendant that paints.
  //
  // Rationale: if the range stays at {entity, entity}, the layer's
  // bitmap rasterizes only the group root (usually a no-op draw) and
  // the children end up in an adjacent static segment. When the
  // group's transform mutates on drag, `consumeDirtyFlags` matches
  // the entity against its single-entity layer range and stops;
  // segments carrying descendants never get marked dirty, so cached
  // bitmaps keep the children at pre-drag positions - visible as
  // "children don't move when I drag their parent." See compositor
  // golden `TwoPhaseDragOfPlainGroupMovesChildren`.
  //
  // Widening here also disables the single-entity fast path
  // (eligibility requires `firstEntity == lastEntity == e`, see
  // `renderFrame`), forcing `prepareDocumentForRendering` to run on
  // the drag-start frame. That's the correct behavior: the full
  // RIC rebuild cascades transforms to descendants. Subsequent
  // same-entity drag frames (steady state) hit the bitmap-reuse fast
  // path via `canvasFromBitmap`, so interactivity is preserved.
  //
  // Known limitation: when the subtree contains mandatory-promoted
  // sublayers (filter groups, clip-path groups), those entities are
  // still iterated by `drawEntityRange` and burned into this layer's
  // bitmap AS WELL AS into their own. The double-draw produces
  // crescent-shaped drift at gradient-orb tops on
  // `#Clouds_with_gradients` drag. Tracked for a follow-up - fix
  // requires making `drawEntityRange` layer-aware or refusing
  // user-promotion when descendants are already promoted.
  using TreeComponent = donner::components::TreeComponent;
  const auto findLastPaintingDescendant = [&registry](auto& self, Entity start) -> Entity {
    Entity result =
        registry.all_of<components::RenderingInstanceComponent>(start) ? start : entt::null;
    const auto* tree = registry.try_get<TreeComponent>(start);
    if (tree == nullptr) {
      return result;
    }
    for (Entity child = tree->firstChild(); child != entt::null;) {
      const Entity descendantLast = self(self, child);
      if (descendantLast != entt::null) {
        result = descendantLast;
      }
      child = registry.get<TreeComponent>(child).nextSibling();
    }
    return result;
  };
  const Entity lastPainting = findLastPaintingDescendant(findLastPaintingDescendant, entity);
  return {entity, lastPainting != entt::null ? lastPainting : entity};
}

void CompositorController::settleMaskedChildDrag() {
  if (!maskedChildDragPieces_.has_value()) {
    return;
  }
  if (maskedChildDragPieces_->composed) {
    // The owner's tile still holds a recomposition when its payload is the one the pieces made;
    // render it from source.
    if (CompositorLayer* owner = findLayer(maskedChildDragPieces_->owner);
        owner != nullptr && owner->generation() == maskedChildDragPieces_->ownerGeneration) {
      owner->markDirty();
    }
  }
  maskedChildDragPieces_.reset();
}

void CompositorController::endMaskedChildDrag() {
  settleMaskedChildDrag();
  owningTilesDragTarget_ = entt::null;
  maskedChildDragRefused_ = entt::null;
}

namespace {

// True when @p instance opens a compositing context of its own: opacity, blending, isolation, a
// clip or a filter applies to its whole subtree.
bool OpensCompositingContext(Registry& registry,
                             const components::RenderingInstanceComponent& instance) {
  const auto* style = instance.styleHandle(registry).try_get<components::ComputedStyleComponent>();
  if (style == nullptr || !style->properties()) {
    return true;
  }
  const auto& properties = *style->properties();
  return properties.opacity.get().value() < 1.0 ||
         properties.mixBlendMode.get().value() != MixBlendMode::Normal ||
         properties.isolation.get().value() == Isolation::Isolate || instance.hasClipPath() ||
         instance.resolvedFilter.has_value() || instance.clipRect.has_value();
}

// True when @p owner holds a retained, unshifted texture of its own subtree. A dirty owner has a
// pending raster; pieces drawn now could not stand in for it.
bool IsCleanTextureOwner(const CompositorLayer& owner) {
  return !owner.isDirty() && owner.firstEntity() == owner.entity() && !owner.isImmediate() &&
         owner.textureSnapshot() != nullptr && owner.canvasFromBitmap().isIdentity();
}

// True when @p ownerEntity is a group whose mask is its only compositing context. The pieces skip
// the owner entity itself, so it must be a container that paints nothing; opacity, blending, a
// clip-path or a filter on the owner applies to its whole content, which separately drawn pieces
// cannot reproduce.
bool OwnerPaintsOnlyThroughMask(Registry& registry, Entity ownerEntity) {
  const auto* instance = registry.try_get<components::RenderingInstanceComponent>(ownerEntity);
  const auto* type = registry.try_get<components::ElementTypeComponent>(ownerEntity);
  if (instance == nullptr || type == nullptr || type->type() != ElementType::G) {
    return false;
  }
  return instance->mask.has_value() && instance->mask->valid() &&
         !OpensCompositingContext(registry, *instance);
}

// True when every group between @p target and @p ownerEntity is plain: a context such a group
// opened would span the boundaries between the pieces.
bool HasPlainPathToOwner(Registry& registry, Entity target, Entity ownerEntity) {
  using TreeComponent = donner::components::TreeComponent;
  const auto* targetTree = registry.try_get<TreeComponent>(target);
  Entity ancestor = targetTree != nullptr ? targetTree->parent() : entt::null;
  while (ancestor != ownerEntity) {
    if (ancestor == entt::null) {
      return false;
    }
    if (const auto* instance = registry.try_get<components::RenderingInstanceComponent>(ancestor);
        instance != nullptr && (instance->mask.has_value() || instance->subtreeInfo.has_value() ||
                                OpensCompositingContext(registry, *instance))) {
      return false;
    }
    ancestor = registry.get<TreeComponent>(ancestor).parent();
  }
  return true;
}

// True when @p lhs and @p rhs share their linear part, so they differ by a translation at most.
bool SameLinearPartNear(const Transform2d& lhs, const Transform2d& rhs) {
  for (size_t i = 0; i < 4; ++i) {
    if (!NearEquals(lhs.data[i], rhs.data[i])) {
      return false;
    }
  }
  return true;
}

}  // namespace

CompositorLayer* CompositorController::soleLayerContaining(Entity entity) {
  CompositorLayer* container = nullptr;
  for (auto& layer : layers_) {
    if (layer.entity() == entity) {
      return nullptr;
    }
    if (layerContainsEntity(layer, entity)) {
      if (container != nullptr) {
        return nullptr;
      }
      container = &layer;
    }
  }
  return container;
}

CompositorLayer* CompositorController::maskedChildDragOwner(Registry& registry, Entity target) {
  if (!renderer().supportsTextureSnapshotCompositing() ||
      !registry.all_of<components::RenderingInstanceComponent>(target)) {
    return nullptr;
  }
  CompositorLayer* owner = soleLayerContaining(target);
  if (owner == nullptr || !IsCleanTextureOwner(*owner) ||
      !OwnerPaintsOnlyThroughMask(registry, owner->entity()) ||
      !HasPlainPathToOwner(registry, target, owner->entity())) {
    return nullptr;
  }
  // Layers nested inside the owner are drawn into the owner's tile by its range draw, and the
  // pieces draw the same ranges. The target itself must not be inside one (a second containing
  // layer refuses above), and a nested layer that moves in the same frame refuses in the fast
  // path.
  return owner;
}

bool CompositorController::isCarriedByDirtyPromotedRoot(
    Entity entity, const std::vector<Entity>& dirtyEntities) const {
  for (const auto& layer : layers_) {
    if (layerContainsEntity(layer, entity) &&
        std::ranges::find(dirtyEntities, layer.entity()) != dirtyEntities.end()) {
      return true;
    }
  }
  return false;
}

bool CompositorController::claimMaskedChildDrag(std::optional<MaskedChildResolution>& resolution,
                                                Entity entity, bool singleActiveDrag,
                                                const RenderViewport& viewport,
                                                const Transform2d& surfaceFromCanvas,
                                                uint16_t transformOnlyMask) {
  if (resolution.has_value()) {
    return entity == resolution->target;
  }
  // One held drag at a time: a multi-selection drag moves several entities, and a target whose
  // recomposition already failed keeps the full render for the rest of its drag.
  if (entity != owningTilesDragTarget_ || !singleActiveDrag || entity == maskedChildDragRefused_) {
    return false;
  }
  resolution = resolveMaskedChildDrag(document().registry(), entity, viewport, surfaceFromCanvas,
                                      transformOnlyMask);
  return resolution.has_value();
}

bool CompositorController::claimDirtyDescendant(
    Entity entity, const std::vector<Entity>& dirtyEntities,
    std::optional<MaskedChildResolution>& maskedChild,
    std::optional<DirtyEntityInvalidation>& patchedChild, bool singleActiveDrag,
    const RenderViewport& viewport, const Transform2d& surfaceFromCanvas,
    uint16_t transformOnlyMask) {
  if (isCarriedByDirtyPromotedRoot(entity, dirtyEntities) ||
      claimMaskedChildDrag(maskedChild, entity, singleActiveDrag, viewport, surfaceFromCanvas,
                           transformOnlyMask)) {
    return true;
  }
  if (isCancelled()) {
    return false;
  }
  // A shape drawn a second time elsewhere keeps the full render, which re-instantiates the copy.
  if (dirtyEntities.size() != 1u || maskedChild.has_value() ||
      DrawsCopyOf(document().registry(), entity)) {
    return false;
  }
  patchedChild = captureDirtyEntityInvalidations(dirtyEntities).front();
  if (!patchedChild->damageBoundsCanvas.has_value()) {
    patchedChild.reset();
    return false;
  }
  return true;
}

void CompositorController::restampPatchedChild(
    Registry& registry, const std::optional<DirtyEntityInvalidation>& patchedChild) {
  if (!patchedChild.has_value()) {
    return;
  }
  // The damage bounds were captured from the old instance transform; restamp it so the patch
  // draws the shape at its new position.
  registry.get<components::RenderingInstanceComponent>(patchedChild->entity)
      .worldFromEntityTransform = CurrentWorldFromEntity(registry, patchedChild->entity);
}

std::vector<CompositorController::DirtyEntityInvalidation>
CompositorController::dirtyInvalidationsForFrame(
    std::optional<DirtyEntityInvalidation> patchedChild,
    const std::vector<Entity>& unhandledDirtyEntities) const {
  // A patched child taken by the fast path leaves no unhandled dirty entity; its invalidation was
  // captured before the restamp, while the instance still held the old transform.
  if (patchedChild.has_value() && unhandledDirtyEntities.empty()) {
    return {std::move(*patchedChild)};
  }
  return captureDirtyEntityInvalidations(unhandledDirtyEntities);
}

std::optional<CompositorController::MaskedChildResolution>
CompositorController::resolveMaskedChildDrag(Registry& registry, Entity target,
                                             const RenderViewport& viewport,
                                             const Transform2d& surfaceFromCanvas,
                                             uint16_t transformOnlyMask) {
  CompositorLayer* owner = maskedChildDragOwner(registry, target);
  const auto* targetDirty = registry.try_get<components::DirtyFlagsComponent>(target);
  if (owner == nullptr || targetDirty == nullptr ||
      (targetDirty->flags & ~transformOnlyMask) != 0) {
    return std::nullopt;
  }
  // The instances still hold the previous frame's positions here, which is where the pieces are
  // drawn; the shift below is measured from them.
  if (!maskedChildDragPiecesCurrent(*owner, target, viewport, surfaceFromCanvas) &&
      !buildMaskedChildDragPieces(*owner, target, viewport, surfaceFromCanvas)) {
    return std::nullopt;
  }
  const MaskedChildDragPieces& pieces = *maskedChildDragPieces_;
  const auto& abs =
      components::LayoutSystem().getAbsoluteTransformComponent(EntityHandle(registry, target));
  const Transform2d canvasFromDocument =
      components::LayoutSystem().getCanvasFromDocumentTransform(registry);
  const Transform2d newWorldFromEntity =
      abs.worldFromEntity * (abs.worldIsCanvas ? canvasFromDocument : Transform2d());
  const Transform2d ownerBitmapFromTarget = newWorldFromEntity * pieces.ownerBitmapFromCanvas;
  // Only a translation of the drawn piece can stand in for re-rendering it.
  if (!SameLinearPartNear(ownerBitmapFromTarget, pieces.ownerBitmapFromTargetAtStamp)) {
    return std::nullopt;
  }
  return MaskedChildResolution{
      .owner = owner,
      .target = target,
      .newWorldFromEntity = newWorldFromEntity,
      .targetOffsetPx =
          ownerBitmapFromTarget.translation() - pieces.ownerBitmapFromTargetAtStamp.translation(),
  };
}

bool CompositorController::maskedChildDragPiecesCurrent(
    const CompositorLayer& owner, Entity target, const RenderViewport& viewport,
    const Transform2d& surfaceFromCanvas) const {
  return maskedChildDragPieces_.has_value() && maskedChildDragPieces_->owner == owner.entity() &&
         maskedChildDragPieces_->target == target &&
         maskedChildDragPieces_->ownerGeneration == owner.generation() &&
         maskedChildDragPieces_->canvasSize == BitmapDimensionsForViewport(viewport) &&
         SameTransformNear(maskedChildDragPieces_->surfaceFromCanvas, surfaceFromCanvas);
}

bool CompositorController::maskedChildOwnerHasMovingLayer(
    const std::optional<MaskedChildResolution>& resolution,
    std::span<const FastPathResolution> resolutions) const {
  return resolution.has_value() &&
         std::ranges::any_of(resolutions, [&](const FastPathResolution& moved) {
           return layerContainsEntity(*resolution->owner, moved.entity);
         });
}

CompositorController::MaskedChildOutcome CompositorController::applyMaskedChildDrag(
    Registry& registry, const std::optional<MaskedChildResolution>& resolution,
    const RenderViewport& viewport, const Transform2d& surfaceFromCanvas) {
  if (!resolution.has_value()) {
    return MaskedChildOutcome::None;
  }
  auto& instance = registry.get<components::RenderingInstanceComponent>(resolution->target);
  const Transform2d worldFromPreviousWorld =
      resolution->newWorldFromEntity * instance.worldFromEntityTransform.inverse();
  instance.worldFromEntityTransform = resolution->newWorldFromEntity;
  propagateFastPathDeltaToSubtree(registry, resolution->target, worldFromPreviousWorld);
  if (composeMaskedOwnerFromPieces(*resolution->owner, resolution->targetOffsetPx, viewport,
                                   surfaceFromCanvas)) {
    return MaskedChildOutcome::Composed;
  }
  // The instances are current, so the owner's normal raster later in this frame draws the child
  // at its new position. The rest of this drag keeps that full render rather than rebuilding
  // pieces that cannot be composed.
  maskedChildDragRefused_ = resolution->target;
  maskedChildDragPieces_.reset();
  resolution->owner->markDirty();
  return MaskedChildOutcome::Failed;
}

void CompositorController::finishMaskedChildDragFrame(MaskedChildOutcome outcome) {
  // A frame that does not rebuild the masked owner from its pieces ends the held drag's use of
  // them: the owner renders from its source again, which is the crisp settle after a release.
  if (outcome != MaskedChildOutcome::Composed) {
    settleMaskedChildDrag();
  }
}

void CompositorController::noteActiveDragPromote(Entity entity, InteractionHint interactionKind) {
  if (interactionKind == InteractionHint::ActiveDrag &&
      std::ranges::find(activeDragPromotesSinceFrame_, entity) ==
          activeDragPromotesSinceFrame_.end()) {
    activeDragPromotesSinceFrame_.push_back(entity);
  }
}

void CompositorController::noteRefusedPromotion(Entity entity, const PromoteResult& refusal,
                                                InteractionHint interactionKind) {
  // An owning-tiles drag keeps the entity inside its compositing ancestor's tile; remember it so
  // held frames can rebuild a masked ancestor's tile from cached pieces. Any other answer, and a
  // selection that follows the drag, ends that interaction.
  if (!refusal.owningTilesRequired() || interactionKind != InteractionHint::ActiveDrag) {
    endOwningTilesDragOf(entity);
  } else if (owningTilesDragTarget_ != entity) {
    endMaskedChildDrag();
    owningTilesDragTarget_ = entity;
  }
}

void CompositorController::endOwningTilesDragUnlessContinuedBy(Entity entity,
                                                               InteractionHint interactionKind) {
  // Some refusals return before the request is classified, so the drag must end here. A request
  // for the target ends it unless it is another active drag; a request for another entity ends it
  // only when that is an active drag, since a selection may be promoted alongside the drag.
  const bool forTarget = owningTilesDragTarget_ == entity;
  const bool activeDrag = interactionKind == InteractionHint::ActiveDrag;
  if (owningTilesDragTarget_ != entt::null && forTarget != activeDrag) {
    endMaskedChildDrag();
  }
}

bool CompositorController::activeDragPromotesContinueOwningTilesDrag() const {
  return owningTilesDragTarget_ != entt::null && activeDragPromotesSinceFrame_.size() == 1u &&
         activeDragPromotesSinceFrame_.front() == owningTilesDragTarget_;
}

void CompositorController::endOwningTilesDragOf(Entity entity) {
  if (owningTilesDragTarget_ == entity) {
    endMaskedChildDrag();
  }
}

void CompositorController::remapMaskedChildDrag(const std::unordered_map<Entity, Entity>& remap) {
  // A masked owner last rebuilt from drag pieces renders from the replaced source; the pieces and
  // the drag target belong to the old entity space.
  if (maskedChildDragPieces_.has_value() && maskedChildDragPieces_->composed) {
    if (const auto it = remap.find(maskedChildDragPieces_->owner); it != remap.end()) {
      if (CompositorLayer* owner = findLayer(it->second); owner != nullptr) {
        owner->markDirty();
      }
    }
  }
  maskedChildDragPieces_.reset();
  owningTilesDragTarget_ = entt::null;
  maskedChildDragRefused_ = entt::null;
}

size_t CompositorController::maskedChildDragPieceBytes() const {
  if (!maskedChildDragPieces_.has_value()) {
    return 0;
  }
  size_t bytes = 0;
  for (const auto* piece : {&maskedChildDragPieces_->below, &maskedChildDragPieces_->targetPiece,
                            &maskedChildDragPieces_->above}) {
    if (*piece != nullptr) {
      const Vector2i dims = (*piece)->dimensions();
      bytes += static_cast<size_t>(dims.x) * static_cast<size_t>(dims.y) * 4u;
    }
  }
  return bytes;
}

void CompositorController::propagateFastPathDeltaToSubtree(
    Registry& registry, Entity root, const Transform2d& worldFromPreviousWorld) {
  using TreeComponent = donner::components::TreeComponent;
  std::vector<Entity> stack;
  if (const auto* tree = registry.try_get<TreeComponent>(root)) {
    for (Entity child = tree->firstChild(); child != entt::null;
         child = registry.get<TreeComponent>(child).nextSibling()) {
      stack.push_back(child);
    }
  }
  while (!stack.empty()) {
    const Entity descendant = stack.back();
    stack.pop_back();

    if (auto* instance = registry.try_get<components::RenderingInstanceComponent>(descendant)) {
      // `worldFromEntity` maps entity-local points to world space. Since
      // only the root's local transform changed - by a world-space delta
      // (translation or affine) - every descendant's world transform
      // pre-multiplies by that same delta (root-from-descendant is
      // unchanged, world-from-root changes by the delta, so
      // world-from-descendant changes by it too).
      instance->worldFromEntityTransform =
          worldFromPreviousWorld * instance->worldFromEntityTransform;
      // Invalidate the cached absolute-transform so any later
      // `LayoutSystem::getAbsoluteTransformComponent` query recomputes
      // from the authoritative DOM instead of returning the pre-drag
      // cache. Without this, a subsequent fast-path frame rooted at a
      // descendant (e.g. user clicks inside the dragged group after
      // dropping it) would compute a delta against the stale cached
      // transform and pick the wrong branch.
      registry.remove<components::ComputedAbsoluteTransformComponent>(descendant);
    }

    if (const auto* dtree = registry.try_get<TreeComponent>(descendant)) {
      for (Entity grandchild = dtree->firstChild(); grandchild != entt::null;
           grandchild = registry.get<TreeComponent>(grandchild).nextSibling()) {
        stack.push_back(grandchild);
      }
    }
  }
}

FallbackReason CompositorController::detectFallbackReasons(
    Registry& registry, const components::RenderingInstanceComponent& instance) {
  FallbackReason reasons = FallbackReason::None;

  // Isolated layers (opacity < 1, isolation groups). Normal-blend root opacity
  // in (0, 1) is deferred onto `CompositorLayer::opacity()` and applied once at
  // composition time; other isolated groups composite against transparency
  // during offscreen rasterization. Constant opacity on a premultiplied raster
  // commutes with source-over, so this flag is informational; only a non-normal
  // blend mode (below) genuinely needs the live backdrop.
  if (instance.isolatedLayer) {
    reasons |= FallbackReason::IsolatedLayer;
  }

  // A non-normal mix-blend-mode reads the backdrop at blend time, which a
  // cached source-over blit cannot reproduce, so these layers must render
  // directly into the composed frame in paint order. The computed style can
  // be absent here: attribute mutation removes ComputedStyleComponent while
  // the RenderingInstanceComponent survives until the next prepare, and
  // promotion (and the reconcile inside renderFrame) runs before that
  // prepare. Fail closed in that window - claim the blend bit so an unknown
  // style direct-composes; refreshLayerMetadata re-derives the reasons from
  // the fresh style immediately after the prepare in the same frame.
  const auto* style = instance.styleHandle(registry).try_get<components::ComputedStyleComponent>();
  if (style == nullptr || !style->properties() ||
      style->properties()->mixBlendMode.get().value() != MixBlendMode::Normal) {
    reasons |= FallbackReason::BlendMode;
  }

  // Filter roots are tracked for promotion and diagnostics; the filter
  // itself renders into the layer's cached bitmap, so the bit does not
  // force direct compose.
  if (instance.resolvedFilter.has_value()) {
    reasons |= FallbackReason::Filter;
  }

  // Clip paths constrain the entire promoted subtree.
  if (instance.hasClipPath()) {
    reasons |= FallbackReason::ClipPath;
  }

  // Masks reference elements that may be outside the promoted subtree.
  if (instance.mask.has_value()) {
    reasons |= FallbackReason::Mask;
  }

  // Markers depend on the containing document context.
  if (instance.markerStart.has_value() || instance.markerMid.has_value() ||
      instance.markerEnd.has_value()) {
    reasons |= FallbackReason::Markers;
  }

  // Paint servers with resolved references (gradients/patterns) may reference external elements.
  if (std::holds_alternative<components::PaintResolvedReference>(instance.resolvedFill) ||
      std::holds_alternative<components::PaintResolvedReference>(instance.resolvedStroke)) {
    reasons |= FallbackReason::ExternalPaint;
  }

  return reasons;
}

}  // namespace donner::svg::compositor
