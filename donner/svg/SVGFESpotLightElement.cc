#include "donner/svg/SVGFESpotLightElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

using LightType = components::LightSourceComponent::Type;

SVGFESpotLightElement SVGFESpotLightElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::LightSourceComponent>(LightType::Spot);
  return SVGFESpotLightElement(handle);
}

double SVGFESpotLightElement::x() const {
  return details::ParseAuthoredLight(*this, "x", LightType::Spot).x;
}

void SVGFESpotLightElement::setX(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "x", value);
}

double SVGFESpotLightElement::y() const {
  return details::ParseAuthoredLight(*this, "y", LightType::Spot).y;
}

void SVGFESpotLightElement::setY(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "y", value);
}

double SVGFESpotLightElement::z() const {
  return details::ParseAuthoredLight(*this, "z", LightType::Spot).z;
}

void SVGFESpotLightElement::setZ(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "z", value);
}

double SVGFESpotLightElement::pointsAtX() const {
  return details::ParseAuthoredLight(*this, "pointsAtX", LightType::Spot).pointsAtX;
}

void SVGFESpotLightElement::setPointsAtX(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "pointsAtX", value);
}

double SVGFESpotLightElement::pointsAtY() const {
  return details::ParseAuthoredLight(*this, "pointsAtY", LightType::Spot).pointsAtY;
}

void SVGFESpotLightElement::setPointsAtY(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "pointsAtY", value);
}

double SVGFESpotLightElement::pointsAtZ() const {
  return details::ParseAuthoredLight(*this, "pointsAtZ", LightType::Spot).pointsAtZ;
}

void SVGFESpotLightElement::setPointsAtZ(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "pointsAtZ", value);
}

double SVGFESpotLightElement::specularExponent() const {
  return details::ParseAuthoredLight(*this, "specularExponent", LightType::Spot).spotExponent;
}

void SVGFESpotLightElement::setSpecularExponent(double value) {
  details::SetFilterNumber<components::LightSourceComponent>(*this, "specularExponent", value);
}

std::optional<double> SVGFESpotLightElement::limitingConeAngle() const {
  return details::ParseAuthoredLight(*this, "limitingConeAngle", LightType::Spot).limitingConeAngle;
}

void SVGFESpotLightElement::setLimitingConeAngle(std::optional<double> value) {
  details::SetOptionalFilterNumber<components::LightSourceComponent>(*this, "limitingConeAngle",
                                                                     value);
}

}  // namespace donner::svg
