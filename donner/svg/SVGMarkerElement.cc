#include "donner/svg/SVGMarkerElement.h"

#include "donner/base/FormatNumber.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

SVGMarkerElement SVGMarkerElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::MarkerComponent>();
  handle
      .emplace<components::RenderingBehaviorComponent>(
          components::RenderingBehavior::ShadowOnlyChildren)
      .inheritsParentTransform = false;
  handle.emplace<components::ViewBoxComponent>();
  handle.emplace<components::PreserveAspectRatioComponent>();
  return SVGMarkerElement(handle);
}

void SVGMarkerElement::setViewBox(OptionalRef<Box2d> viewBox) {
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

std::optional<Box2d> SVGMarkerElement::viewBox() const {
  const auto* component = handle_.try_get<components::ViewBoxComponent>();
  return component ? component->viewBox : std::nullopt;
}

void SVGMarkerElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  (void)setAttribute("preserveAspectRatio", preserveAspectRatio.toAttributeValue());
}

PreserveAspectRatio SVGMarkerElement::preserveAspectRatio() const {
  const auto* component = handle_.try_get<components::PreserveAspectRatioComponent>();
  return component ? component->preserveAspectRatio : PreserveAspectRatio();
}

void SVGMarkerElement::setMarkerWidth(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("markerWidth", value.toRcString());
}

Lengthd SVGMarkerElement::markerWidth() const {
  const auto* component = handle_.try_get<components::MarkerComponent>();
  return component ? component->markerWidth : components::MarkerComponent().markerWidth;
}

void SVGMarkerElement::setMarkerHeight(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("markerHeight", value.toRcString());
}

Lengthd SVGMarkerElement::markerHeight() const {
  const auto* component = handle_.try_get<components::MarkerComponent>();
  return component ? component->markerHeight : components::MarkerComponent().markerHeight;
}

void SVGMarkerElement::setRefX(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("refX", value.toRcString());
}

Lengthd SVGMarkerElement::refX() const {
  const auto* component = handle_.try_get<components::MarkerComponent>();
  return component ? component->refX : components::MarkerComponent().refX;
}

void SVGMarkerElement::setRefY(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("refY", value.toRcString());
}

Lengthd SVGMarkerElement::refY() const {
  const auto* component = handle_.try_get<components::MarkerComponent>();
  return component ? component->refY : components::MarkerComponent().refY;
}

MarkerUnits SVGMarkerElement::markerUnits() const {
  const auto* component = handle_.try_get<components::MarkerComponent>();
  return component ? component->markerUnits : components::MarkerComponent().markerUnits;
}

void SVGMarkerElement::setMarkerUnits(MarkerUnits value) {
  (void)setAttribute("markerUnits",
                     value == MarkerUnits::UserSpaceOnUse ? "userSpaceOnUse" : "strokeWidth");
}

void SVGMarkerElement::setOrient(MarkerOrient value) {
  if (value.type() == MarkerOrient::Type::Auto) {
    (void)setAttribute("orient", "auto");
  } else if (value.type() == MarkerOrient::Type::AutoStartReverse) {
    (void)setAttribute("orient", "auto-start-reverse");
  } else {
    const double degrees =
        value.computeAngleRadians(Vector2d(1.0, 0.0)) * MathConstants<double>::kRadToDeg;
    if (!details::IsFiniteNumber(degrees)) {
      return;
    }
    (void)setAttribute("orient", donner::detail::FormatNumberForSVG(degrees));
  }
}

MarkerOrient SVGMarkerElement::orient() const {
  const auto* component = handle_.try_get<components::MarkerComponent>();
  return component ? component->orient : components::MarkerComponent().orient;
}

}  // namespace donner::svg
