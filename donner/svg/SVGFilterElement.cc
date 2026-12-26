#include "donner/svg/SVGFilterElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/filter/FilterComponent.h"

namespace donner::svg {
namespace {

using details::InvalidateComputedFilters;

Lengthd DefaultFilterX() {
  return Lengthd(-10.0, Lengthd::Unit::Percent);
}

Lengthd DefaultFilterY() {
  return Lengthd(-10.0, Lengthd::Unit::Percent);
}

Lengthd DefaultFilterWidth() {
  return Lengthd(120.0, Lengthd::Unit::Percent);
}

Lengthd DefaultFilterHeight() {
  return Lengthd(120.0, Lengthd::Unit::Percent);
}

}  // namespace

SVGFilterElement SVGFilterElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::Nonrenderable);
  handle.emplace<components::FilterComponent>();
  return SVGFilterElement(handle);
}

Lengthd SVGFilterElement::x() const {
  const auto* component = handle_.try_get<components::FilterComponent>();
  return component ? component->x.value_or(DefaultFilterX()) : DefaultFilterX();
}

Lengthd SVGFilterElement::y() const {
  const auto* component = handle_.try_get<components::FilterComponent>();
  return component ? component->y.value_or(DefaultFilterY()) : DefaultFilterY();
}

Lengthd SVGFilterElement::width() const {
  const auto* component = handle_.try_get<components::FilterComponent>();
  return component ? component->width.value_or(DefaultFilterWidth()) : DefaultFilterWidth();
}

Lengthd SVGFilterElement::height() const {
  const auto* component = handle_.try_get<components::FilterComponent>();
  return component ? component->height.value_or(DefaultFilterHeight()) : DefaultFilterHeight();
}

std::optional<RcString> SVGFilterElement::href() const {
  const auto* component = handle_.try_get<components::FilterComponent>();
  const std::optional<Reference> maybeHref = component ? component->href : std::nullopt;
  if (maybeHref.has_value()) {
    return maybeHref->href;
  } else {
    return std::nullopt;
  }
}

void SVGFilterElement::setX(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("x", value.toRcString());
}

void SVGFilterElement::setY(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("y", value.toRcString());
}

void SVGFilterElement::setWidth(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("width", value.toRcString());
}

void SVGFilterElement::setHeight(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("height", value.toRcString());
}

void SVGFilterElement::setHref(OptionalRef<RcStringOrRef> value) {
  if (value) {
    setHrefAttribute(std::string_view(value.value()));
  } else {
    setHrefAttribute(std::nullopt);
  }
}

FilterUnits SVGFilterElement::filterUnits() const {
  const auto* component = handle_.try_get<components::FilterComponent>();
  return component ? component->filterUnits.value_or(FilterUnits::Default) : FilterUnits::Default;
}

void SVGFilterElement::setFilterUnits(FilterUnits value) {
  (void)setAttribute("filterUnits",
                     value == FilterUnits::UserSpaceOnUse ? "userSpaceOnUse" : "objectBoundingBox");
}

PrimitiveUnits SVGFilterElement::primitiveUnits() const {
  const auto* component = handle_.try_get<components::FilterComponent>();
  return component ? component->primitiveUnits.value_or(PrimitiveUnits::Default)
                   : PrimitiveUnits::Default;
}

void SVGFilterElement::setPrimitiveUnits(PrimitiveUnits value) {
  (void)setAttribute("primitiveUnits", value == PrimitiveUnits::ObjectBoundingBox
                                           ? "objectBoundingBox"
                                           : "userSpaceOnUse");
}

}  // namespace donner::svg
