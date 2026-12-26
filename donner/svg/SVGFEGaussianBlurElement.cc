#include "donner/svg/SVGFEGaussianBlurElement.h"

#include <cmath>

#include "donner/base/FormatNumber.h"
#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEGaussianBlurElement SVGFEGaussianBlurElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEGaussianBlurComponent>();
  return SVGFEGaussianBlurElement(handle);
}

double SVGFEGaussianBlurElement::stdDeviationX() const {
  const auto* component = handle_.try_get<components::FEGaussianBlurComponent>();
  return component ? component->stdDeviationX : components::FEGaussianBlurComponent().stdDeviationX;
}

double SVGFEGaussianBlurElement::stdDeviationY() const {
  const auto* component = handle_.try_get<components::FEGaussianBlurComponent>();
  return component ? component->stdDeviationY : components::FEGaussianBlurComponent().stdDeviationY;
}

void SVGFEGaussianBlurElement::setStdDeviation(double valueX, double valueY) {
  if (!std::isfinite(valueX) || !std::isfinite(valueY)) {
    return;
  }
  if (valueX == valueY) {
    (void)setAttribute("stdDeviation", donner::detail::FormatNumberForSVG(valueX));
  } else {
    const RcString value = RcString::fromFormat("{} {}", donner::detail::FormatNumberForSVG(valueX),
                                                donner::detail::FormatNumberForSVG(valueY));
    (void)setAttribute("stdDeviation", value);
  }
}

FilterEdgeMode SVGFEGaussianBlurElement::edgeMode() const {
  return details::ParseAuthoredAttribute<components::FEGaussianBlurComponent>(*this, "edgeMode")
      .edgeMode;
}

void SVGFEGaussianBlurElement::setEdgeMode(FilterEdgeMode value) {
  details::SetFilterKeyword<components::FEGaussianBlurComponent>(
      *this, "edgeMode", KeywordFromEnum(kFilterEdgeModeKeywords, value));
}

}  // namespace donner::svg
