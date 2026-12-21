#include "donner/svg/SVGLineElement.h"

#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/LineComponent.h"

namespace donner::svg {

SVGLineElement SVGLineElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  return SVGLineElement(handle);
}

void SVGLineElement::setX1(Lengthd value) {
  auto mutation = mutationScope([this]() { invalidate(); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::LineComponent>(access).x1 = value;
}

void SVGLineElement::setY1(Lengthd value) {
  auto mutation = mutationScope([this]() { invalidate(); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::LineComponent>(access).y1 = value;
}

void SVGLineElement::setX2(Lengthd value) {
  auto mutation = mutationScope([this]() { invalidate(); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::LineComponent>(access).x2 = value;
}

void SVGLineElement::setY2(Lengthd value) {
  auto mutation = mutationScope([this]() { invalidate(); });
  DocumentWriteAccess& access = mutation.access();
  handle_.get_or_emplace<components::LineComponent>(access).y2 = value;
}

Lengthd SVGLineElement::x1() const {
  const auto* component = handle_.try_get<components::LineComponent>();
  return component ? component->x1 : Lengthd();
}

Lengthd SVGLineElement::y1() const {
  const auto* component = handle_.try_get<components::LineComponent>();
  return component ? component->y1 : Lengthd();
}

Lengthd SVGLineElement::x2() const {
  const auto* component = handle_.try_get<components::LineComponent>();
  return component ? component->x2 : Lengthd();
}

Lengthd SVGLineElement::y2() const {
  const auto* component = handle_.try_get<components::LineComponent>();
  return component ? component->y2 : Lengthd();
}

Lengthd SVGLineElement::computedX1() const {
  return x1();
}

Lengthd SVGLineElement::computedY1() const {
  return y1();
}

Lengthd SVGLineElement::computedX2() const {
  return x2();
}

Lengthd SVGLineElement::computedY2() const {
  return y2();
}

void SVGLineElement::invalidate() const {
  DocumentWriteAccess access = handle_.writeAccess();
  handle_.remove<components::ComputedPathComponent>(access);
}

void SVGLineElement::compute() const {}

}  // namespace donner::svg
