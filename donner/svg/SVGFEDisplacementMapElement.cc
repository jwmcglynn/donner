#include "donner/svg/SVGFEDisplacementMapElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEDisplacementMapElement SVGFEDisplacementMapElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEDisplacementMapComponent>();
  return SVGFEDisplacementMapElement(handle);
}

double SVGFEDisplacementMapElement::scale() const {
  return details::ParseAuthoredAttribute<components::FEDisplacementMapComponent>(*this, "scale")
      .scale;
}

void SVGFEDisplacementMapElement::setScale(double value) {
  details::SetFilterNumber<components::FEDisplacementMapComponent>(*this, "scale", value);
}

ChannelSelector SVGFEDisplacementMapElement::xChannelSelector() const {
  return details::ParseAuthoredAttribute<components::FEDisplacementMapComponent>(*this,
                                                                                 "xChannelSelector")
      .xChannelSelector;
}

void SVGFEDisplacementMapElement::setXChannelSelector(ChannelSelector value) {
  details::SetFilterKeyword<components::FEDisplacementMapComponent>(
      *this, "xChannelSelector", KeywordFromEnum(kChannelSelectorKeywords, value));
}

ChannelSelector SVGFEDisplacementMapElement::yChannelSelector() const {
  return details::ParseAuthoredAttribute<components::FEDisplacementMapComponent>(*this,
                                                                                 "yChannelSelector")
      .yChannelSelector;
}

void SVGFEDisplacementMapElement::setYChannelSelector(ChannelSelector value) {
  details::SetFilterKeyword<components::FEDisplacementMapComponent>(
      *this, "yChannelSelector", KeywordFromEnum(kChannelSelectorKeywords, value));
}

}  // namespace donner::svg
