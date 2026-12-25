#include "donner/svg/SVGFEColorMatrixElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEColorMatrixElement SVGFEColorMatrixElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEColorMatrixComponent>();
  return SVGFEColorMatrixElement(handle);
}

ColorMatrixType SVGFEColorMatrixElement::matrixType() const {
  return details::ParseAuthoredAttribute<components::FEColorMatrixComponent>(*this, "type").type;
}

void SVGFEColorMatrixElement::setMatrixType(ColorMatrixType value) {
  details::SetFilterKeyword<components::FEColorMatrixComponent>(
      *this, "type", KeywordFromEnum(kColorMatrixTypeKeywords, value));
}

Expected<std::vector<double>, DomError> SVGFEColorMatrixElement::values() const {
  return details::GetFilterNumberList(*this, "values", &components::FEColorMatrixComponent::values);
}

Expected<void, DomError> SVGFEColorMatrixElement::setValues(const std::vector<double>& values) {
  return details::SetFilterNumberList<components::FEColorMatrixComponent>(*this, "values", values);
}

}  // namespace donner::svg
