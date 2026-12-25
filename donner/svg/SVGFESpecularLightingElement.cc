#include "donner/svg/SVGFESpecularLightingElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFESpecularLightingElement SVGFESpecularLightingElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FESpecularLightingComponent>();
  return SVGFESpecularLightingElement(handle);
}

double SVGFESpecularLightingElement::surfaceScale() const {
  return details::ParseAuthoredAttribute<components::FESpecularLightingComponent>(*this,
                                                                                  "surfaceScale")
      .surfaceScale;
}

void SVGFESpecularLightingElement::setSurfaceScale(double value) {
  details::SetFilterNumber<components::FESpecularLightingComponent>(*this, "surfaceScale", value);
}

double SVGFESpecularLightingElement::specularConstant() const {
  return details::ParseAuthoredAttribute<components::FESpecularLightingComponent>(
             *this, "specularConstant")
      .specularConstant;
}

void SVGFESpecularLightingElement::setSpecularConstant(double value) {
  details::SetFilterNumber<components::FESpecularLightingComponent>(*this, "specularConstant",
                                                                    value);
}

double SVGFESpecularLightingElement::specularExponent() const {
  return details::ParseAuthoredAttribute<components::FESpecularLightingComponent>(
             *this, "specularExponent")
      .specularExponent;
}

void SVGFESpecularLightingElement::setSpecularExponent(double value) {
  details::SetFilterNumber<components::FESpecularLightingComponent>(*this, "specularExponent",
                                                                    value);
}

}  // namespace donner::svg
