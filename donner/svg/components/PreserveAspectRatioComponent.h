#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg::components {

/**
 * Stores the `preserveAspectRatio` attribute of \ref xml_svg and \ref xml_pattern.
 */
struct PreserveAspectRatioComponent {
  /// The preserveAspectRatio of the element, defaults to \ref PreserveAspectRatio::None().
  PreserveAspectRatio preserveAspectRatio;
};

/**
 * Active SMIL animation override for an element's `preserveAspectRatio` attribute.
 */
struct AnimatedPreserveAspectRatioComponent {
  /// Animated `preserveAspectRatio` override presented at the last render preparation.
  PreserveAspectRatio preserveAspectRatio;
};

/**
 * Return the presented `preserveAspectRatio` for \p entity, overlaying any active
 * \ref AnimatedPreserveAspectRatioComponent over \ref PreserveAspectRatioComponent.
 */
inline PreserveAspectRatio PresentedPreserveAspectRatio(const Registry& registry, Entity entity) {
  if (const auto* animated = registry.try_get<AnimatedPreserveAspectRatioComponent>(entity)) {
    return animated->preserveAspectRatio;
  }
  const auto* base = registry.try_get<PreserveAspectRatioComponent>(entity);
  return base ? base->preserveAspectRatio : PreserveAspectRatio::Default();
}

}  // namespace donner::svg::components
