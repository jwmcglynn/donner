#pragma once
/// @file

#include <optional>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"

namespace donner::svg::components {

/**
 * Parameters for a \ref xml_linearGradient element.
 */
struct LinearGradientComponent {
  /// The x-coordinate of the gradient start point. If not specified, defaults to 0%.
  std::optional<Lengthd> x1;
  /// The y-coordinate of the gradient start point. If not specified, defaults to 0%.
  std::optional<Lengthd> y1;
  /// The x-coordinate of the gradient end point. If not specified, defaults to 100%.
  std::optional<Lengthd> x2;
  /// The y-coordinate of the gradient end point. If not specified, defaults to 0%.
  std::optional<Lengthd> y2;

  /**
   * Create a \ref ComputedLinearGradientComponent on the current entity, and inherit unset
   * attributes from entity \p base.
   *
   * @param handle Current entity to modify.
   * @param base The entity to inherit unset attributes from.
   */
  void inheritAttributes(EntityHandle handle, EntityHandle base);
};

/**
 * Active SMIL animation overrides for a \ref xml_linearGradient element's vector coordinates.
 */
struct AnimatedLinearGradientComponent {
  std::optional<Lengthd> x1;  ///< Animated `x1` override, if active.
  std::optional<Lengthd> y1;  ///< Animated `y1` override, if active.
  std::optional<Lengthd> x2;  ///< Animated `x2` override, if active.
  std::optional<Lengthd> y2;  ///< Animated `y2` override, if active.

  /// Overlay one optional animated length onto a destination optional length.
  static void overlay(std::optional<Lengthd>& dst, const std::optional<Lengthd>& src) {
    if (src) {
      dst = src;
    }
  }

  /// Return \p base overlaid with any active animated coordinates.
  LinearGradientComponent applyTo(LinearGradientComponent base) const {
    overlay(base.x1, x1);
    overlay(base.y1, y1);
    overlay(base.x2, x2);
    overlay(base.y2, y2);
    return base;
  }
};

/**
 * Return the base \ref LinearGradientComponent for \p entity overlaid with any active
 * \ref AnimatedLinearGradientComponent values.
 */
inline std::optional<LinearGradientComponent> PresentedLinearGradientComponent(
    const Registry& registry, Entity entity) {
  const auto* base = registry.try_get<LinearGradientComponent>(entity);
  if (!base) {
    return std::nullopt;
  }
  LinearGradientComponent result = *base;
  if (const auto* animated = registry.try_get<AnimatedLinearGradientComponent>(entity)) {
    result = animated->applyTo(std::move(result));
  }
  return result;
}

/**
 * Computed properties for a \ref xml_linearGradient element. This is used to store the resolved
 * properties, replacing unset values with defaults and inheriting from parent elements.
 */

struct ComputedLinearGradientComponent {
  /// The x-coordinate of the gradient start point, defaults to 0%.
  Lengthd x1 = Lengthd(0, Lengthd::Unit::Percent);
  /// The y-coordinate of the gradient start point, defaults to 0%.
  Lengthd y1 = Lengthd(0, Lengthd::Unit::Percent);
  /// The x-coordinate of the gradient end point, defaults to 100%.
  Lengthd x2 = Lengthd(100, Lengthd::Unit::Percent);
  /// The y-coordinate of the gradient end point, defaults to 0%.
  Lengthd y2 = Lengthd(0, Lengthd::Unit::Percent);

  /**
   * Inherit unset attributes from entity \p base.
   *
   * @param handle Current entity to modify.
   * @param base The entity to inherit unset attributes from.
   */
  void inheritAttributes(EntityHandle handle, EntityHandle base);
};

}  // namespace donner::svg::components
