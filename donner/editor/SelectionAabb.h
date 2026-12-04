#pragma once
/// @file

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "donner/base/Box.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGUseElement.h"

namespace donner::editor {

/// Collect every renderable \ref donner::svg::SVGGeometryElement "svg::SVGGeometryElement" in @p
/// root's subtree (including @p root itself if it is geometry). Skips container subtrees that are
/// not part of the visual tree - \c defs, \c clipPath, \c mask, \c filter, \c pattern, gradients,
/// \c symbol, \c marker, \c style.
///
/// Used by the editor to expand a group selection ("I picked this
/// `<g filter>`") into the set of leaves whose outlines + world bounds
/// should drive selection chrome.
[[nodiscard]] std::vector<svg::SVGGeometryElement> CollectRenderableGeometry(
    const svg::SVGElement& root);

/// Collect every renderable `<text>` root in @p root's subtree (including
/// @p root itself if it is one). Skips the same non-rendered containers as
/// \ref CollectRenderableGeometry and does not descend into text content -
/// tspans contribute chrome through their text root.
[[nodiscard]] std::vector<svg::SVGTextElement> CollectRenderableTextRoots(
    const svg::SVGElement& root);

/// Collect every renderable `<image>` element in @p root's subtree (including @p root itself if it
/// is one). Skips the same non-rendered containers as \ref CollectRenderableGeometry.
[[nodiscard]] std::vector<svg::SVGImageElement> CollectRenderableImages(
    const svg::SVGElement& root);

/// Collect document-space bounds for use instances in the authored subtree.
[[nodiscard]] std::vector<Box2d> CollectRenderableUseBounds(const svg::SVGElement& root);

/// Entity-local layout rectangle of @p image, or nullopt when display:none, singular, or empty.
[[nodiscard]] std::optional<Box2d> ImageLocalFrameBounds(const svg::SVGImageElement& image);

/// Document-space AABB of @p image's layout rectangle, or nullopt when display:none or empty.
[[nodiscard]] std::optional<Box2d> ImageWorldFrameBounds(const svg::SVGImageElement& image);

/// Document-space AABB of @p geometry including its rendered stroke extent.
/// Returns the path geometry bounds when the computed stroke is `none` or has
/// zero width. Stroke caps, joins, transforms, and non-scaling-stroke are
/// reflected in the expanded result.
[[nodiscard]] std::optional<Box2d> GeometryWorldFrameBounds(
    const svg::SVGGeometryElement& geometry);

/// Document-space AABB of @p text's laid-out glyph ink, or nullopt when the
/// text has no ink (empty content or unlaid-out text). The text-local ink
/// box is mapped corner-by-corner through the element's transform, so a
/// rotated text still produces a covering axis-aligned box.
[[nodiscard]] std::optional<Box2d> TextWorldInkBounds(const svg::SVGTextElement& text);

/// Text-local frame rect authored by the text tool: the
/// `data-donner-text-box-x`/`-y`/`-width`/`-height` region. Legacy boxes
/// without an explicit frame origin are anchored one font-size above the
/// text's `x`/`y` origin. Nullopt for point text.
[[nodiscard]] std::optional<Box2d> AuthoredTextBoxLocal(const svg::SVGTextElement& text);

/// Text frame currently rendered for one focused-use occurrence, preserving an authored editor
/// box and expanding it by the occurrence's resolved stroke ink.
[[nodiscard]] std::optional<Box2d> TextOccurrenceFrameLocal(
    const svg::SVGTextElement& text,
    const svg::DonnerController::TextOccurrenceGeometry& occurrence,
    const Transform2d& documentFromText);

/// Document-space frame of @p text: the authored text box when present (the
/// region the user dragged out), otherwise the full laid-out object bounds of
/// a point-text span. Visible stroke extent is included. This is the rect that
/// selection chrome and transform handles anchor to.
[[nodiscard]] std::optional<Box2d> TextWorldFrameBounds(const svg::SVGTextElement& text);

/// Snapshot world-space bounds for every selected element that has
/// renderable content. Elements that are themselves geometry contribute
/// their stroke-aware bounds; `<text>` roots contribute their full frame;
/// group-like elements contribute the union of their renderable
/// descendants. Elements with no renderable content produce no entry.
///
/// @param selection Current selection handles.
/// @return Document-space AABBs in selection order (one per selected
///   element that has geometry).
[[nodiscard]] std::vector<Box2d> SnapshotSelectionWorldBounds(
    std::span<const svg::SVGElement> selection);

/// Snapshot selection bounds after applying an affine mapping to the underlying leaf geometry.
/// Unlike transforming an existing AABB, this preserves cancellation between source and instance
/// rotations or skews before taking the final document-space envelope.
[[nodiscard]] std::vector<Box2d> SnapshotSelectionWorldBoundsTransformed(
    std::span<const svg::SVGElement> selection, const Transform2d& documentFromSourceDocument);

/// Snapshot selected leaf geometry using one `<use>` occurrence's resolved text layout.
[[nodiscard]] std::vector<Box2d> SnapshotSelectionWorldBoundsForUse(
    std::span<const svg::SVGElement> selection, svg::SVGGraphicsElement use,
    const Transform2d& documentFromSourceDocument);

/// Capture a hit inside a use instance, using only that source element's rendered geometry.
[[nodiscard]] Path SnapshotXrayOutlineForOccurrence(svg::SVGGraphicsElement use,
                                                    const svg::SVGElement& selected,
                                                    const Transform2d& documentFromSourceDocument);

/// Capture the actual document-space geometry silhouette of a rendered `<use>` occurrence.
/// Falls back to occurrence bounds when the instance contains no path geometry.
[[nodiscard]] Path SnapshotXrayOutlineForUse(svg::SVGUseElement use);

/// Capture owning geometry for predicting a group's painted bounds under a positive,
/// document-axis scale and translation, without mutating the document. Host-space strokes
/// are expanded after the proposed transform; other painted bounds scale with the geometry.
/// @param root Group whose current renderable descendants form the baseline.
/// @param includeOrdinaryBounds Also retain ordinary fill/stroke bounds for a pending affine edit.
/// @return An evaluator independent of later DOM mutations.
[[nodiscard]] std::function<std::optional<Box2d>(const Transform2d&)>
CaptureSelectionBoundsAfterAxisScale(const svg::SVGElement& root,
                                     bool includeOrdinaryBounds = false);

/// Snapshot world-space bounds for renderable content (geometry and text)
/// painted after a single selected element. This is a conservative occlusion hint for the
/// async-safe re-drag path: if the click falls inside one of these bounds,
/// the editor should wait for the normal hit-test path instead of assuming
/// the selected element owns the click.
///
/// Multi-selection produces no occlusion hints because the fast re-drag
/// path is single-selection only.
///
/// @param selection Current selection handles.
/// @return Document-space AABBs for later-painted renderable geometry.
[[nodiscard]] std::vector<Box2d> SnapshotSelectionOccludingWorldBounds(
    std::span<const svg::SVGElement> selection);

/// Pending/displayed selection AABBs tracked across document-version changes.
struct SelectionBoundsCache {
  std::vector<svg::SVGElement> lastSelection;  //!< Selection used to compute the cached bounds.
  std::vector<Box2d>
      pendingBoundsDoc;  //!< Document-space selection bounds waiting for presentation.
  std::vector<Box2d>
      pendingOccludingBoundsDoc;     //!< Document-space bounds used for pending overlay occlusion.
  std::uint64_t pendingVersion = 0;  //!< Document frame version associated with the pending bounds.
  std::vector<Box2d> displayedBoundsDoc;  //!< Selection bounds associated with the displayed frame.
  std::vector<Box2d>
      displayedOccludingBoundsDoc;  //!< Occluding bounds associated with the displayed frame.
  std::uint64_t lastRefreshVersion =
      std::numeric_limits<std::uint64_t>::max();  //!< Document frame version of the most recent
                                                  //!< bounds refresh.
};

/// Capture the bounds of the leaves within a scope that are outside the moving selection.
std::optional<Box2d> SnapshotStationaryScopeBounds(const svg::SVGElement& scope,
                                                   std::span<const svg::SVGElement> moving);

/// Stationary scope bounds in active-then-shared focused-use occurrence order.
std::vector<std::optional<Box2d>> SnapshotStationaryScopeBoundsForUse(
    const svg::SVGElement& scope, std::span<const svg::SVGElement> moving,
    const svg::SVGGraphicsElement& use);

/// Promote pending bounds when the corresponding document bitmap is visible.
void PromoteSelectionBoundsIfReady(SelectionBoundsCache& cache, std::uint64_t displayedDocVersion);

/// Refresh the cache from the current selection and document version.
void RefreshSelectionBoundsCache(SelectionBoundsCache& cache,
                                 std::span<const svg::SVGElement> selection,
                                 std::uint64_t currentDocVersion,
                                 std::uint64_t displayedDocVersion);

}  // namespace donner::editor
