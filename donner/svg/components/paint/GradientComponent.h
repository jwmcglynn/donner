#pragma once
/// @file

#include <optional>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/RelativeLengthMetrics.h"
#include "donner/svg/core/Gradient.h"
#include "donner/svg/graph/Reference.h"

namespace donner::svg::components {

/**
 * Common parameters for gradient elements, \ref xml_linearGradient and \ref xml_radialGradient.
 *
 * When this component is present, either \ref LinearGradientComponent or \ref
 * RadialGradientComponent must be present.
 */
struct GradientComponent {
  /// The parsed value of the "gradientUnits" attribute, which specifies how the coordinate system
  /// for linear/radial gradient positional attributes (such as `x1`, `y1`, `cx`, `cy`). Empty if no
  /// attribute was specified.
  std::optional<GradientUnits> gradientUnits;

  /// The parsed value of the "spreadMethod" attribute, which specifies how the gradient is repeated
  /// on its edges (such as spread, reflect, or repeat). Empty if no attribute was specified.
  std::optional<GradientSpreadMethod> spreadMethod;

  /// The parsed value of the "href" attribute, which specifies a reference to a gradient element to
  /// inherit from.
  std::optional<Reference> href;
};

/**
 * Active SMIL animation overrides for shared gradient attributes (`gradientUnits`, `spreadMethod`).
 */
struct AnimatedGradientComponent {
  std::optional<GradientUnits> gradientUnits;        ///< Animated `gradientUnits`, if active.
  std::optional<GradientSpreadMethod> spreadMethod;  ///< Animated `spreadMethod`, if active.
};

/**
 * Return the base \ref GradientComponent for \p entity overlaid with any active
 * \ref AnimatedGradientComponent values.
 */
inline GradientComponent PresentedGradientComponent(const Registry& registry, Entity entity) {
  GradientComponent result = registry.get<GradientComponent>(entity);
  if (const auto* animated = registry.try_get<AnimatedGradientComponent>(entity)) {
    if (animated->gradientUnits) {
      result.gradientUnits = animated->gradientUnits;
    }
    if (animated->spreadMethod) {
      result.spreadMethod = animated->spreadMethod;
    }
  }
  return result;
}

/**
 * Created by \ref PaintSystem during render tree instantiation.
 *
 * - Resolves the inheritance hierarchy from \ref GradientComponent::href
 * - Collects gradient stop information from \ref xml_stop child elements into \ref
 *   ComputedGradientComponent::stops
 *
 * Since this component may instantiate dependencies on construction, it constructs with two-phase
 * initialization.
 *
 * Upon construction, fields are initialized to default values. The `initialize` method must be
 * called to complete initialization.
 *
 * To construct this object, call \ref PaintSystem::instantiateAllComputedComponents.
 */
struct ComputedGradientComponent {
  /// True if this component has been initialized (it has two-phase construction). If this is false,
  /// all other fields of this component will be invalid.
  bool initialized = false;

  /// Resolved value of the "gradientsUnits" attribute, considering inheritance and the default
  /// value fallback.
  GradientUnits gradientUnits = GradientUnits::Default;

  /// Resolved value of the "spreadMethod" attribute, considering inheritance and the default value
  /// fallback.
  GradientSpreadMethod spreadMethod = GradientSpreadMethod::Default;

  /// Parsed gradient stops from \ref xml_stop child elements.
  std::vector<GradientStop> stops;

  /// Resolved font metrics of the gradient element for `em`/`rem` length evaluation.
  FontMetrics fontMetrics;

  /// Viewport around the gradient definition for resolving `userSpaceOnUse` percentages.
  std::optional<Box2d> userSpaceViewBox;

  /**
   * Resolve unspecified attributes to default values or inherit from the given base gradient
   * element. This method is used to propagate attributes such as `x1`, `y1`, `cx`,
   * `cy`, `r`, etc from the base element to the current element.
   *
   * @param handle Current entity handle attached to this component.
   * @param base Base entity handle to inherit from, if any. If no base is specified, unspecified
   * attributes are resolved to default values.
   */
  void inheritAttributesFrom(EntityHandle handle, EntityHandle base);
};

}  // namespace donner::svg::components
