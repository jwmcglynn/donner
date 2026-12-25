#include "donner/svg/SVGFEDistantLightElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

using LightType = components::LightSourceComponent::Type;

SVGFEDistantLightElement SVGFEDistantLightElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::LightSourceComponent>(LightType::Distant);
  return SVGFEDistantLightElement(handle);
}

double SVGFEDistantLightElement::azimuth() const {
  return details::ParseAuthoredLight(*this, "azimuth", LightType::Distant).azimuth;
}

void SVGFEDistantLightElement::setAzimuth(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "azimuth", value);
}

double SVGFEDistantLightElement::elevation() const {
  return details::ParseAuthoredLight(*this, "elevation", LightType::Distant).elevation;
}

void SVGFEDistantLightElement::setElevation(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "elevation", value);
}

}  // namespace donner::svg
