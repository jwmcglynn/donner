#include "donner/svg/SVGFEMorphologyElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEMorphologyElement SVGFEMorphologyElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEMorphologyComponent>();
  return SVGFEMorphologyElement(handle);
}

MorphologyOperator SVGFEMorphologyElement::morphologyOperator() const {
  return details::ParseAuthoredAttribute<components::FEMorphologyComponent>(*this, "operator").op;
}

void SVGFEMorphologyElement::setMorphologyOperator(MorphologyOperator value) {
  details::SetFilterKeyword<components::FEMorphologyComponent>(
      *this, "operator", KeywordFromEnum(kMorphologyOperatorKeywords, value));
}

double SVGFEMorphologyElement::radiusX() const {
  return details::ParseAuthoredAttribute<components::FEMorphologyComponent>(*this, "radius")
      .radiusX;
}

double SVGFEMorphologyElement::radiusY() const {
  return details::ParseAuthoredAttribute<components::FEMorphologyComponent>(*this, "radius")
      .radiusY;
}

void SVGFEMorphologyElement::setRadius(double valueX, double valueY) {
  details::SetFilterNumberPair<components::FEMorphologyComponent>(*this, "radius", valueX, valueY);
}

}  // namespace donner::svg
