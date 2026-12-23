#include "donner/svg/components/paint/GradientComponent.h"

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/paint/LinearGradientComponent.h"
#include "donner/svg/components/paint/RadialGradientComponent.h"

namespace donner::svg::components {

// Resolve unspecified attributes to default values or inherit from the given base gradient element.
// This method is used to propagate attributes such as `x1`, `y1`, `cx`, `cy`, `r`, etc from the
// base element to the current element.
void ComputedGradientComponent::inheritAttributesFrom(EntityHandle handle, EntityHandle base) {
  if (base) {
    if (auto* computedBase = base.try_get<ComputedGradientComponent>()) {
      gradientUnits = computedBase->gradientUnits;
      spreadMethod = computedBase->spreadMethod;
    }
  }

  // This lets <linearGradient> and <radialGradient> elements inherit shared attributes from each
  // other
  const GradientComponent gradient =
      PresentedGradientComponent(*handle.registry(), handle.entity());
  if (gradient.gradientUnits) {
    gradientUnits = gradient.gradientUnits.value();
  }
  if (gradient.spreadMethod) {
    spreadMethod = gradient.spreadMethod.value();
  }

  // Inherit attributes from matching element types
  if (auto* linearGradient = handle.try_get<LinearGradientComponent>()) {
    linearGradient->inheritAttributes(handle, base);
  }

  if (auto* radialGradient = handle.try_get<RadialGradientComponent>()) {
    radialGradient->inheritAttributes(handle, base);
  }
}

}  // namespace donner::svg::components
