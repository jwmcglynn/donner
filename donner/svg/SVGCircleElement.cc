#include "donner/svg/SVGCircleElement.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/ComputedGeometryQuery.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/shape/CircleComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"

namespace donner::svg {

SVGCircleElement SVGCircleElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::CircleComponent>();
  return SVGCircleElement(handle);
}

void SVGCircleElement::setCx(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("cx", value.toRcString());
}

void SVGCircleElement::setCy(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("cy", value.toRcString());
}

void SVGCircleElement::setR(Lengthd value) {
  if (!details::IsFiniteLength(value)) {
    return;
  }
  (void)setAttribute("r", value.toRcString());
}

Lengthd SVGCircleElement::cx() const {
  const auto* component = handle_.try_get<components::CircleComponent>();
  return component ? component->properties.cx.get().value() : Lengthd();
}

Lengthd SVGCircleElement::cy() const {
  const auto* component = handle_.try_get<components::CircleComponent>();
  return component ? component->properties.cy.get().value() : Lengthd();
}

Lengthd SVGCircleElement::r() const {
  const auto* component = handle_.try_get<components::CircleComponent>();
  return component ? component->properties.r.get().value() : Lengthd();
}

Lengthd SVGCircleElement::computedCx() const {
  compute();
  return handle_.get<components::ComputedCircleComponent>().properties.cx.get().value();
}

Lengthd SVGCircleElement::computedCy() const {
  compute();
  return handle_.get<components::ComputedCircleComponent>().properties.cy.get().value();
}

Lengthd SVGCircleElement::computedR() const {
  compute();
  return handle_.get<components::ComputedCircleComponent>().properties.r.get().value();
}

void SVGCircleElement::invalidate() const {
  DocumentWriteAccess access = handle_.writeAccess();
  handle_.remove<components::ComputedCircleComponent>(access);
  SVGGeometryElement::invalidate();
}

void SVGCircleElement::compute() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  const FontMetrics fontMetrics = details::PrepareComputedGeometryQuery(handle_);
  auto& circle = handle_.get_or_emplace<components::CircleComponent>(access);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  components::ShapeSystem().createComputedPath(handle_, circle, fontMetrics, disabledSink);
}

}  // namespace donner::svg
