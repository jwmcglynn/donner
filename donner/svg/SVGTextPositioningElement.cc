#include "donner/svg/SVGTextPositioningElement.h"

#include "donner/svg/components/text/TextPositioningComponent.h"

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

}  // namespace

SVGTextPositioningElement::SVGTextPositioningElement(EntityHandle handle)
    : SVGTextContentElement(handle) {
  handle.emplace<components::TextPositioningComponent>();
}

void SVGTextPositioningElement::setX(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  SmallVector<Lengthd, 1>& x =
      handle_.get_or_emplace<components::TextPositioningComponent>(access).x;
  if (value) {
    x = {*value};
  } else {
    x.clear();
  }
  invalidateTextGeometry();
}

void SVGTextPositioningElement::setXList(SmallVector<Lengthd, 1>&& value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPositioningComponent>(access).x = std::move(value);
  invalidateTextGeometry();
}

std::optional<Lengthd> SVGTextPositioningElement::x() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::x);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::xList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::x);
}

void SVGTextPositioningElement::setY(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  SmallVector<Lengthd, 1>& y =
      handle_.get_or_emplace<components::TextPositioningComponent>(access).y;
  if (value) {
    y = {*value};
  } else {
    y.clear();
  }
  invalidateTextGeometry();
}

void SVGTextPositioningElement::setYList(SmallVector<Lengthd, 1>&& value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPositioningComponent>(access).y = std::move(value);
  invalidateTextGeometry();
}

std::optional<Lengthd> SVGTextPositioningElement::y() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::y);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::yList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::y);
}

void SVGTextPositioningElement::setDx(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  SmallVector<Lengthd, 1>& dx =
      handle_.get_or_emplace<components::TextPositioningComponent>(access).dx;
  if (value) {
    dx = {*value};
  } else {
    dx.clear();
  }
  invalidateTextGeometry();
}

void SVGTextPositioningElement::setDxList(SmallVector<Lengthd, 1>&& value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPositioningComponent>(access).dx = std::move(value);
  invalidateTextGeometry();
}

std::optional<Lengthd> SVGTextPositioningElement::dx() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::dx);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::dxList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::dx);
}

void SVGTextPositioningElement::setDy(std::optional<Lengthd> value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  SmallVector<Lengthd, 1>& dy =
      handle_.get_or_emplace<components::TextPositioningComponent>(access).dy;
  if (value) {
    dy = {*value};
  } else {
    dy.clear();
  }
  invalidateTextGeometry();
}

void SVGTextPositioningElement::setDyList(SmallVector<Lengthd, 1>&& value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPositioningComponent>(access).dy = std::move(value);
  invalidateTextGeometry();
}

std::optional<Lengthd> SVGTextPositioningElement::dy() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::dy);
}

SmallVector<Lengthd, 1> SVGTextPositioningElement::dyList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::dy);
}

void SVGTextPositioningElement::setRotate(std::optional<double> degrees) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  SmallVector<double, 1>& rotateDegrees =
      handle_.get_or_emplace<components::TextPositioningComponent>(access).rotateDegrees;
  if (degrees) {
    rotateDegrees = {*degrees};
  } else {
    rotateDegrees.clear();
  }
  invalidateTextGeometry();
}

void SVGTextPositioningElement::setRotateList(SmallVector<double, 1>&& value) {
  DocumentMutationBatch mutation = handle_.mutationBatch();
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::TextPositioningComponent>(access).rotateDegrees =
      std::move(value);
  invalidateTextGeometry();
}

std::optional<double> SVGTextPositioningElement::rotate() const {
  return FirstPosition(handle_, &components::TextPositioningComponent::rotateDegrees);
}

SmallVector<double, 1> SVGTextPositioningElement::rotateList() const {
  return CopyPositionList(handle_, &components::TextPositioningComponent::rotateDegrees);
}

}  // namespace donner::svg
