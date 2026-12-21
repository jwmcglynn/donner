#include "donner/svg/SVGLineElement.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/LineComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"

namespace donner::svg {
namespace {

/// Resolves the line coordinates the renderer uses, with animation of the last render applied.
components::LineComponent ComputedLine(const ElementAnchor& handle) {
  [[maybe_unused]] DocumentWriteAccess access = handle.writeAccess();
  components::ExternalUseStyleRetention::RestoreStandaloneForRead(*handle.registry());
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle.registry());
  const auto* line = handle.try_get<components::LineComponent>();
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  return components::ShapeSystem().computeEffectiveLine(
      handle, line ? *line : components::LineComponent(), disabledSink);
}

}  // namespace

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
  return ComputedLine(handle_).x1;
}

Lengthd SVGLineElement::computedY1() const {
  return ComputedLine(handle_).y1;
}

Lengthd SVGLineElement::computedX2() const {
  return ComputedLine(handle_).x2;
}

Lengthd SVGLineElement::computedY2() const {
  return ComputedLine(handle_).y2;
}

void SVGLineElement::invalidate() const {
  DocumentWriteAccess access = handle_.writeAccess();
  handle_.remove<components::ComputedPathComponent>(access);
}

}  // namespace donner::svg
