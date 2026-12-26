/// @file
/// CompositorController dirty-flag invalidation, damage bounds, layer reconciliation,
/// masked-child drag handling, and fallback-reason classification.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/compositor/CompositorControllerInternal.h"
#include "donner/svg/compositor/ComputedLayerAssignmentComponent.h"
#include "donner/svg/compositor/DrawnContent.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/common/RenderingInstanceView.h"

namespace donner::svg::compositor {

namespace {

size_t FindSegmentIndexForEntity(Registry& registry, const std::vector<CompositorLayer>& layers,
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
    const int layerFirstDrawOrder =
        registry.get<components::RenderingInstanceComponent>(layerFirst).drawOrder;
    if (entityDrawOrder < layerFirstDrawOrder) {
      return i;
    }
  }
  return layers.size();
}

}  // namespace

size_t CompositorController::findSegmentForEntity(Entity entity) const {
  return FindSegmentIndexForEntity(document().registry(), layers_, entity);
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

void PushTreeChildren(Registry& registry, Entity entity, std::vector<Entity>& stack) {
  using TreeComponent = donner::components::TreeComponent;
  const auto* tree = registry.try_get<TreeComponent>(entity);
  if (tree == nullptr) {
    return;
  }
  for (Entity child = tree->firstChild(); child != entt::null;
       child = registry.get<TreeComponent>(child).nextSibling()) {
    stack.push_back(child);
  }
}

void MarkStaticSegmentForEntity(Registry& registry, const std::vector<CompositorLayer>& layers,
                                Entity entity, std::vector<bool>& staticSegmentDirty) {
  if (!registry.all_of<components::RenderingInstanceComponent>(entity)) {
    return;
  }
  const size_t segIdx = FindSegmentIndexForEntity(registry, layers, entity);
  if (segIdx < staticSegmentDirty.size()) {
    staticSegmentDirty[segIdx] = true;
  }
}

void DropUnassignedLayers(Registry& registry, std::vector<CompositorLayer>& layers) {
  const auto removeIt =
      std::remove_if(layers.begin(), layers.end(), [&registry](const CompositorLayer& layer) {
        if (!registry.valid(layer.entity())) {
          return true;
        }
        const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(layer.entity());
        return assignment == nullptr || assignment->layerId == 0;
      });
  if (removeIt != layers.end()) {
    layers.erase(removeIt, layers.end());
  }
}

void SortLayersByDrawOrder(Registry& registry, std::vector<CompositorLayer>& layers) {
  std::stable_sort(layers.begin(), layers.end(),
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

bool HasNonNormalOrUnknownBlendMode(Registry& registry,
                                    const components::RenderingInstanceComponent& instance) {
  const auto* style = instance.styleHandle(registry).try_get<components::ComputedStyleComponent>();
  return style == nullptr || !style->properties() ||
         style->properties()->mixBlendMode.get().value() != MixBlendMode::Normal;
}

bool HasExternalPaintReference(const components::RenderingInstanceComponent& instance) {
  return std::holds_alternative<components::PaintResolvedReference>(instance.resolvedFill) ||
         std::holds_alternative<components::PaintResolvedReference>(instance.resolvedStroke);
}

}  // namespace

void CompositorController::cascadeTransformDirtyToDescendantSegments(
    const std::vector<Entity>& transformDirtyEntities) {
  Registry& registry = document().registry();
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
    MarkStaticSegmentForEntity(registry, layers_, entity, staticSegmentDirty_);
    std::vector<Entity> stack;
    PushTreeChildren(registry, entity, stack);
    while (!stack.empty()) {
      const Entity descendant = stack.back();
      stack.pop_back();
      const auto* assignment = registry.try_get<ComputedLayerAssignmentComponent>(descendant);
      if (assignment != nullptr && assignment->layerId != 0) {
        continue;  // sub-layer: handled by its own canvasFromBitmap.
      }
      MarkStaticSegmentForEntity(registry, layers_, descendant, staticSegmentDirty_);
      PushTreeChildren(registry, descendant, stack);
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
  DropUnassignedLayers(registry, layers_);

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
  SortLayersByDrawOrder(registry, layers_);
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

namespace {

bool HasSettledPaintLinearChange(Registry& registry, Entity entity) {
  const auto* dirty = registry.try_get<components::DirtyFlagsComponent>(entity);
  return dirty != nullptr && (dirty->flags & components::DirtyFlagsComponent::Paint) != 0 &&
         !SameLinearPartNear(
             CurrentWorldFromEntity(registry, entity),
             registry.get<components::RenderingInstanceComponent>(entity).worldFromEntityTransform);
}

}  // namespace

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
      DrawsCopyOf(document().registry(), entity) ||
      HasSettledPaintLinearChange(document().registry(), entity)) {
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
  if (HasNonNormalOrUnknownBlendMode(registry, instance)) {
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
  if (HasExternalPaintReference(instance)) {
    reasons |= FallbackReason::ExternalPaint;
  }

  return reasons;
}

}  // namespace donner::svg::compositor
