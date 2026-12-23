#pragma once
/// @file
/// Internal bridge exposing the root viewport attributes that the last prepared frame shows.

#include <functional>
#include <optional>

#include "donner/base/Box.h"
#include "donner/base/Vector2.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/style/StylePassScheduler.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg::internal {

/**
 * Return the `viewBox` of the document root as the last prepared frame shows it, including a SMIL
 * animation of the attribute and the document's current view. `SVGSVGElement::viewBox()` returns
 * the authored value instead.
 *
 * Code that places, crops or measures rendered output uses this value, because the document
 * transform includes both. Code that edits the document uses the authored value.
 *
 * @param document Document to read.
 * @return The presented viewBox, or `std::nullopt` when neither the root nor the view has one, or
 *   when it has a zero size, which disables rendering and establishes no coordinate system.
 */
std::optional<Box2d> PresentedRootViewBox(const SVGDocument& document);

/**
 * Return the `preserveAspectRatio` of the document root as the last prepared frame shows it,
 * including a SMIL animation of the attribute and the document's current view.
 *
 * @param document Document to read.
 */
PreserveAspectRatio PresentedRootPreserveAspectRatio(const SVGDocument& document);

/// Size of the document root as the last prepared frame shows it.
struct PresentedRootSizeResult {
  /// Size in CSS pixels, or `std::nullopt` unless `width` and `height` are both absolute and
  /// positive.
  std::optional<Vector2d> sizePx;
  /// Whether CSS declares `width` or `height`, which then override the attributes.
  bool declaredInCss = false;
};

/**
 * Return the size that `width` and `height` give the document root, including stylesheet rules and
 * SMIL animations. `SVGSVGElement::width()` and `height()` return the attribute values instead.
 * The size depends on the canvas size only through media queries.
 *
 * @param document Document to read.
 */
PresentedRootSizeResult PresentedRootSize(const SVGDocument& document);

/**
 * Prepare an animated document for its current time, so that the functions above and
 * `SVGDocument::canvasFromDocumentTransform()` describe the frame that the next draw shows.
 *
 * The next draw reuses the preparation. Does nothing when no pending change can move the root
 * viewport, for example without animation elements or when only artwork moved.
 *
 * @param document Document to prepare. The caller holds write access.
 * @param shouldCancel Optional cancellation callback polled during preparation.
 * @param scheduler Optional scheduler borrowed during document preparation.
 * @return False when cancellation stopped the work early.
 */
[[nodiscard]] bool PrepareAnimatedRootViewport(SVGDocument& document,
                                               const std::function<bool()>& shouldCancel,
                                               StylePassScheduler scheduler);

}  // namespace donner::svg::internal
