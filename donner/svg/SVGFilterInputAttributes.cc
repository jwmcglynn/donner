#include "donner/svg/SVGFilterInputAttributes.h"

#include <type_traits>

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {
namespace {

std::optional<RcString> NonEmptyAttribute(const SVGElement& element, std::string_view name) {
  std::optional<RcString> value = element.getAttribute(xml::XMLQualifiedNameRef(name));
  return value && !value->empty() ? value : std::nullopt;
}

std::optional<Vector2d> KernelUnitLength(const SVGElement& element) {
  const std::optional<RcString> value = element.getAttribute("kernelUnitLength");
  return value ? components::ParseKernelUnitLength(*value) : std::nullopt;
}

}  // namespace

template <typename Base>
std::optional<RcString> SVGFilterInput<Base>::in1() const {
  return NonEmptyAttribute(*this, "in");
}

template <typename Base>
void SVGFilterInput<Base>::setIn1(const std::optional<RcStringOrRef>& value) {
  if (value) {
    (void)this->setAttribute("in", *value);
  } else {
    this->removeAttribute("in");
  }
}

template class SVGFilterInput<SVGElement>;
template class SVGFilterInput<SVGFilterPrimitiveStandardAttributes>;

std::optional<RcString> SVGFilterTwoInputs::in2() const {
  return NonEmptyAttribute(*this, "in2");
}

void SVGFilterTwoInputs::setIn2(const std::optional<RcStringOrRef>& value) {
  if (value) {
    (void)setAttribute("in2", *value);
  } else {
    removeAttribute("in2");
  }
}

std::optional<double> SVGFilterKernelInput::kernelUnitLengthX() const {
  const std::optional<Vector2d> length = KernelUnitLength(*this);
  return length ? std::optional(length->x) : std::nullopt;
}

std::optional<double> SVGFilterKernelInput::kernelUnitLengthY() const {
  const std::optional<Vector2d> length = KernelUnitLength(*this);
  return length ? std::optional(length->y) : std::nullopt;
}

void SVGFilterKernelInput::setKernelUnitLength(double valueX, double valueY) {
  // No component stores the attribute, since it does not affect rendering.
  details::WriteFilterNumberPair(
      *this, "kernelUnitLength", valueX, valueY,
      [](const ElementAnchor&, DocumentWriteAccess&, std::string_view, std::string_view) {});
}

}  // namespace donner::svg
