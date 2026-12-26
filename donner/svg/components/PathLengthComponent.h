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

/// Returns the authored `pathLength` of \p entity, or `std::nullopt` if it has none or it is
/// negative.
inline std::optional<double> AuthoredPathLength(const Registry& registry, Entity entity) {
  const auto* base = registry.try_get<PathLengthComponent>(entity);
  return base && base->value >= 0.0 ? std::make_optional(base->value) : std::nullopt;
}

}  // namespace donner::svg::components
