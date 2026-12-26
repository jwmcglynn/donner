#include "donner/svg/SVGRadialGradientElement.h"

#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/paint/RadialGradientComponent.h"

namespace donner::svg {

SVGRadialGradientElement SVGRadialGradientElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::Nonrenderable);
  handle.emplace<components::RadialGradientComponent>();
  return SVGRadialGradientElement(handle);
}

void SVGRadialGradientElement::setCx(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("cx", value->toRcString());
  } else {
    removeAttribute("cx");
  }
}

void SVGRadialGradientElement::setCy(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("cy", value->toRcString());
  } else {
    removeAttribute("cy");
  }
}

void SVGRadialGradientElement::setR(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("r", value->toRcString());
  } else {
    removeAttribute("r");
  }
}

void SVGRadialGradientElement::setFx(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("fx", value->toRcString());
  } else {
    removeAttribute("fx");
  }
}

void SVGRadialGradientElement::setFy(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("fy", value->toRcString());
  } else {
    removeAttribute("fy");
  }
}

void SVGRadialGradientElement::setFr(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("fr", value->toRcString());
  } else {
    removeAttribute("fr");
  }
}

std::optional<Lengthd> SVGRadialGradientElement::cx() const {
  const auto* component = handle_.try_get<components::RadialGradientComponent>();
  return component ? component->cx : std::nullopt;
}

std::optional<Lengthd> SVGRadialGradientElement::cy() const {
  const auto* component = handle_.try_get<components::RadialGradientComponent>();
  return component ? component->cy : std::nullopt;
}

std::optional<Lengthd> SVGRadialGradientElement::r() const {
  const auto* component = handle_.try_get<components::RadialGradientComponent>();
  return component ? component->r : std::nullopt;
}

std::optional<Lengthd> SVGRadialGradientElement::fx() const {
  const auto* component = handle_.try_get<components::RadialGradientComponent>();
  return component ? component->fx : std::nullopt;
}

std::optional<Lengthd> SVGRadialGradientElement::fy() const {
  const auto* component = handle_.try_get<components::RadialGradientComponent>();
  return component ? component->fy : std::nullopt;
}

std::optional<Lengthd> SVGRadialGradientElement::fr() const {
  const auto* component = handle_.try_get<components::RadialGradientComponent>();
  return component ? component->fr : std::nullopt;
}

}  // namespace donner::svg
