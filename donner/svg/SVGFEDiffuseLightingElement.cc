#include "donner/svg/SVGFEDiffuseLightingElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEDiffuseLightingElement SVGFEDiffuseLightingElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEDiffuseLightingComponent>();
  return SVGFEDiffuseLightingElement(handle);
}

double SVGFEDiffuseLightingElement::surfaceScale() const {
  return details::ParseAuthoredAttribute<components::FEDiffuseLightingComponent>(*this,
                                                                                 "surfaceScale")
      .surfaceScale;
}

void SVGFEDiffuseLightingElement::setSurfaceScale(double value) {
  details::SetFilterNumber<components::FEDiffuseLightingComponent>(*this, "surfaceScale", value);
}

double SVGFEDiffuseLightingElement::diffuseConstant() const {
  return details::ParseAuthoredAttribute<components::FEDiffuseLightingComponent>(*this,
                                                                                 "diffuseConstant")
      .diffuseConstant;
}

void SVGFEDiffuseLightingElement::setDiffuseConstant(double value) {
  details::SetFilterNumber<components::FEDiffuseLightingComponent>(*this, "diffuseConstant", value);
}

}  // namespace donner::svg
