#include "donner/svg/SVGViewElement.h"

#include "donner/base/FormatNumber.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"

namespace donner::svg {

SVGViewElement SVGViewElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  // A view only describes how to display the document: it and its children are never rendered.
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::Nonrenderable);
  // Stores the values in the viewport components; a view does not establish a viewport itself.
  // It has no `PreserveAspectRatioComponent` until it specifies a value.
  handle.emplace<components::ViewBoxComponent>();
  return SVGViewElement(handle);
}

void SVGViewElement::setViewBox(OptionalRef<Box2d> viewBox) {
  if (viewBox) {
    if (!details::IsFiniteBox(*viewBox)) {
      return;
    }
    const Vector2d size = viewBox->size();
    const RcString value = RcString::fromFormat(
        "{} {} {} {}", donner::detail::FormatNumberForSVG(viewBox->topLeft.x),
        donner::detail::FormatNumberForSVG(viewBox->topLeft.y),
        donner::detail::FormatNumberForSVG(size.x), donner::detail::FormatNumberForSVG(size.y));
    (void)setAttribute("viewBox", value);
  } else {
    removeAttribute("viewBox");
  }
}

std::optional<Box2d> SVGViewElement::viewBox() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* component = handle_.try_get<components::ViewBoxComponent>();
  return component ? component->viewBox : std::nullopt;
}

void SVGViewElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  (void)setAttribute("preserveAspectRatio", preserveAspectRatio.toAttributeValue());
}

PreserveAspectRatio SVGViewElement::preserveAspectRatio() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* component = handle_.try_get<components::PreserveAspectRatioComponent>();
  return component ? component->preserveAspectRatio : PreserveAspectRatio();
}

}  // namespace donner::svg
