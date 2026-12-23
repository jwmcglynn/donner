#pragma once
/// @file

#include <optional>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/core/ClipPathUnits.h"

namespace donner::svg::components {

/**
 * Parameters for the \ref xml_clipPath element.
 */
struct ClipPathComponent {
  /// The parsed value of the "clipPathUnits" attribute, which defines the coordinate system for the
  /// contents of the clip path.
  std::optional<ClipPathUnits> clipPathUnits;
};

/**
 * Active SMIL animation override for a \ref xml_clipPath element's `clipPathUnits` attribute.
 */
struct AnimatedClipPathComponent {
  /// Animated `clipPathUnits` override presented at the last render preparation.
  ClipPathUnits clipPathUnits = ClipPathUnits::Default;
};

/**
 * Return the presented `clipPathUnits` for \p entity, overlaying any active
 * \ref AnimatedClipPathComponent over \ref ClipPathComponent.
 */
inline ClipPathUnits PresentedClipPathUnits(const Registry& registry, Entity entity) {
  if (const auto* animated = registry.try_get<AnimatedClipPathComponent>(entity)) {
    return animated->clipPathUnits;
  }
  const auto* base = registry.try_get<ClipPathComponent>(entity);
  return base ? base->clipPathUnits.value_or(ClipPathUnits::Default) : ClipPathUnits::Default;
}

}  // namespace donner::svg::components
