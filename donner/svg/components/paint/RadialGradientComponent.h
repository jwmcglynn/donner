#pragma once
/// @file

#include <optional>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"

namespace donner::svg::components {

/**
 * Parameters for a \ref xml_radialGradient element. Defines a circle ( \ref cx, \ref cy, \ref r)
 * and a focus circle ( \ref fx, \ref fy, \ref fr) for the gradient.
 */
struct RadialGradientComponent {
  /// The x-coordinate of the gradient center. If not specified, defaults to 50%.
  std::optional<Lengthd> cx;
  /// The y-coordinate of the gradient center. If not specified, defaults to 50%.
  std::optional<Lengthd> cy;
  /// The radius of the gradient. If not specified, defaults to 50%.
  std::optional<Lengthd> r;

  /// The x-coordinate of the gradient focus point. If not specified, defaults to \ref cx.
  std::optional<Lengthd> fx;
  /// The y-coordinate of the gradient focus point. If not specified, defaults to \ref cy.
  std::optional<Lengthd> fy;
  /// The radius of the gradient focus point. If not specified, defaults to 0%.
  std::optional<Lengthd> fr;

  /**
   * Create a \ref ComputedRadialGradientComponent on the current entity, and inherit unset
   * attributes from entity \p base.
   *
   * @param handle Current entity to modify.
   * @param base The entity to inherit unset attributes from.
   */
  void inheritAttributes(EntityHandle handle, EntityHandle base);
};

/**
 * Active SMIL animation overrides for a \ref xml_radialGradient element's circle geometry.
 */
struct AnimatedRadialGradientComponent {
  std::optional<Lengthd> cx;  ///< Animated `cx` override, if active.
  std::optional<Lengthd> cy;  ///< Animated `cy` override, if active.
  std::optional<Lengthd> r;   ///< Animated `r` override, if active.
  std::optional<Lengthd> fx;  ///< Animated `fx` override, if active.
  std::optional<Lengthd> fy;  ///< Animated `fy` override, if active.
  std::optional<Lengthd> fr;  ///< Animated `fr` override, if active.

  /// Overlay one optional animated length onto a destination optional length.
  static void overlay(std::optional<Lengthd>& dst, const std::optional<Lengthd>& src) {
    if (src) {
      dst = src;
    }
  }

  /// Return \p base overlaid with any active animated radial coordinates.
  RadialGradientComponent applyTo(RadialGradientComponent base) const {
    overlay(base.cx, cx);
    overlay(base.cy, cy);
    overlay(base.r, r);
    overlay(base.fx, fx);
    overlay(base.fy, fy);
    overlay(base.fr, fr);
    return base;
  }
};

/**
 * Return the base \ref RadialGradientComponent for \p entity overlaid with any active
 * \ref AnimatedRadialGradientComponent values.
 */
inline std::optional<RadialGradientComponent> PresentedRadialGradientComponent(
    const Registry& registry, Entity entity) {
  const auto* base = registry.try_get<RadialGradientComponent>(entity);
  if (!base) {
    return std::nullopt;
  }
  RadialGradientComponent result = *base;
  if (const auto* animated = registry.try_get<AnimatedRadialGradientComponent>(entity)) {
    result = animated->applyTo(std::move(result));
  }
  return result;
}

/**
 * Computed properties for a \ref xml_radialGradient element. This is used to store the resolved
 * properties, replacing unset values with defaults and inheriting from parent elements.
 *
 * For \ref fx and \ref fy, if they are not specified they will coincide with \ref cx \ref cy, see
 * https://www.w3.org/TR/SVG2/pservers.html#RadialGradientElementFXAttribute. Represent this by \c
 * using std::nullopt, which will be resolved to cx/cy at the time of rendering.
 */
struct ComputedRadialGradientComponent {
  /// The x-coordinate of the gradient center, defaults to 50%.
  Lengthd cx = Lengthd(50, Lengthd::Unit::Percent);
  /// The y-coordinate of the gradient center, defaults to 50%.
  Lengthd cy = Lengthd(50, Lengthd::Unit::Percent);
  /// The radius of the gradient, defaults to 50%.
  Lengthd r = Lengthd(50, Lengthd::Unit::Percent);

  /// The x-coordinate of the gradient focus point, defaults to \ref cx.
  std::optional<Lengthd> fx;
  /// The y-coordinate of the gradient focus point, defaults to \ref cy.
  std::optional<Lengthd> fy;
  /// The radius of the gradient focus point, defaults to 0%.
  Lengthd fr = Lengthd(0, Lengthd::Unit::Percent);

  /**
   * Inherit unset attributes from entity \p base.
   *
   * @param handle Current entity to modify.
   * @param base The entity to inherit unset attributes from.
   */
  void inheritAttributes(EntityHandle handle, EntityHandle base);
};

}  // namespace donner::svg::components
