#include "donner/svg/SVGFilterPrimitiveStandardAttributes.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {
namespace {

Lengthd DefaultFilterPrimitiveX() {
  return Lengthd(-10.0, Lengthd::Unit::Percent);
}

Lengthd DefaultFilterPrimitiveY() {
  return Lengthd(-10.0, Lengthd::Unit::Percent);
}

Lengthd DefaultFilterPrimitiveWidth() {
  return Lengthd(120.0, Lengthd::Unit::Percent);
}

Lengthd DefaultFilterPrimitiveHeight() {
  return Lengthd(120.0, Lengthd::Unit::Percent);
}

}  // namespace

SVGFilterPrimitiveStandardAttributes::SVGFilterPrimitiveStandardAttributes(EntityHandle handle)
    : SVGElement(handle) {
  handle.emplace<components::FilterPrimitiveComponent>();
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::Nonrenderable);
}

void SVGFilterPrimitiveStandardAttributes::invalidateFilter() const {
  details::InvalidateComputedFilters(handle_);
}

Lengthd SVGFilterPrimitiveStandardAttributes::x() const {
  const auto* component = handle_.try_get<components::FilterPrimitiveComponent>();
  return component ? component->x.value_or(DefaultFilterPrimitiveX()) : DefaultFilterPrimitiveX();
}

Lengthd SVGFilterPrimitiveStandardAttributes::y() const {
  const auto* component = handle_.try_get<components::FilterPrimitiveComponent>();
  return component ? component->y.value_or(DefaultFilterPrimitiveY()) : DefaultFilterPrimitiveY();
}

Lengthd SVGFilterPrimitiveStandardAttributes::width() const {
  const auto* component = handle_.try_get<components::FilterPrimitiveComponent>();
  return component ? component->width.value_or(DefaultFilterPrimitiveWidth())
                   : DefaultFilterPrimitiveWidth();
}

Lengthd SVGFilterPrimitiveStandardAttributes::height() const {
  const auto* component = handle_.try_get<components::FilterPrimitiveComponent>();
  return component ? component->height.value_or(DefaultFilterPrimitiveHeight())
                   : DefaultFilterPrimitiveHeight();
}

void SVGFilterPrimitiveStandardAttributes::setX(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("x", value.toRcString());
}

void SVGFilterPrimitiveStandardAttributes::setY(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("y", value.toRcString());
}

void SVGFilterPrimitiveStandardAttributes::setWidth(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("width", value.toRcString());
}

void SVGFilterPrimitiveStandardAttributes::setHeight(const Lengthd& value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("height", value.toRcString());
}

std::optional<RcString> SVGFilterPrimitiveStandardAttributes::result() const {
  const auto* component = handle_.try_get<components::FilterPrimitiveComponent>();
  return component ? component->result : std::nullopt;
}

void SVGFilterPrimitiveStandardAttributes::setResult(const RcStringOrRef& value) {
  (void)setAttribute("result", value);
}

}  // namespace donner::svg
