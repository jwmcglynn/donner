#include "donner/svg/SVGComponentTransferFunctionElement.h"

#include "donner/svg/FilterAttributes.h"

namespace donner::svg {
namespace {

using components::FEFuncComponent;

/// Transfer function with only the authored attribute \p name applied. The channel is arbitrary,
/// since no attribute depends on it.
FEFuncComponent AuthoredFunction(const SVGElement& element, std::string_view name) {
  return details::ParseAuthoredAttribute(element, name,
                                         FEFuncComponent(FEFuncComponent::Channel::R));
}

}  // namespace

TransferFunctionType SVGComponentTransferFunctionElement::functionType() const {
  return AuthoredFunction(*this, "type").type;
}

void SVGComponentTransferFunctionElement::setFunctionType(TransferFunctionType value) {
  details::SetFilterKeyword<FEFuncComponent>(*this, "type",
                                             KeywordFromEnum(kTransferFunctionTypeKeywords, value));
}

Expected<std::vector<double>, DomError> SVGComponentTransferFunctionElement::tableValues() const {
  return details::GetFilterNumberList(*this, "tableValues", &FEFuncComponent::tableValues,
                                      FEFuncComponent(FEFuncComponent::Channel::R));
}

Expected<void, DomError> SVGComponentTransferFunctionElement::setTableValues(
    const std::vector<double>& values) {
  return details::SetFilterNumberList<FEFuncComponent>(*this, "tableValues", values);
}

double SVGComponentTransferFunctionElement::slope() const {
  return AuthoredFunction(*this, "slope").slope;
}

void SVGComponentTransferFunctionElement::setSlope(double value) {
  details::SetFilterNumber<FEFuncComponent>(*this, "slope", value);
}

double SVGComponentTransferFunctionElement::intercept() const {
  return AuthoredFunction(*this, "intercept").intercept;
}

void SVGComponentTransferFunctionElement::setIntercept(double value) {
  details::SetFilterNumber<FEFuncComponent>(*this, "intercept", value);
}

double SVGComponentTransferFunctionElement::amplitude() const {
  return AuthoredFunction(*this, "amplitude").amplitude;
}

void SVGComponentTransferFunctionElement::setAmplitude(double value) {
  details::SetFilterNumber<FEFuncComponent>(*this, "amplitude", value);
}

double SVGComponentTransferFunctionElement::exponent() const {
  return AuthoredFunction(*this, "exponent").exponent;
}

void SVGComponentTransferFunctionElement::setExponent(double value) {
  details::SetFilterNumber<FEFuncComponent>(*this, "exponent", value);
}

double SVGComponentTransferFunctionElement::offset() const {
  return AuthoredFunction(*this, "offset").offset;
}

void SVGComponentTransferFunctionElement::setOffset(double value) {
  details::SetFilterNumber<FEFuncComponent>(*this, "offset", value);
}

}  // namespace donner::svg
