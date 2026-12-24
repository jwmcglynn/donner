#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/CurrentView.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg::components {

/**
 * Stores the `preserveAspectRatio` attribute of \ref xml_svg and \ref xml_pattern.
 *
 * \ref xml_view has this component only while it specifies a value, which may be the initial one.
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
 * Return the `preserveAspectRatio` that \p entity itself presents, overlaying any active
 * \ref AnimatedPreserveAspectRatioComponent over \ref PreserveAspectRatioComponent and ignoring the
 * document's current view.
 */
inline PreserveAspectRatio ElementPresentedPreserveAspectRatio(const Registry& registry,
                                                               Entity entity) {
  if (const auto* animated = registry.try_get<AnimatedPreserveAspectRatioComponent>(entity)) {
    return animated->preserveAspectRatio;
  }
  const auto* base = registry.try_get<PreserveAspectRatioComponent>(entity);
  return base ? base->preserveAspectRatio : PreserveAspectRatio::Default();
}

/**
 * Return the presented `preserveAspectRatio` for \p entity: for the root `<svg>`, the one of the
 * document's current view if that specifies or animates it, otherwise the one \p entity presents
 * itself.
 *
 * @see https://www.w3.org/TR/SVG2/linking.html#SVGFragmentIdentifiers
 */
inline PreserveAspectRatio PresentedPreserveAspectRatio(const Registry& registry, Entity entity) {
  if (const Entity view = ViewOverridingRoot(registry, entity);
      view != entt::null &&
      registry.any_of<PreserveAspectRatioComponent, AnimatedPreserveAspectRatioComponent>(view)) {
    return ElementPresentedPreserveAspectRatio(registry, view);
  }
  return ElementPresentedPreserveAspectRatio(registry, entity);
}

}  // namespace donner::svg::components
