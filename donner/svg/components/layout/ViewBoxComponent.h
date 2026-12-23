#pragma once
/// @file

#include <optional>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/CurrentView.h"

namespace donner::svg::components {

/**
 * A component attached to entities that have a `viewBox` attribute, such as \ref xml_svg and \ref
 * xml_pattern.
 */
struct ViewBoxComponent {
  /// Stored viewBox, if any.
  std::optional<Box2d> viewBox;
};

/**
 * Active SMIL animation override for an element's `viewBox` attribute.
 */
struct AnimatedViewBoxComponent {
  /// Animated `viewBox` override presented at the last render preparation.
  Box2d viewBox;
};

/**
 * Return the `viewBox` that \p entity itself presents, overlaying any active
 * \ref AnimatedViewBoxComponent over \ref ViewBoxComponent and ignoring the document's current
 * view.
 */
inline std::optional<Box2d> ElementPresentedViewBox(const Registry& registry, Entity entity) {
  if (const auto* animated = registry.try_get<AnimatedViewBoxComponent>(entity)) {
    return animated->viewBox;
  }
  const auto* base = registry.try_get<ViewBoxComponent>(entity);
  return base ? base->viewBox : std::nullopt;
}

/**
 * Return the presented `viewBox` for \p entity: for the root `<svg>`, the one of the document's
 * current view if that has a `viewBox`, otherwise the one \p entity presents itself.
 *
 * @see https://www.w3.org/TR/SVG2/linking.html#SVGFragmentIdentifiers
 */
inline std::optional<Box2d> PresentedViewBox(const Registry& registry, Entity entity) {
  if (const Entity view = ViewOverridingRoot(registry, entity); view != entt::null) {
    if (const std::optional<Box2d> viewBox = ElementPresentedViewBox(registry, view)) {
      return viewBox;
    }
  }
  return ElementPresentedViewBox(registry, entity);
}

/**
 * Whether \p viewBox has a zero width or height, which disables rendering of the element that it
 * applies to.
 *
 * @see https://www.w3.org/TR/SVG2/coords.html#ViewBoxAttribute
 */
inline bool ViewBoxDisablesRendering(const std::optional<Box2d>& viewBox) {
  return viewBox.has_value() && viewBox->isEmpty();
}

/**
 * Computed value of a viewBox for the current element. If this element does not define a viewBox,
 * this is the viewBox of the nearest ancestor or the document itself.
 */
struct ComputedViewBoxComponent {
  Box2d viewBox;  //!< The viewBox of the element, or the viewBox of the nearest ancestor.
};

}  // namespace donner::svg::components
