#include "donner/svg/SVGMPathElement.h"

#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/animation/AnimateMotionComponent.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"

namespace donner::svg {

SVGMPathElement SVGMPathElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::Nonrenderable);
  handle.emplace<components::MPathComponent>();
  return SVGMPathElement(handle);
}

std::optional<RcString> SVGMPathElement::href() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  std::optional<RcString> value = getAttribute("href");
  if (value) {
    return value;
  }
  const auto* attributes = handle_.try_get<donner::components::AttributesComponent>();
  return attributes ? xml::components::FindXLinkAttribute(*handle_.registry(), handle_.entity(),
                                                          *attributes, "href")
                    : std::nullopt;
}

void SVGMPathElement::setHref(const std::optional<RcStringOrRef>& value) {
  if (value) {
    (void)setAttributeFromXMLMutation("href", *value);
  } else {
    removeAttributeFromXMLMutation("href");
  }
}

}  // namespace donner::svg
