#include "donner/svg/SVGSymbolElement.h"

#include "donner/base/FormatNumber.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

SVGSymbolElement SVGSymbolElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  // Set the rendering behavior for a symbol, which is not rendered directly.
  auto& renderingBehavior = handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::ShadowOnlyChildren);
  // The resvg suite targets SVG 1.1, where `<symbol>` cannot carry a `transform` - it is
  // ignored. (SVG 2 allows it; revisit if the suite moves to SVG 2 semantics.)
  renderingBehavior.appliesSelfTransform = false;
  handle.emplace<components::ViewBoxComponent>();
  handle.emplace<components::PreserveAspectRatioComponent>();
  handle.emplace<components::SymbolComponent>();
  handle.emplace<components::SizedElementComponent>().canOverrideWidthHeightForSymbol = true;
  return SVGSymbolElement(handle);
}

void SVGSymbolElement::setViewBox(OptionalRef<Box2d> viewBox) {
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

std::optional<Box2d> SVGSymbolElement::viewBox() const {
  const auto* component = handle_.try_get<components::ViewBoxComponent>();
  return component ? component->viewBox : std::nullopt;
}

void SVGSymbolElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  (void)setAttribute("preserveAspectRatio", preserveAspectRatio.toAttributeValue());
}

PreserveAspectRatio SVGSymbolElement::preserveAspectRatio() const {
  const auto* component = handle_.try_get<components::PreserveAspectRatioComponent>();
  return component ? component->preserveAspectRatio : PreserveAspectRatio();
}

void SVGSymbolElement::setX(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("x", value.toRcString());
}

Lengthd SVGSymbolElement::x() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.x.get().value()
                   : components::SizedElementComponent().properties.x.get().value();
}

void SVGSymbolElement::setY(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("y", value.toRcString());
}

Lengthd SVGSymbolElement::y() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.y.get().value()
                   : components::SizedElementComponent().properties.y.get().value();
}

void SVGSymbolElement::setWidth(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("width", value->toRcString());
  } else {
    removeAttribute("width");
  }
}

std::optional<Lengthd> SVGSymbolElement::width() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.width.get() : std::nullopt;
}

void SVGSymbolElement::setHeight(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("height", value->toRcString());
  } else {
    removeAttribute("height");
  }
}

std::optional<Lengthd> SVGSymbolElement::height() const {
  const auto* component = handle_.try_get<components::SizedElementComponent>();
  return component ? component->properties.height.get() : std::nullopt;
}

void SVGSymbolElement::setRefX(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("refX", value.toRcString());
}

Lengthd SVGSymbolElement::refX() const {
  const auto* component = handle_.try_get<components::SymbolComponent>();
  return component ? component->refX : components::SymbolComponent().refX;
}

void SVGSymbolElement::setRefY(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("refY", value.toRcString());
}

Lengthd SVGSymbolElement::refY() const {
  const auto* component = handle_.try_get<components::SymbolComponent>();
  return component ? component->refY : components::SymbolComponent().refY;
}

}  // namespace donner::svg
