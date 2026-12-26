#include "donner/svg/SVGImageElement.h"

#include <tuple>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/ComputedGeometryQuery.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SizedElementAttributes.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {
namespace {

using components::SizedElementProperties;

}  // namespace

SVGImageElement SVGImageElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::SizedElementComponent>();
  handle.emplace<components::PreserveAspectRatioComponent>();
  return SVGImageElement(handle);
}

void SVGImageElement::setHref(RcStringOrRef value) {
  (void)setAttribute("href", value);
}

RcString SVGImageElement::href() const {
  const auto* component = handle_.try_get<components::ImageComponent>();
  return component ? component->href : "";
}

void SVGImageElement::setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio) {
  (void)setAttribute("preserveAspectRatio", preserveAspectRatio.toAttributeValue());
}

PreserveAspectRatio SVGImageElement::preserveAspectRatio() const {
  const auto* component = handle_.try_get<components::PreserveAspectRatioComponent>();
  return component ? component->preserveAspectRatio : PreserveAspectRatio();
}

void SVGImageElement::setX(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("x", value.toRcString());
}

void SVGImageElement::setY(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("y", value.toRcString());
}

void SVGImageElement::setWidth(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("width", value->toRcString());
  } else {
    removeAttribute("width");
  }
}

void SVGImageElement::setHeight(std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)setAttribute("height", value->toRcString());
  } else {
    removeAttribute("height");
  }
}

Lengthd SVGImageElement::x() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGImageElement::y() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGImageElement::width() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGImageElement::height() const {
  return details::GetSizedElementLength(handle_, &SizedElementProperties::height);
}

Lengthd SVGImageElement::computedX() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::x).value();
}

Lengthd SVGImageElement::computedY() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::y).value();
}

std::optional<Lengthd> SVGImageElement::computedWidth() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::width);
}

std::optional<Lengthd> SVGImageElement::computedHeight() const {
  return details::GetComputedSizedElementLength(handle_, &SizedElementProperties::height);
}

std::optional<Box2d> SVGImageElement::computedBounds() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  const FontMetrics fontMetrics = details::PrepareComputedGeometryQuery(handle_);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const auto& style = components::StyleSystem().computeStyle(handle_, disabledSink);
  if (style.properties()->display.get().value() == Display::None) {
    return std::nullopt;
  }
  const auto& computed = components::LayoutSystem().createComputedSizedElementComponentWithStyle(
      handle_, style, fontMetrics, disabledSink);
  return computed.bounds.isEmpty() ? std::nullopt : std::optional<Box2d>(computed.bounds);
}

std::optional<Box2d> SVGImageElement::worldBounds() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  std::ignore = computedBounds();
  const std::optional<Box2d> bounds = components::ShapeSystem().getShapeWorldBounds(handle_);
  if (!bounds.has_value() || bounds->isEmpty()) {
    return std::nullopt;
  }
  return bounds;
}

}  // namespace donner::svg
