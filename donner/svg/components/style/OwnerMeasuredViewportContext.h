#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/base/Vector2.h"

namespace donner::svg::components {

/// Write-phase automatic viewport measurement shared by style, layout, shape, and text passes.
struct OwnerMeasuredViewportContext {
  Vector2d viewport;
};

/// Nesting marker for the write phase that owns the measured viewport context.
struct OwnerMeasuredViewportLifetime {};

/** Keeps one measured viewport alive across nested preparation passes and clears it at the edge. */
class OwnerMeasuredViewportScope {
public:
  /// Begin or join the current write-phase lifetime.
  explicit OwnerMeasuredViewportScope(Registry& registry) : registry_(registry) {
    ownsLifetime_ = !registry_.ctx().contains<OwnerMeasuredViewportLifetime>();
    if (ownsLifetime_) {
      registry_.ctx().erase<OwnerMeasuredViewportContext>();
      registry_.ctx().emplace<OwnerMeasuredViewportLifetime>();
    }
  }

  OwnerMeasuredViewportScope(const OwnerMeasuredViewportScope&) = delete;
  OwnerMeasuredViewportScope& operator=(const OwnerMeasuredViewportScope&) = delete;

  /// End an outermost write-phase lifetime and discard its measurement.
  ~OwnerMeasuredViewportScope() {
    if (ownsLifetime_) {
      registry_.ctx().erase<OwnerMeasuredViewportContext>();
      registry_.ctx().erase<OwnerMeasuredViewportLifetime>();
    }
  }

private:
  Registry& registry_;
  bool ownsLifetime_ = false;
};

}  // namespace donner::svg::components
