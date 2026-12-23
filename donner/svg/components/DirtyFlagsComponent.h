#pragma once
/// @file

#include <cstdint>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "donner/base/EcsRegistry_fwd.h"
#include "donner/base/RcString.h"

namespace donner {
class ParseWarningSink;
namespace svg {
class StylePassScheduler;
}
}  // namespace donner

namespace donner::svg::components {

/**
 * Tracks which computed properties are stale and need recomputation after a DOM mutation.
 *
 * Attached to entities that have been mutated since the last render. Systems check these flags
 * during `createComputedComponents()` to skip clean entities and only recompute what changed.
 *
 * @ingroup ecs_components
 */
struct DirtyFlagsComponent {
  /// Individual dirty flags for each computation stage.
  enum Flags : uint16_t {
    None = 0,
    Style = 1 << 0,           //!< ComputedStyleComponent needs recomputation.
    Layout = 1 << 1,          //!< ComputedSizedElementComponent / viewBox needs recomputation.
    Transform = 1 << 2,       //!< ComputedLocalTransformComponent needs recomputation.
    WorldTransform = 1 << 3,  //!< ComputedAbsoluteTransformComponent needs recomputation.
    Shape = 1 << 4,           //!< ComputedPathComponent needs recomputation.
    Paint = 1 << 5,           //!< ResolvedPaintServer (fill/stroke) needs re-resolution.
    Filter = 1 << 6,          //!< Filter effect chain needs re-resolution.
    RenderInstance = 1 << 7,  //!< RenderingInstanceComponent needs update.
    ShadowTree = 1 << 8,      //!< Shadow tree needs re-instantiation.
    TextGeometry = 1 << 9,    //!< ComputedTextGeometryComponent needs recomputation.
    /// Only compositing properties changed (`opacity`): the style is recomputed and the render
    /// instance rebuilt, but no geometry, paint, filter or shadow-tree input changed. Always set
    /// together with \ref Style.
    Compositing = 1 << 10,
    /// Content this element draws from another element through a reference (an `feImage`
    /// fragment, a paint server's `<pattern>` content or gradient stops, or the content of its
    /// clip path or mask) changed. None of this element's own computed inputs changed, so its
    /// computed components are kept and only its drawing is redone.
    ReferencedContent = 1 << 11,

    /// Old style order is recorded and the live renderer can verify the narrowed style.
    NarrowedStyle = 1 << 12,

    /**
     * Only the pixels of the frame bound to this `foreignObject` element changed: a frame was
     * bound, replaced or cleared. No style, layout, geometry or render-tree input changed, so
     * render-tree preparation does no work for the flag and a preparation for a hit test or a
     * bounds query leaves it in place.
     *
     * Reference invalidation, run by the drawing preparation
     * (RendererUtils::prepareDocumentForRendering) and by a compositor before it reads the dirty
     * set, moves the flag onto what draws the element: its `<use>` copies in paint order keep the
     * flag, an element that draws it through mask, clip path, pattern, marker or `feImage` content
     * is marked as redrawing referenced content, and the flag is dropped from entities without a
     * render instance, such as an element inside `<defs>`.
     *
     * Content-changed set: the entities carrying this flag are the instances whose drawn content
     * changed since the last draw. Single consumer: the first drawing preparation consumes the
     * flag. A host that draws the document twice per binding, for example a screenshot through
     * `Renderer::draw` before a compositor frame, leaves the second renderer without the change;
     * a compositor must be the only renderer that draws the document between bindings.
     */
    ContentFrame = 1 << 13,

    /// Compound flag: style change that may affect paint, filter, and render instance.
    StyleCascade = Style | Paint | Filter | RenderInstance,
    /// Compound flag: layout change that affects transforms and render instance.
    LayoutCascade = Layout | Transform | WorldTransform | RenderInstance,
    /// Every input flag: what an edit that may change anything marks. It leaves out
    /// \ref ContentFrame, which records changed host pixels rather than a changed input, and which
    /// only drawing consumes.
    All = 0xFFFF & ~ContentFrame,
  };

  uint16_t flags = Flags::None;     //!< Bitfield of dirty flags.
  uint32_t narrowedStyleOrder = 0;  //!< Old nonlocal style inputs, valid with NarrowedStyle.

  /// Mark additional flags as dirty.
  void mark(uint16_t f) { flags |= f; }

  /// Test whether any of the given flags are set.
  bool test(uint16_t f) const { return (flags & f) != 0; }

  /// Clear specific flags.
  void clear(uint16_t f) { flags &= ~f; }

  /// Clear all flags.
  void clearAll() { flags = Flags::None; }
};

/**
 * Global invalidation state, stored in the registry context via `Registry::ctx()`.
 *
 * Tracks whether a full render tree rebuild is required (e.g., after `setTime()` or
 * `setCanvasSize()`), separate from per-entity dirty flags.
 */
struct RenderTreeState {
  /// Request a whole-document restyle and invalidate every pre-render query preparation cohort.
  void requestFullStyleRecompute() {
    needsFullStyleRecompute = true;
    preRenderStylesCurrent = false;
    preRenderLayoutCurrent = false;
    preRenderGeometryCurrent = false;
    preRenderTextGeometryCurrent = false;
  }

  /// A successful render preparation populated every cohort public synchronous queries consume.
  void markPreRenderQueriesCurrent() {
    preRenderStylesCurrent = true;
    preRenderLayoutCurrent = true;
    preRenderGeometryCurrent = true;
    preRenderTextGeometryCurrent = true;
  }

  /// True if the render tree needs a full rebuild (structure changed, canvas resized, etc.).
  bool needsFullRebuild = true;

  /// True if styles must be recomputed for the whole tree because selector dependencies may be
  /// non-local (for example class/id/attribute changes or tree mutations).
  bool needsFullStyleRecompute = true;

