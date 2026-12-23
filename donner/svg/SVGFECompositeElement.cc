#include "donner/svg/SVGFECompositeElement.h"

#include <cmath>
#include <sstream>

#include "donner/base/FormatNumber.h"
#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFECompositeElement SVGFECompositeElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FECompositeComponent>();
  return SVGFECompositeElement(handle);
}

CompositeOperator SVGFECompositeElement::compositeOperator() const {
  return components::FECompositeComponent::OperatorFromAttribute(
      getAttribute("operator").value_or(""));
}

void SVGFECompositeElement::setCompositeOperator(CompositeOperator value) {
  std::ostringstream keyword;
  keyword << value;

  DocumentMutationBatch mutation = handle_.mutationBatch();
  handle_.get_or_emplace<components::FECompositeComponent>(mutation.access()).op = value;
  (void)setAttributeFromXMLMutation("operator", keyword.str());
  invalidateFilter();
}

double SVGFECompositeElement::k1() const {
  return details::GetNumberAttribute(*this, "k1", components::FECompositeComponent().k1);
}

double SVGFECompositeElement::k2() const {
  return details::GetNumberAttribute(*this, "k2", components::FECompositeComponent().k2);
}

double SVGFECompositeElement::k3() const {
  return details::GetNumberAttribute(*this, "k3", components::FECompositeComponent().k3);
}

double SVGFECompositeElement::k4() const {
  return details::GetNumberAttribute(*this, "k4", components::FECompositeComponent().k4);
}

void SVGFECompositeElement::setK1(double value) {
  setCoefficient("k1", value);
}

void SVGFECompositeElement::setK2(double value) {
  setCoefficient("k2", value);
}

void SVGFECompositeElement::setK3(double value) {
  setCoefficient("k3", value);
}

void SVGFECompositeElement::setK4(double value) {
  setCoefficient("k4", value);
}

void SVGFECompositeElement::setCoefficient(std::string_view name, double value) {
  if (!std::isfinite(value)) {
    return;
  }

  DocumentMutationBatch mutation = handle_.mutationBatch();
  (void)setAttributeFromXMLMutation(name, donner::detail::FormatNumberForSVG(value));
  auto& component = handle_.get_or_emplace<components::FECompositeComponent>(mutation.access());
  component.k1 = k1();
  component.k2 = k2();
  component.k3 = k3();
  component.k4 = k4();
  invalidateFilter();
}

}  // namespace donner::svg
