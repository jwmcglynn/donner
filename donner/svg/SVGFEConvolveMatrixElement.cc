#include "donner/svg/SVGFEConvolveMatrixElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEConvolveMatrixElement SVGFEConvolveMatrixElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEConvolveMatrixComponent>();
  return SVGFEConvolveMatrixElement(handle);
}

int SVGFEConvolveMatrixElement::orderX() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this, "order")
      .orderX;
}

int SVGFEConvolveMatrixElement::orderY() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this, "order")
      .orderY;
}

void SVGFEConvolveMatrixElement::setOrder(int valueX, int valueY) {
  details::SetFilterNumberPair<components::FEConvolveMatrixComponent>(*this, "order", valueX,
                                                                      valueY);
}

Expected<std::vector<double>, DomError> SVGFEConvolveMatrixElement::kernelMatrix() const {
  return details::GetFilterNumberList(*this, "kernelMatrix",
                                      &components::FEConvolveMatrixComponent::kernelMatrix);
}

Expected<void, DomError> SVGFEConvolveMatrixElement::setKernelMatrix(
    const std::vector<double>& value) {
  return details::SetFilterNumberList<components::FEConvolveMatrixComponent>(*this, "kernelMatrix",
                                                                             value);
}

std::optional<double> SVGFEConvolveMatrixElement::divisor() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this, "divisor")
      .divisor;
}

void SVGFEConvolveMatrixElement::setDivisor(std::optional<double> value) {
  details::SetOptionalFilterNumber<components::FEConvolveMatrixComponent>(*this, "divisor", value);
}

double SVGFEConvolveMatrixElement::bias() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this, "bias").bias;
}

void SVGFEConvolveMatrixElement::setBias(double value) {
  details::SetFilterNumber<components::FEConvolveMatrixComponent>(*this, "bias", value);
}

std::optional<int> SVGFEConvolveMatrixElement::targetX() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this, "targetX")
      .targetX;
}

void SVGFEConvolveMatrixElement::setTargetX(std::optional<int> value) {
  details::SetOptionalFilterNumber<components::FEConvolveMatrixComponent>(*this, "targetX", value);
}

std::optional<int> SVGFEConvolveMatrixElement::targetY() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this, "targetY")
      .targetY;
}

void SVGFEConvolveMatrixElement::setTargetY(std::optional<int> value) {
  details::SetOptionalFilterNumber<components::FEConvolveMatrixComponent>(*this, "targetY", value);
}

FilterEdgeMode SVGFEConvolveMatrixElement::edgeMode() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this, "edgeMode")
      .edgeMode;
}

void SVGFEConvolveMatrixElement::setEdgeMode(FilterEdgeMode value) {
  details::SetFilterKeyword<components::FEConvolveMatrixComponent>(
      *this, "edgeMode", KeywordFromEnum(kFilterEdgeModeKeywords, value));
}

bool SVGFEConvolveMatrixElement::preserveAlpha() const {
  return details::ParseAuthoredAttribute<components::FEConvolveMatrixComponent>(*this,
                                                                                "preserveAlpha")
      .preserveAlpha;
}

void SVGFEConvolveMatrixElement::setPreserveAlpha(bool value) {
  details::SetFilterKeyword<components::FEConvolveMatrixComponent>(*this, "preserveAlpha",
                                                                   value ? "true" : "false");
}

}  // namespace donner::svg
