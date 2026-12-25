#include "donner/svg/SVGFEPointLightElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

using LightType = components::LightSourceComponent::Type;

SVGFEPointLightElement SVGFEPointLightElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::LightSourceComponent>(LightType::Point);
  return SVGFEPointLightElement(handle);
}

double SVGFEPointLightElement::x() const {
  return details::ParseAuthoredLight(*this, "x", LightType::Point).x;
}

void SVGFEPointLightElement::setX(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "x", value);
}

double SVGFEPointLightElement::y() const {
  return details::ParseAuthoredLight(*this, "y", LightType::Point).y;
}

void SVGFEPointLightElement::setY(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "y", value);
}

double SVGFEPointLightElement::z() const {
  return details::ParseAuthoredLight(*this, "z", LightType::Point).z;
}

void SVGFEPointLightElement::setZ(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "z", value);
}

}  // namespace donner::svg
