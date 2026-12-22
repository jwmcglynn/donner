#pragma once
/// @file

#include <optional>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/base/SmallVector.h"

namespace donner::svg::components {

/**
 * Defines the positioning of a text element, which may have other text elements as children.
 * Created on each \ref xml_text and \ref xml_tspan element.
 */
struct TextPositioningComponent {
  /// X coordinate for each character. If empty, the property is not set.
  SmallVector<Lengthd, 1> x;

  /// Y coordinate for each character. If empty, the property is not set.
  SmallVector<Lengthd, 1> y;

  /// Relative shift in x for each character. If empty, the property is not set.
  SmallVector<Lengthd, 1> dx;

  /// Relative shift in y for each character. If empty, the property is not set.
  SmallVector<Lengthd, 1> dy;

  /// Rotation in degrees for each character. If empty, the property is not set.
  SmallVector<double, 1> rotateDegrees;
};

/**
 * Active SMIL animation overrides for a text positioning element's `x`, `y`, `dx`, `dy`, and
 * `rotate` lists.
 */
struct AnimatedTextPositioningComponent {
  std::optional<SmallVector<Lengthd, 1>> x;             ///< Animated `x` list, if active.
  std::optional<SmallVector<Lengthd, 1>> y;             ///< Animated `y` list, if active.
  std::optional<SmallVector<Lengthd, 1>> dx;            ///< Animated `dx` list, if active.
  std::optional<SmallVector<Lengthd, 1>> dy;            ///< Animated `dy` list, if active.
  std::optional<SmallVector<double, 1>> rotateDegrees;  ///< Animated `rotate` list, if active.

  /// Overlay one optional animated list onto a destination list.
  template <typename List>
  static void overlay(List& dst, const std::optional<List>& src) {
    if (src) {
      dst = *src;
    }
  }

  /// Return \p base overlaid with any active animated text positioning lists.
  TextPositioningComponent applyTo(TextPositioningComponent base) const {
    overlay(base.x, x);
    overlay(base.y, y);
    overlay(base.dx, dx);
    overlay(base.dy, dy);
    overlay(base.rotateDegrees, rotateDegrees);
    return base;
  }
};

/**
 * Return the base \ref TextPositioningComponent for \p entity overlaid with any active
 * \ref AnimatedTextPositioningComponent values.
 */
inline std::optional<TextPositioningComponent> PresentedTextPositioningComponent(
    const Registry& registry, Entity entity) {
  const auto* base = registry.try_get<TextPositioningComponent>(entity);
  if (!base) {
    return std::nullopt;
  }
  TextPositioningComponent result = *base;
  if (const auto* animated = registry.try_get<AnimatedTextPositioningComponent>(entity)) {
    result = animated->applyTo(std::move(result));
  }
  return result;
}

}  // namespace donner::svg::components
