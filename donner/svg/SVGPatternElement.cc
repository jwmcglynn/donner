#include "donner/svg/SVGPatternElement.h"

#include "donner/base/FormatNumber.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

SVGPatternElement SVGPatternElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);

  auto& renderingBehavior = handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::ShadowOnlyChildren);
  renderingBehavior.inheritsParentTransform = false;
  renderingBehavior.appliesSelfTransform = false;

  handle.emplace<components::PatternComponent>();
  handle.emplace<components::ViewBoxComponent>();
  handle.emplace<components::PreserveAspectRatioComponent>();
  return SVGPatternElement(handle);
}

std::optional<Box2d> SVGPatternElement::viewBox() const {
  const auto* component = handle_.try_get<components::ViewBoxComponent>();
  return component ? component->viewBox : std::nullopt;
}

PreserveAspectRatio SVGPatternElement::preserveAspectRatio() const {
  const auto* component = handle_.try_get<components::PreserveAspectRatioComponent>();
  return component ? component->preserveAspectRatio : PreserveAspectRatio();
}

Lengthd SVGPatternElement::x() const {
  const auto* component = handle_.try_get<components::PatternComponent>();
  return component ? component->sizeProperties.x.get().value()
                   : components::PatternComponent().sizeProperties.x.get().value();
}

Lengthd SVGPatternElement::y() const {
  const auto* component = handle_.try_get<components::PatternComponent>();
  return component ? component->sizeProperties.y.get().value()
                   : components::PatternComponent().sizeProperties.y.get().value();
}

std::optional<Lengthd> SVGPatternElement::width() const {
  const auto* component = handle_.try_get<components::PatternComponent>();
  return component ? component->sizeProperties.width.get() : std::nullopt;
}

std::optional<Lengthd> SVGPatternElement::height() const {
  const auto* component = handle_.try_get<components::PatternComponent>();
  return component ? component->sizeProperties.height.get() : std::nullopt;
}

PatternUnits SVGPatternElement::patternUnits() const {
  const auto* component = handle_.try_get<components::PatternComponent>();
  return component ? component->patternUnits.value_or(PatternUnits::Default)
                   : PatternUnits::Default;
}

PatternContentUnits SVGPatternElement::patternContentUnits() const {
  const auto* component = handle_.try_get<components::PatternComponent>();
  return component ? component->patternContentUnits.value_or(PatternContentUnits::Default)
                   : PatternContentUnits::Default;
}

Transform2d SVGPatternElement::patternTransform() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  return components::LayoutSystem().getRawEntityFromParentTransform(handle_);
}

std::optional<RcString> SVGPatternElement::href() const {
  const auto* component = handle_.try_get<components::PatternComponent>();
  const std::optional<Reference> maybeHref = component ? component->href : std::nullopt;
  if (maybeHref) {
    return maybeHref.value().href;
  } else {
    return std::nullopt;
  }
}

void SVGPatternElement::setViewBox(OptionalRef<Box2d> viewBox) {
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

void SVGPatternElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  (void)setAttribute("preserveAspectRatio", preserveAspectRatio.toAttributeValue());
}

void SVGPatternElement::setX(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("x", value.toRcString());
}

void SVGPatternElement::setY(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("y", value.toRcString());
}

void SVGPatternElement::setWidth(OptionalRef<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("width", value->toRcString());
  } else {
    removeAttribute("width");
  }
}

void SVGPatternElement::setHeight(OptionalRef<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("height", value->toRcString());
  } else {
    removeAttribute("height");
  }
}

void SVGPatternElement::setPatternUnits(PatternUnits value) {
  (void)setAttribute("patternUnits", value == PatternUnits::UserSpaceOnUse ? "userSpaceOnUse"
                                                                           : "objectBoundingBox");
}

void SVGPatternElement::setPatternContentUnits(PatternContentUnits value) {
  (void)setAttribute("patternContentUnits", value == PatternContentUnits::ObjectBoundingBox
                                                ? "objectBoundingBox"
                                                : "userSpaceOnUse");
}

void SVGPatternElement::setPatternTransform(Transform2d transform) {
  if (!details::IsFiniteTransform(transform)) {
    return;
  }
  const RcString serialized = toSVGTransformString(transform);
  (void)setAttribute("patternTransform",
                     serialized.empty() ? RcString("matrix(1 0 0 1 0 0)") : serialized);
}

std::vector<TransformFunction> SVGPatternElement::patternTransformList() const {
  return transformListAttribute("patternTransform");
}

bool SVGPatternElement::setPatternTransformList(const std::vector<TransformFunction>& functions) {
  return setTransformListAttribute("patternTransform", functions);
}

void SVGPatternElement::setHref(OptionalRef<RcStringOrRef> value) {
  if (value) {
    setHrefAttribute(std::string_view(value.value()));
  } else {
    setHrefAttribute(std::nullopt);
  }
}

}  // namespace donner::svg
