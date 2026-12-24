#include "donner/svg/SVGViewElement.h"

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
  auto mutation = mutationScope([this]() { components::LayoutSystem().invalidate(handle_); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::ViewBoxComponent>(access).viewBox = viewBox;
}

std::optional<Box2d> SVGViewElement::viewBox() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* component = handle_.try_get<components::ViewBoxComponent>();
  return component ? component->viewBox : std::nullopt;
}

void SVGViewElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  auto mutation = mutationScope([this]() { components::LayoutSystem().invalidate(handle_); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::PreserveAspectRatioComponent>(access).preserveAspectRatio =
      preserveAspectRatio;
}

PreserveAspectRatio SVGViewElement::preserveAspectRatio() const {
  [[maybe_unused]] DocumentReadAccess access = handle_.readAccess();
  const auto* component = handle_.try_get<components::PreserveAspectRatioComponent>();
  return component ? component->preserveAspectRatio : PreserveAspectRatio();
}

}  // namespace donner::svg
