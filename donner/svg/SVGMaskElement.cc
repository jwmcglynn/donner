#include "donner/svg/SVGMaskElement.h"

#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

SVGMaskElement SVGMaskElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::MaskComponent>();

  auto& renderingBehavior = handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::ShadowOnlyChildren);
  renderingBehavior.inheritsParentTransform = false;
  renderingBehavior.appliesSelfTransform = false;

  return SVGMaskElement(handle);
}

MaskUnits SVGMaskElement::maskUnits() const {
  const auto* component = handle_.try_get<components::MaskComponent>();
  return component ? component->maskUnits : components::MaskComponent().maskUnits;
}

void SVGMaskElement::setMaskUnits(MaskUnits value) {
  (void)setAttribute("maskUnits",
                     value == MaskUnits::UserSpaceOnUse ? "userSpaceOnUse" : "objectBoundingBox");
}

MaskContentUnits SVGMaskElement::maskContentUnits() const {
  const auto* component = handle_.try_get<components::MaskComponent>();
  return component ? component->maskContentUnits : components::MaskComponent().maskContentUnits;
}

void SVGMaskElement::setMaskContentUnits(MaskContentUnits value) {
  (void)setAttribute("maskContentUnits", value == MaskContentUnits::ObjectBoundingBox
                                             ? "objectBoundingBox"
                                             : "userSpaceOnUse");
}

void SVGMaskElement::setX(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("x", value->toRcString());
  } else {
    removeAttribute("x");
  }
}

void SVGMaskElement::setY(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("y", value->toRcString());
  } else {
    removeAttribute("y");
  }
}

void SVGMaskElement::setWidth(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("width", value->toRcString());
  } else {
    removeAttribute("width");
  }
}

void SVGMaskElement::setHeight(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("height", value->toRcString());
  } else {
    removeAttribute("height");
  }
}

std::optional<Lengthd> SVGMaskElement::x() const {
  const auto* component = handle_.try_get<components::MaskComponent>();
  return component ? component->x : std::nullopt;
}

std::optional<Lengthd> SVGMaskElement::y() const {
  const auto* component = handle_.try_get<components::MaskComponent>();
  return component ? component->y : std::nullopt;
}

std::optional<Lengthd> SVGMaskElement::width() const {
  const auto* component = handle_.try_get<components::MaskComponent>();
  return component ? component->width : std::nullopt;
}

std::optional<Lengthd> SVGMaskElement::height() const {
  const auto* component = handle_.try_get<components::MaskComponent>();
  return component ? component->height : std::nullopt;
}

}  // namespace donner::svg
