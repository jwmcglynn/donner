#include "donner/svg/SVGClipPathElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

SVGClipPathElement SVGClipPathElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::ClipPathComponent>();
  handle
      .emplace<components::RenderingBehaviorComponent>(components::RenderingBehavior::Nonrenderable)
      .inheritsParentTransform = false;
  return SVGClipPathElement(handle);
}

ClipPathUnits SVGClipPathElement::clipPathUnits() const {
  const auto* component = handle_.try_get<components::ClipPathComponent>();
  return component ? component->clipPathUnits.value_or(ClipPathUnits::Default)
                   : ClipPathUnits::Default;
}

void SVGClipPathElement::setClipPathUnits(ClipPathUnits value) {
  (void)setAttribute("clipPathUnits", value == ClipPathUnits::ObjectBoundingBox
                                          ? "objectBoundingBox"
                                          : "userSpaceOnUse");
}

Transform2d SVGClipPathElement::transform() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle_.registry());
  return components::LayoutSystem().getRawEntityFromParentTransform(handle_);
}

std::vector<TransformFunction> SVGClipPathElement::transformList() const {
  return transformListAttribute("transform");
}

bool SVGClipPathElement::setTransformList(const std::vector<TransformFunction>& functions) {
  return setTransformListAttribute("transform", functions);
}

}  // namespace donner::svg