  /// True when a non-rendering public query already refreshed computed styles for the current
  /// mutation generation. Render dirtiness remains pending until a drawing preparation consumes it.
  bool preRenderStylesCurrent = true;

  /// True when cached size, viewBox, local-transform and absolute-transform layout is current for
  /// public pre-render queries in this mutation generation.
  bool preRenderLayoutCurrent = true;

  /// True when public geometry queries prepared shape paths for the current pre-render styles.
  bool preRenderGeometryCurrent = false;

  /// True when stale text-query geometry was retired for the current pre-render styles.
  bool preRenderTextGeometryCurrent = false;

  /// True if the render tree has been built at least once.
  bool hasBeenBuilt = false;

  /// Element `id` values added, removed, or renamed since the last compositor frame that consumed
  /// them. Each `setId` records both the previous and new non-empty ids, so a compositor can
  /// invalidate only the elements whose fragment reference names a changed id instead of
  /// rebuilding the whole composition. One compositor consumes this set; a second compositor on
  /// the same document would miss the edit. The parser clears it on the document it returns: the
  /// ids it assigned are part of the document, not edits of it.
  std::unordered_set<RcString> changedIds;

  /// Elements whose `id` changed since the last compositor frame that consumed them. Kept
  /// alongside \ref changedIds so a rendered element whose own `#id` selector changed is still
  /// redrawn without invalidating unrelated tiles or layers.
  std::unordered_set<Entity> changedIdEntities;

  /// Returns true if any element `id` changed since the last compositor frame consumed them.
  bool hasChangedIds() const { return !changedIds.empty() || !changedIdEntities.empty(); }

  /// True if only the rendering instances must be rebuilt from the current computed components,
  /// for example after the context paint an external `<use>` supplies changes.
  bool needsInstanceRebuild = false;

  /// True when an already-built render tree absorbed dirty flags or rebuild flags during a
  /// non-drawing query preparation (such as hit testing) and no drawing preparation has consumed
  /// the prepared state yet.
  bool hasUnrenderedChanges = false;

  /// True when a non-drawing preparation absorbed a full render-tree rebuild or style recompute,
  /// so cached compositor layers and segments must be fully invalidated on the next draw.
  bool unrenderedNeedsFullRebuild = false;

  /// Entities and accumulated dirty flags absorbed by a non-drawing preparation before a drawing
  /// preparation or compositor frame consumed them.
  std::unordered_map<Entity, uint16_t> unrenderedDirtyFlags;

  /// Document time whose animated image frames a preparation ahead of the draw already decoded.
  /// The drawing preparation at that time reuses them, so both share one decode budget.
  std::optional<double> imagesAdvancedAheadOfDraw;

  /// Entities whose \ref DirtyFlagsComponent::ContentFrame mark a preparation ahead of the draw
  /// already carried to the elements that draw them. Those hosts are pending in
  /// \ref unrenderedDirtyFlags or \ref unrenderedNeedsFullRebuild until the draw.
  std::unordered_set<Entity> carriedContentFrames;

  /**
   * When false, every dirty frame takes the full rebuild path (shadow-tree teardown and whole
   * document recomputation) even if its dirty set qualifies for a retained update. Lets tests
   * and diagnostics compare a retained update against the full rebuild of the same state.
   */
  bool retainedUpdatesEnabled = true;

  /// Observed render-tree preparation work, for tests and diagnostics.
  struct Counters {
    uint64_t fullRebuilds = 0;         //!< Prepares that tore down and recomputed everything.
    uint64_t retainedUpdates = 0;      //!< Prepares that kept the computed components.
    uint64_t shadowTreeTeardowns = 0;  //!< Shadow-tree hosts torn down by full rebuilds.
    /// External `<use>` instances re-attached in place, after a retarget or a geometry change.
    uint64_t retargetedUses = 0;
    /// Times reference invalidation rebuilt its map from elements to the `<use>` copies that a
    /// clip path or mask can draw.
    uint64_t useCopyRelationBuilds = 0;
    /// Prepares that rebuilt the rendering instances, whether or not they recomputed components.
    uint64_t instanceRebuilds = 0;
    /// Prepares that found only \ref DirtyFlagsComponent::ContentFrame changes and kept the
    /// render tree as it was.
    uint64_t contentFrameOnlyPrepares = 0;
  };

  /// Preparation counters for this document.
  Counters counters;

  /// Checks whether the most recent style pass refused its allocation or work budget.
  using StylePassRefused = bool (*)(const Registry&);
  /// The two style passes and shadow preparation of a rebuilt frame.
  using ComputeFrameStyles = bool (*)(Registry&, ParseWarningSink&, StylePassScheduler,
                                      StylePassRefused);
  /// An edited frame can stage its diagnostics until both selective passes finish.
  bool (*computeEditedFrameStyles)(Registry&, ParseWarningSink&, StylePassScheduler,
                                   ComputeFrameStyles) = nullptr;
  /// Installed by live style edits that can use the retained renderer.
  bool (*applyLiveStyleUpdate)(Registry&, ParseWarningSink&, StylePassScheduler) = nullptr;
  /// Clears the live style occurrence index on shadow publication or removal.
  void (*invalidateStyleOccurrences)(Registry&) = nullptr;
};

/**
 * Apply the live style portion of a retained update. Live DOM edits install this callback.
 * @param registry Document registry.
 * @param warningSink Destination for accepted diagnostics.
 * @param scheduler Scheduler available to the style pass.
 * @return False if the frame requires the full render-tree rebuild.
 */
[[nodiscard]] bool ApplyLiveStyleUpdate(Registry& registry, ParseWarningSink& warningSink,
                                        StylePassScheduler scheduler);

}  // namespace donner::svg::components
