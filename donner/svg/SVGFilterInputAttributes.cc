#include "donner/svg/SVGFilterInputAttributes.h"

#include <type_traits>

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {
namespace {

using components::FilterInput;

std::optional<RcString> NonEmptyAttribute(const SVGElement& element, std::string_view name) {
  std::optional<RcString> value = element.getAttribute(xml::XMLQualifiedNameRef(name));
  return value && !value->empty() ? value : std::nullopt;
}

std::optional<FilterInput> ToFilterInput(const std::optional<RcStringOrRef>& value) {
  const std::string_view name = value ? std::string_view(*value) : std::string_view();
  return name.empty() ? std::nullopt : std::make_optional(FilterInput::FromAttribute(name));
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
  using Component =
      std::conditional_t<std::is_same_v<Base, SVGElement>, components::FEMergeNodeComponent,
                         components::FilterPrimitiveComponent>;

  DocumentMutationBatch mutation = this->handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  this->handle_.template get_or_emplace<Component>(access).in = ToFilterInput(value);
  if (value) {
    (void)this->setAttributeFromXMLMutation("in", *value);
  } else {
    this->removeAttributeFromXMLMutation("in");
  }
  details::InvalidateComputedFilters(this->handle_);
}

template class SVGFilterInput<SVGElement>;
template class SVGFilterInput<SVGFilterPrimitiveStandardAttributes>;

std::optional<RcString> SVGFilterTwoInputs::in2() const {
  return NonEmptyAttribute(*this, "in2");
}

void SVGFilterTwoInputs::setIn2(const std::optional<RcStringOrRef>& value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::FilterPrimitiveComponent>(access).in2 = ToFilterInput(value);
  if (value) {
    (void)setAttributeFromXMLMutation("in2", *value);
  } else {
    removeAttributeFromXMLMutation("in2");
  }
  details::InvalidateComputedFilters(handle_);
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
