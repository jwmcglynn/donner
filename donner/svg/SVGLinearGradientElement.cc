#include "donner/svg/SVGLinearGradientElement.h"

#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/paint/LinearGradientComponent.h"

namespace donner::svg {

SVGLinearGradientElement SVGLinearGradientElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::Nonrenderable);
  handle.emplace<components::LinearGradientComponent>();
  return SVGLinearGradientElement(handle);
}

void SVGLinearGradientElement::setX1(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("x1", value->toRcString());
  } else {
    removeAttribute("x1");
  }
}

void SVGLinearGradientElement::setY1(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("y1", value->toRcString());
  } else {
    removeAttribute("y1");
  }
}

void SVGLinearGradientElement::setX2(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("x2", value->toRcString());
  } else {
    removeAttribute("x2");
  }
}

void SVGLinearGradientElement::setY2(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("y2", value->toRcString());
  } else {
    removeAttribute("y2");
  }
}

std::optional<Lengthd> SVGLinearGradientElement::x1() const {
  const auto* component = handle_.try_get<components::LinearGradientComponent>();
  return component ? component->x1 : std::nullopt;
}

std::optional<Lengthd> SVGLinearGradientElement::y1() const {
  const auto* component = handle_.try_get<components::LinearGradientComponent>();
  return component ? component->y1 : std::nullopt;
}

std::optional<Lengthd> SVGLinearGradientElement::x2() const {
  const auto* component = handle_.try_get<components::LinearGradientComponent>();
  return component ? component->x2 : std::nullopt;
}

std::optional<Lengthd> SVGLinearGradientElement::y2() const {
  const auto* component = handle_.try_get<components::LinearGradientComponent>();
  return component ? component->y2 : std::nullopt;
}

}  // namespace donner::svg
