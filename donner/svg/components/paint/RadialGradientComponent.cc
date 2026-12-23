#include "donner/svg/components/paint/RadialGradientComponent.h"

#include "donner/base/EcsRegistry.h"

namespace donner::svg::components {

void RadialGradientComponent::inheritAttributes(EntityHandle handle, EntityHandle base) {
  handle.emplace_or_replace<ComputedRadialGradientComponent>().inheritAttributes(handle, base);
}

void ComputedRadialGradientComponent::inheritAttributes(EntityHandle handle, EntityHandle base) {
  if (base) {
    // Inherit from a ComputedRadialGradientComponent in the base, if it exists. The base may also
    // be a radial gradient, and shared properties for that are handled by
    // ComputedGradientComponent.
    if (const auto* computedBase = base.try_get<ComputedRadialGradientComponent>()) {
      *this = *computedBase;
    }
  }

  // Then override with the current entity.
  const auto radialGradient =
      *PresentedRadialGradientComponent(*handle.registry(), handle.entity());
  if (radialGradient.cx) {
    cx = radialGradient.cx.value();
  }
  if (radialGradient.cy) {
    cy = radialGradient.cy.value();
  }
  if (radialGradient.r) {
    r = radialGradient.r.value();
  }
  if (radialGradient.fx) {
    fx = radialGradient.fx.value();
  }
  if (radialGradient.fy) {
    fy = radialGradient.fy.value();
  }
  if (radialGradient.fr) {
    fr = radialGradient.fr.value();
  }
}

}  // namespace donner::svg::components
