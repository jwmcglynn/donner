#pragma once
/// @file

#include <optional>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/svg/core/MarkerOrient.h"
#include "donner/svg/core/MarkerUnits.h"

namespace donner::svg::components {

/**
 * Stores the marker data for an SVG element.
 *
 * Lengths are stored unresolved (\ref Lengthd) so that percentage units - which resolve against the
 * viewport of the element referencing the marker - are computed at render time.
 * `markerWidth`/`refX` resolve against the viewport width (`Lengthd::Extent::X`) and
 * `markerHeight`/`refY` against the viewport height (`Lengthd::Extent::Y`).
 */
struct MarkerComponent {
  Lengthd markerWidth{3.0, Lengthd::Unit::None};   //!< Width of the marker viewport.
  Lengthd markerHeight{3.0, Lengthd::Unit::None};  //!< Height of the marker viewport.
  Lengthd refX{0.0, Lengthd::Unit::None};          //!< X coordinate for the reference point.
  Lengthd refY{0.0, Lengthd::Unit::None};          //!< Y coordinate for the reference point.

  MarkerOrient orient;  //!< Orientation of the marker.

  MarkerUnits markerUnits =
      MarkerUnits::Default;  //!< Coordinate system for marker attributes and contents.
};

/**
 * Active SMIL animation overrides for a \ref xml_marker element's viewport, reference point,
 * orientation, and unit attributes.
 */
struct AnimatedMarkerComponent {
  std::optional<Lengthd> markerWidth;      ///< Animated `markerWidth` override, if active.
  std::optional<Lengthd> markerHeight;     ///< Animated `markerHeight` override, if active.
  std::optional<Lengthd> refX;             ///< Animated `refX` override, if active.
  std::optional<Lengthd> refY;             ///< Animated `refY` override, if active.
  std::optional<MarkerOrient> orient;      ///< Animated `orient` override, if active.
  std::optional<MarkerUnits> markerUnits;  ///< Animated `markerUnits` override, if active.

  /// Return \p base overlaid with any active animated marker attributes.
  MarkerComponent applyTo(MarkerComponent base) const {
    base.markerWidth = markerWidth.value_or(base.markerWidth);
    base.markerHeight = markerHeight.value_or(base.markerHeight);
    base.refX = refX.value_or(base.refX);
    base.refY = refY.value_or(base.refY);
    base.orient = orient.value_or(base.orient);
    base.markerUnits = markerUnits.value_or(base.markerUnits);
    return base;
  }
};

/**
 * Return the base \ref MarkerComponent for \p entity overlaid with any active
 * \ref AnimatedMarkerComponent values.
 */
inline std::optional<MarkerComponent> PresentedMarkerComponent(const Registry& registry,
                                                               Entity entity) {
  const auto* base = registry.try_get<MarkerComponent>(entity);
  if (!base) {
    return std::nullopt;
  }
  MarkerComponent result = *base;
  if (const auto* animated = registry.try_get<AnimatedMarkerComponent>(entity)) {
    result = animated->applyTo(std::move(result));
  }
  return result;
}

}  // namespace donner::svg::components
