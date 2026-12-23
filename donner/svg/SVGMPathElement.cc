#include "donner/svg/SVGMPathElement.h"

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
  return value ? value : getAttribute(xml::XMLQualifiedNameRef("xlink", "href"));
}

void SVGMPathElement::setHref(const std::optional<RcStringOrRef>& value) {
  if (value) {
    (void)setAttributeFromXMLMutation("href", *value);
  } else {
    removeAttributeFromXMLMutation("href");
  }
}

}  // namespace donner::svg
