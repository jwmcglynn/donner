#include "donner/svg/SVGFEImageElement.h"

#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"

namespace donner::svg {
namespace {

/// Points the element at the image \p href, and drops the loaded one if it is another image.
void ApplyHref(const ElementAnchor& handle, DocumentWriteAccess& access, std::string_view /*name*/,
               std::string_view href) {
  handle.get<components::FEImageComponent>(access).href = RcString(href);

  // The resource loader reads the URL from ImageComponent.
  const EntityHandle entity = handle;
  auto& image = entity.get_or_emplace<components::ImageComponent>();
  if (image.href != href) {
    image.href = RcString(href);
    entity.remove<components::LoadedImageComponent, components::LoadedSVGImageComponent>();
  }
  if (href.empty()) {
    entity.remove<components::ImageComponent>();
  }
}

}  // namespace

SVGFEImageElement SVGFEImageElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEImageComponent>();
  handle.emplace<components::ImageComponent>();
  return SVGFEImageElement(handle);
}

RcString SVGFEImageElement::href() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  std::optional<RcString> value = getAttribute("href");
  if (!value) {
    if (const auto* attributes = handle_.try_get<donner::components::AttributesComponent>()) {
      value = xml::components::FindXLinkAttribute(*handle_.registry(), handle_.entity(),
                                                  *attributes, "href");
    }
  }
  return value.value_or(RcString());
}

void SVGFEImageElement::setHref(const RcStringOrRef& value) {
  details::WriteFilterAttribute(*this, "href", value, &ApplyHref);
}

PreserveAspectRatio SVGFEImageElement::preserveAspectRatio() const {
  return details::ParseAuthoredAttribute<components::FEImageComponent>(*this, "preserveAspectRatio")
      .preserveAspectRatio;
}

void SVGFEImageElement::setPreserveAspectRatio(const PreserveAspectRatio& value) {
  details::SetFilterKeyword<components::FEImageComponent>(*this, "preserveAspectRatio",
                                                          value.toAttributeValue());
}

}  // namespace donner::svg
