#pragma once
/// @file

#include <atomic>
#include <functional>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/RelativeLengthMetrics.h"

namespace donner::svg {

class PropertyRegistry;

/**
 * Registry context callback that computes full CSS Values 4 `FontMetrics` for an entity,
 * including font-table-derived units (`ex`, `cap`, `ch`, `ic`, `lh` and their `r*` root variants).
 *
 * Registered on `Registry::ctx()` when `TextEngine` is initialized so layout, shape, filter,
 * and paint systems can query accurate font metrics without depending on `TextEngine`.
 */
struct FontMetricsProvider {
  using ResolveFn = std::function<FontMetrics(Registry&, Entity, const Box2d& viewBox)>;
  using ResolveReadOnlyFn =
      std::function<FontMetrics(const Registry&, Entity, const Box2d& viewBox)>;
  using ResolveForPropertiesReadOnlyFn = std::function<FontMetrics(
      const Registry&, Entity, const PropertyRegistry&, const Box2d& viewBox)>;

  ResolveFn resolve;  ///< Resolves complete FontMetrics and records font dependencies.
  ResolveReadOnlyFn resolveReadOnly;  ///< Resolves complete FontMetrics without mutating Registry.
  /// Optional read-only resolver that measures an explicit PropertyRegistry (e.g. a text
  /// pseudo-element's effective font properties) rather than reading `entity`'s ComputedStyle.
  ResolveForPropertiesReadOnlyFn resolveForPropertiesReadOnly = {};
};

/// Registry context flag recording whether any element declared a font-metric-dependent `font-size`
/// (e.g., `ex`, `cap`, `ch`, `ic`, `lh`, `rlh`), so style passes can recompute once fonts load.
struct FontMetricFontSizeState {
  mutable std::atomic<bool> present{false};
};

/// Records whether any computed `font-size` used viewport units, so an owner-side automatic
/// viewport measurement can replay those styles before publishing the frame.
struct ViewportFontSizeState {
  mutable std::atomic<bool> present{false};
  mutable std::atomic<bool> needsOwnerReplay{false};
};

}  // namespace donner::svg
