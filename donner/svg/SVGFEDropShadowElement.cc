#include "donner/svg/SVGFEDropShadowElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEDropShadowElement SVGFEDropShadowElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEDropShadowComponent>();
  return SVGFEDropShadowElement(handle);
}

double SVGFEDropShadowElement::dx() const {
  return details::ParseAuthoredAttribute<components::FEDropShadowComponent>(*this, "dx").dx;
}

double SVGFEDropShadowElement::dy() const {
  return details::ParseAuthoredAttribute<components::FEDropShadowComponent>(*this, "dy").dy;
}

void SVGFEDropShadowElement::setDx(double value) {
  details::SetFilterNumber<components::FEDropShadowComponent>(*this, "dx", value);
}

void SVGFEDropShadowElement::setDy(double value) {
  details::SetFilterNumber<components::FEDropShadowComponent>(*this, "dy", value);
}

double SVGFEDropShadowElement::stdDeviationX() const {
  return details::ParseAuthoredAttribute<components::FEDropShadowComponent>(*this, "stdDeviation")
      .stdDeviationX;
}

double SVGFEDropShadowElement::stdDeviationY() const {
  return details::ParseAuthoredAttribute<components::FEDropShadowComponent>(*this, "stdDeviation")
      .stdDeviationY;
}

void SVGFEDropShadowElement::setStdDeviation(double valueX, double valueY) {
  details::SetFilterNumberPair<components::FEDropShadowComponent>(*this, "stdDeviation", valueX,
                                                                  valueY);
}

}  // namespace donner::svg
