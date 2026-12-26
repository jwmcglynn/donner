#include "donner/svg/SVGTextPositioningElement.h"

#include <cmath>
#include <string>

#include "donner/base/FormatNumber.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/parser/ListParser.h"

namespace donner::svg {
namespace {

/// A copy of the \p member list of \p handle's positions, or an empty list if it has none.
template <typename Handle, typename T>
SmallVector<T, 1> CopyPositionList(
    const Handle& handle, SmallVector<T, 1> components::TextPositioningComponent::* member) {
  [[maybe_unused]] DocumentReadAccess access = handle.readAccess();
  const auto* component = handle.template try_get<components::TextPositioningComponent>();
  return component ? component->*member : SmallVector<T, 1>();
}

/// The first value of the \p member list of \p handle's positions.
template <typename Handle, typename T>
std::optional<T> FirstPosition(const Handle& handle,
                               SmallVector<T, 1> components::TextPositioningComponent::* member) {
  [[maybe_unused]] DocumentReadAccess access = handle.readAccess();
  const auto* component = handle.template try_get<components::TextPositioningComponent>();
  if (!component || (component->*member).empty()) {
    return std::nullopt;
  }
  return (component->*member)[0];
}

std::string FormatLengthList(const SmallVector<Lengthd, 1>& values) {
  std::string text;
  for (const Lengthd& value : values) {
    if (!text.empty()) {
      text += ' ';
    }
    text += value.toRcString().str();
  }
  return text;
}

std::string FormatDoubleList(const SmallVector<double, 1>& values) {
  std::string text;
  for (const double value : values) {
    if (!text.empty()) {
      text += ' ';
    }
    text += donner::detail::FormatNumberForSVG(value);
  }
  return text;
}

void SetOptionalLengthAttr(SVGElement& element, std::string_view name,
                           std::optional<Lengthd> value) {
  if (value) {
    if (!details::IsFiniteLength(*value)) {
      return;
    }
    (void)element.setAttribute(xml::XMLQualifiedNameRef(name), value->toRcString());
  } else {
    element.removeAttribute(xml::XMLQualifiedNameRef(name));
  }
}

void SetLengthListAttr(SVGElement& element, std::string_view name,
                       const SmallVector<Lengthd, 1>& values) {
  if (values.size() > parser::ListParser::kMaximumItems || !details::AllFiniteLengths(values)) {
    return;
  }
  if (values.empty()) {
    element.removeAttribute(xml::XMLQualifiedNameRef(name));
  } else {
    (void)element.setAttribute(xml::XMLQualifiedNameRef(name), FormatLengthList(values));
  }
}

}  // namespace

SVGTextPositioningElement::SVGTextPositioningElement(EntityHandle handle)
    : SVGTextContentElement(handle) {
  handle.emplace<components::TextPositioningComponent>();
}

void SVGTextPositioningElement::setX(std::optional<Lengthd> value) {
  SetOptionalLengthAttr(*this, "x", value);
}

void SVGTextPositioningElement::setXList(SmallVector<Lengthd, 1>&& value) {
  SetLengthListAttr(*this, "x", value);
}

std::optional<Lengthd> SVGTextPositioningElement::x() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::x);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::xList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::x);
}

void SVGTextPositioningElement::setY(std::optional<Lengthd> value) {
  SetOptionalLengthAttr(*this, "y", value);
}

void SVGTextPositioningElement::setYList(SmallVector<Lengthd, 1>&& value) {
  SetLengthListAttr(*this, "y", value);
}

std::optional<Lengthd> SVGTextPositioningElement::y() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::y);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::yList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::y);
}

void SVGTextPositioningElement::setDx(std::optional<Lengthd> value) {
  SetOptionalLengthAttr(*this, "dx", value);
}

void SVGTextPositioningElement::setDxList(SmallVector<Lengthd, 1>&& value) {
  SetLengthListAttr(*this, "dx", value);
}

std::optional<Lengthd> SVGTextPositioningElement::dx() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::dx);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::dxList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::dx);
}

void SVGTextPositioningElement::setDy(std::optional<Lengthd> value) {
  SetOptionalLengthAttr(*this, "dy", value);
}

void SVGTextPositioningElement::setDyList(SmallVector<Lengthd, 1>&& value) {
  SetLengthListAttr(*this, "dy", value);
}

std::optional<Lengthd> SVGTextPositioningElement::dy() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::dy);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::dyList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::dy);
}

void SVGTextPositioningElement::setRotate(std::optional<double> degrees) {
  if (degrees) {
    if (!details::IsFiniteNumber(*degrees)) {
      return;
    }
    (void)setAttribute("rotate", donner::detail::FormatNumberForSVG(*degrees));
  } else {
    removeAttribute("rotate");
  }
}

void SVGTextPositioningElement::setRotateList(SmallVector<double, 1>&& value) {
  if (value.size() > parser::ListParser::kMaximumItems || !details::AllFiniteDoubles(value)) {
    return;
  }
  if (value.empty()) {
    removeAttribute("rotate");
  } else {
    (void)setAttribute("rotate", FormatDoubleList(value));
  }
}

std::optional<double> SVGTextPositioningElement::rotate() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::rotateDegrees);
}

SmallVector<double, 1> SVGTextPositioningElement::rotateList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::rotateDegrees);
}

}  // namespace donner::svg
