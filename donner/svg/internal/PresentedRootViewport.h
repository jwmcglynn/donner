#pragma once
/// @file
/// Internal bridge exposing the root viewport attributes that the last prepared frame shows.

#include <optional>

#include "donner/base/Box.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg::internal {

/**
 * Return the `viewBox` of the document root as the last prepared frame shows it, including a SMIL
 * animation of the attribute. `SVGSVGElement::viewBox()` returns the authored value instead.
 *
 * Code that places, crops or measures rendered output uses this value, because the document
 * transform includes the animation. Code that edits the document uses the authored value.
 *
 * @param document Document to read.
 * @return The presented viewBox, or `std::nullopt` when the root has none.
 */
std::optional<Box2d> PresentedRootViewBox(const SVGDocument& document);

/**
 * Return the `preserveAspectRatio` of the document root as the last prepared frame shows it,
 * including a SMIL animation of the attribute.
 *
 * @param document Document to read.
 */
PreserveAspectRatio PresentedRootPreserveAspectRatio(const SVGDocument& document);

}  // namespace donner::svg::internal
