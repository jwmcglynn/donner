#include "donner/svg/SVGFEImageElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"

namespace donner::svg {

SVGFEImageElement SVGFEImageElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEImageComponent>();
  handle.emplace<components::ImageComponent>();
  return SVGFEImageElement(handle);
}

RcString SVGFEImageElement::href() const {
  std::optional<RcString> value = getAttribute("href");
  if (!value) {
    value = getAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
  }
  return value.value_or(RcString());
}

void SVGFEImageElement::setHref(const RcStringOrRef& value) {
  (void)setAttribute("href", value);
}

PreserveAspectRatio SVGFEImageElement::preserveAspectRatio() const {
  return details::ParseAuthoredAttribute<components::FEImageComponent>(*this, "preserveAspectRatio")
      .preserveAspectRatio;
}

void SVGFEImageElement::setPreserveAspectRatio(const PreserveAspectRatio& value) {
  (void)setAttribute("preserveAspectRatio", value.toAttributeValue());
}

}  // namespace donner::svg
