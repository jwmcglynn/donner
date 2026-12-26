#include "donner/svg/SVGFEOffsetElement.h"

#include <cmath>

#include "donner/base/FormatNumber.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEOffsetElement SVGFEOffsetElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEOffsetComponent>();
  return SVGFEOffsetElement(handle);
}

double SVGFEOffsetElement::dx() const {
  const auto* component = handle_.try_get<components::FEOffsetComponent>();
  return component ? component->dx : components::FEOffsetComponent().dx;
}

double SVGFEOffsetElement::dy() const {
  const auto* component = handle_.try_get<components::FEOffsetComponent>();
  return component ? component->dy : components::FEOffsetComponent().dy;
}

void SVGFEOffsetElement::setOffset(double dx, double dy) {
  if (!std::isfinite(dx) || !std::isfinite(dy)) {
    return;
  }
  DocumentMutationBatch mutation = handle_.mutationBatch();
  (void)setAttribute("dx", donner::detail::FormatNumberForSVG(dx));
  (void)setAttribute("dy", donner::detail::FormatNumberForSVG(dy));
}

}  // namespace donner::svg
