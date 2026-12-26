/// @file
/// CompositorController snapshot queries, thumbnail generation, structural entity remapping,
/// and layer reset/policy controls.

#include "donner/svg/compositor/CompositorController.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/compositor/CompositorControllerInternal.h"
#include "donner/svg/renderer/PixelFormatUtils.h"
#include "donner/svg/renderer/RendererUtils.h"

namespace donner::svg::compositor {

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

}  // namespace donner::svg::compositor
