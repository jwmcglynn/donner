#pragma once
/// @file

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/animation/ContextualLengthRecipe.h"

namespace donner::svg::components {

/// Enables animated presentation values during the final style cascade pass.
struct AnimationStyleContext {
  bool enabled = false;  ///< Base-value sampling runs with this disabled.
  /// Set when pass 1 defers inherited stroke or spacing lengths for animation sampling.
  mutable std::atomic<bool> deferredInherited{false};
};

/**
 * Component on target entities that holds animated attribute overrides.
 *
 * When an animation is active, its computed value is stored here. The style system checks this
 * map before falling back to base attribute values.
 *
 * Sampled values are stored as raw strings consumed by the style and presentation passes.
 * They remain separate from the authored XML attributes.
 */
struct AnimatedValuesComponent {
  /// Map from attribute name to its animated value (as a raw string).
  std::unordered_map<std::string, std::string> overrides;
  /// Names in \ref overrides whose top layer computes its value from an offset. They are brought
  /// into the range of the property after the last layer.
  std::unordered_set<std::string> combined;
  /// Immutable recipes for fields whose units depend on the final referencing instance.
  std::unordered_map<std::string, std::shared_ptr<const ContextualLengthRecipe>> contextualLengths;
};

/**
 * Whether the document has animation elements, or animated values that outlive a removed one until
 * the next preparation puts the authored values back.
 *
 * @param registry Document registry.
 */
inline bool HasAnimationState(const Registry& registry) {
  return !registry.view<const AnimationTimingComponent>().empty() ||
         !registry.view<const AnimatedValuesComponent>().empty();
}

}  // namespace donner::svg::components
