#pragma once
/// @file

#include <optional>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/svg/core/MaskUnits.h"

namespace donner::svg::components {

/**
 * Parameters for the \ref xml_mask element.
 *
 * Contains the mask bounds, which determines how large the canvas needs to be when applying the
 * filter, and mask configuration such as units for its parameters.
 */
struct MaskComponent {
  /// The x-coordinate of the mask, defaults to -10% (outside the element itself).
  std::optional<Lengthd> x;
  /// The y-coordinate of the mask, defaults to -10% (outside the element itself).
  std::optional<Lengthd> y;
  /// Width of the mask, defaults to 120% (outside of the element itself).
  std::optional<Lengthd> width;
  /// Height of the mask, defaults to 120% (outside of the element itself).
  std::optional<Lengthd> height;

  /// The parsed value of the "maskUnits" attribute, which defines the coordinate system for the
  /// `x`, `y`, `width`, and `height` attributes of the mask.
  MaskUnits maskUnits = MaskUnits::Default;

  /// The parsed value of the "maskContentUnits" attribute, which defines the coordinate system for
  /// the content of the mask.
  MaskContentUnits maskContentUnits = MaskContentUnits::Default;

  /// Returns true if the mask should use the default bounds.
  bool useAutoBounds() const {
    return !x.has_value() && !y.has_value() && !width.has_value() && !height.has_value();
  }
};

/**
 * Active SMIL animation overrides for a \ref xml_mask element's bounds and coordinate units.
 */
struct AnimatedMaskComponent {
  std::optional<Lengthd> x;                          ///< Animated `x` override, if active.
  std::optional<Lengthd> y;                          ///< Animated `y` override, if active.
  std::optional<Lengthd> width;                      ///< Animated `width` override, if active.
  std::optional<Lengthd> height;                     ///< Animated `height` override, if active.
  std::optional<MaskUnits> maskUnits;                ///< Animated `maskUnits`, if active.
  std::optional<MaskContentUnits> maskContentUnits;  ///< Animated `maskContentUnits`, if active.

  /// Overlay one optional animated length onto a destination optional length.
  static void overlay(std::optional<Lengthd>& dst, const std::optional<Lengthd>& src) {
    if (src) {
      dst = src;
    }
  }

  /// Return \p base overlaid with any active animated mask attributes.
  MaskComponent applyTo(MaskComponent base) const {
    overlay(base.x, x);
    overlay(base.y, y);
    overlay(base.width, width);
    overlay(base.height, height);
    base.maskUnits = maskUnits.value_or(base.maskUnits);
    base.maskContentUnits = maskContentUnits.value_or(base.maskContentUnits);
    return base;
  }
};

/**
 * Return the base \ref MaskComponent for \p entity overlaid with any active
 * \ref AnimatedMaskComponent values.
 */
inline std::optional<MaskComponent> PresentedMaskComponent(const Registry& registry,
                                                           Entity entity) {
  const auto* base = registry.try_get<MaskComponent>(entity);
  if (!base) {
    return std::nullopt;
  }
  MaskComponent result = *base;
  if (const auto* animated = registry.try_get<AnimatedMaskComponent>(entity)) {
    result = animated->applyTo(std::move(result));
  }
  return result;
}

}  // namespace donner::svg::components
