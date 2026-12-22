#pragma once
/// @file

#include <optional>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/core/Pattern.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/graph/Reference.h"

namespace donner::svg::components {

/**
 * Parameters for \ref xml_pattern elements which are not captured by \ref ViewBoxComponent and \ref
 * SizedElementComponent.
 */
struct PatternComponent {
  /// The pattern units of the pattern, if \c std::nullopt, the pattern units are inherited from the
  /// parent or defaulted to \ref PatternUnits::Default.
  std::optional<PatternUnits> patternUnits;
  /// The pattern content units of the pattern, if \c std::nullopt, the pattern content units are
  /// inherited from the parent or defaulted to \ref PatternContentUnits::Default.
  std::optional<PatternContentUnits> patternContentUnits;
  /// An optional href to another pattern, which is used to inherit properties from if not by this
  /// entity.
  std::optional<Reference> href;
  /// Contains the `x`, `y`, `width`, and `height` properties of the pattern tile rectangle.
  SizedElementProperties sizeProperties;
};

/**
 * Active SMIL animation overrides for a \ref xml_pattern element's tile geometry and coordinate
 * unit attributes.
 */
struct AnimatedPatternComponent {
  std::optional<Lengthd> x;                  ///< Animated `x` override, if active.
  std::optional<Lengthd> y;                  ///< Animated `y` override, if active.
  std::optional<Lengthd> width;              ///< Animated `width` override, if active.
  std::optional<Lengthd> height;             ///< Animated `height` override, if active.
  std::optional<PatternUnits> patternUnits;  ///< Animated `patternUnits`, if active.
  std::optional<PatternContentUnits> patternContentUnits;  ///< Animated `patternContentUnits`.

  /// Overlay one optional animated length onto a `Property<Lengthd>` at animation specificity.
  static void overlayLength(Property<Lengthd>& dst, const std::optional<Lengthd>& src) {
    if (src) {
      dst.substitute(*src);
      dst.specificity = css::Specificity::Animation();
    }
  }

  /// Return \p base overlaid with any active animated pattern attributes.
  PatternComponent applyTo(PatternComponent base) const {
    overlayLength(base.sizeProperties.x, x);
    overlayLength(base.sizeProperties.y, y);
    overlayLength(base.sizeProperties.width, width);
    overlayLength(base.sizeProperties.height, height);
    if (patternUnits) {
      base.patternUnits = patternUnits;
    }
    if (patternContentUnits) {
      base.patternContentUnits = patternContentUnits;
    }
    return base;
  }
};

/**
 * Return the base \ref PatternComponent for \p entity overlaid with any active
 * \ref AnimatedPatternComponent values.
 */
inline PatternComponent PresentedPatternComponent(const Registry& registry, Entity entity) {
  PatternComponent result = registry.get<PatternComponent>(entity);
  if (const auto* animated = registry.try_get<AnimatedPatternComponent>(entity)) {
    result = animated->applyTo(std::move(result));
  }
  return result;
}

/**
 * Computed properties for \ref xml_pattern elements, after resolving and inheriting values from
 * referenced patterns.
 */
struct ComputedPatternComponent {
  /// True if this component has been initialized, false otherwise.
  bool initialized = false;

  /// The pattern units of the pattern, defaults to \ref PatternUnits::Default.
  PatternUnits patternUnits = PatternUnits::Default;
  /// The pattern content units of the pattern, defaults to \ref PatternContentUnits::Default.
  PatternContentUnits patternContentUnits = PatternContentUnits::Default;
  /// The pattern tile rectangle, defaults to the empty rect.
  Box2d tileRect = Box2d::CreateEmpty(Vector2d());
  /// The preserveAspectRatio of the pattern, defaults to \ref PreserveAspectRatio::None.
  PreserveAspectRatio preserveAspectRatio;
  /// The viewBox of the pattern, or \c std::nullopt if not set.
  std::optional<Box2d> viewBox;
  /// Resolved `x`, `y`, `width`, and `height` properties of the pattern tile rectangle.
  SizedElementProperties sizeProperties;

  /**
   * Inherit attributes from the referenced pattern.
   *
   * @param handle The handle of the pattern entity.
   * @param base The handle of the base entity to copy from.
   */
  void inheritAttributesFrom(EntityHandle handle, EntityHandle base);
};

}  // namespace donner::svg::components
