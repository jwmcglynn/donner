#pragma once
/// @file

#include <optional>

#include "donner/base/EcsRegistry.h"

namespace donner::svg::components {

/**
 * Stores a user-overridden path length on an element. If the user has not overridden the path
 * length, this component will not be attached.
 */
struct PathLengthComponent {
  double value;  ///< The user-overridden path length, in user units.
};

/**
 * Active SMIL animation override for an element's `pathLength` attribute.
 *
 * Stored separately from \ref PathLengthComponent so authored DOM getters (`pathLength()`) keep
 * returning the base value while stroke dash scaling and `<textPath>` calibration read the
 * presented value.
 */
struct AnimatedPathLengthComponent {
  double value = 0.0;  ///< Animated path length override, in user units.
};

/**
 * Return the active animated `pathLength` for \p entity if present, otherwise its authored
 * \ref PathLengthComponent value.
 */
inline std::optional<double> PresentedPathLength(const Registry& registry, Entity entity) {
  if (const auto* animated = registry.try_get<AnimatedPathLengthComponent>(entity)) {
    return animated->value >= 0.0 ? std::make_optional(animated->value) : std::nullopt;
  }
  const auto* base = registry.try_get<PathLengthComponent>(entity);
  return base && base->value >= 0.0 ? std::make_optional(base->value) : std::nullopt;
}

}  // namespace donner::svg::components
