#pragma once
/// @file
/// Invalidation of elements that draw another element through a reference.

#include <cstddef>
#include <unordered_set>

#include "donner/base/EcsRegistry.h"
#include "donner/base/RcString.h"

namespace donner::svg::components {

/**
 * Optional per-document work budget and telemetry for clip/mask reference invalidation.
 *
 * When absent from `registry.ctx()`, \ref InvalidateReferenceDependents enforces
 * \ref kDefaultMaximumClipAndMaskWork. Tests may emplace this struct on `registry.ctx()` to lower
 * the limit or inspect deduplicated resolution/record counts and broad-fallback activation.
 */
struct ReferenceInvalidationBudget {
  /// Default maximum combined reference resolutions and host-record appends per invalidation pass.
  static constexpr std::size_t kDefaultMaximumClipAndMaskWork = 256 * 1024;

  /// Maximum combined reference resolutions and host-record appends before broad fallback.
  std::size_t maximumClipAndMaskWork = kDefaultMaximumClipAndMaskWork;
  /// Number of `Reference::resolve()` calls performed during the last clip/mask scan.
  std::size_t lastResolutions = 0;
  /// Number of unique `(target, host)` records appended during the last clip/mask scan.
  std::size_t lastHostRecords = 0;
  /// True when the last clip/mask scan exceeded \ref maximumClipAndMaskWork and fell back to broad
  /// invalidation.
  bool lastFallbackTriggered = false;
};

/**
 * Mark the elements that draw a changed element through a reference, so the next frame redraws
 * them as well as the changed element:
 * - The text root of a `<textPath>` whose path changed drops its layout, see \ref
 *   InvalidateTextLayout.
 * - An element whose filter, or one `url()` stage of its filter list, draws a changed element or a
 *   changed descendant of it through an `<feImage>` fragment reference is marked \ref
 *   DirtyFlagsComponent::ReferencedContent, which redraws it without recomputing its own
 *   components. Filters that take their primitives from such a filter through `href` count too.
 * - An element clipped or masked by a `<clipPath>` or `<mask>` whose content draws a changed
 *   element is marked \ref DirtyFlagsComponent::ReferencedContent as well. The content draws it
 *   when it holds the element, or a `<use>` that copies the element or an ancestor of it, directly
 *   or through a chain of `<use>` copies. A clip path or mask also draws what it clips or masks its
 *   own content by, through `clip-path` and `mask`.
 * - An element (including `<text>` / `<tspan>` spans and `<marker>` / `<use>` shadow instances)
 *   painting its fill or stroke with a `<pattern>`, `<linearGradient>`, or `<radialGradient>` whose
 *   content, stops, or `href`-inherited paint server changed is marked \ref
 *   DirtyFlagsComponent::ReferencedContent.
 *
 * A marked element is itself a change for the `feImage`, `<use>`, clip path, mask, and paint-server
 * references.
 *
 * A change is a \ref DirtyFlagsComponent left by a DOM edit. A text path is relaid out for a
 * change that can move its path: a shape, layout or transform write on the path, or any restyle
 * that reaches the path other than a compositing one, including one from an ancestor. An
 * ancestor's transform and compositing changes do not count. A `<use>` copy is placed by the
 * `<use>`, so an element moved only by its ancestor's transform does not change a copy of it. Only
 * the referencing elements are marked, so a renderer that redraws by dirty element (such as the
 * compositor) redraws just them. The walk reaches each element once, so its cost stays linear in
 * the elements and references it reaches, and reference cycles end it. The map from elements to
 * the `<use>` copies a clip path, mask or pattern can draw is built only once the walk reaches an
 * element with an `id`, and is kept across frames until the document is rebuilt as a whole. Call
 * this before the dirty set is read, each frame; it does nothing when nothing is dirty. It also
 * moves \ref DirtyFlagsComponent::ContentFrame marks onto what draws the marked elements: the
 * `<use>` copies in paint order keep the mark, an element that draws one through mask, clip path,
 * pattern, marker or `feImage` content is marked as redrawing referenced content, and a mark on an
 * entity without a render instance is dropped.
 *
 * @param registry Document registry.
 */
void InvalidateReferenceDependents(Registry& registry);

/// Whether any entity in \p registry carries \ref DirtyFlagsComponent::ContentFrame.
/// @param registry Document registry.
bool HasContentFrameMarks(const Registry& registry);

/**
 * Mark the elements whose same-document fragment reference names any id in \p changedIds, so the
 * next frame redraws only those elements (and any elements that draw them through references, once
 * \ref InvalidateReferenceDependents runs).
 *
 * Covers `fill` and `stroke` paint servers (including gradient/pattern `href` inheritance),
 * `<use>`, `clip-path`, `mask`, `filter` (including filter `href` inheritance), `marker-start`,
 * `marker-mid`, `marker-end`, `<textPath>`, and `<feImage>`, whether or not the reference resolved
 * before the edit.
 *
 * @param registry Document registry.
 * @param changedIds Non-empty element ids added, removed, or renamed.
 */
void InvalidateIdRetargetedReferences(Registry& registry,
                                      const std::unordered_set<RcString>& changedIds);

}  // namespace donner::svg::components
