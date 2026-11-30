#include "donner/svg/SVGGeometryElement.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"

namespace donner::svg {

double SVGGeometryElement::computedPathLength() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  if (const components::ComputedPathComponent* path =
          components::ShapeSystem().createComputedPathIfShape(handle_, FontMetrics(),
                                                              disabledSink)) {
    return path->spline.pathLength();
  } else {
    return 0.0;
  }
}

std::optional<double> SVGGeometryElement::pathLength() const {
  if (const auto* component = handle_.try_get<components::PathLengthComponent>()) {
    return component->value;
  } else {
    return std::nullopt;
  }
}

void SVGGeometryElement::setPathLength(std::optional<double> value) {
  // The path length scales the dash pattern of the stroke drawn from the computed path.
  auto mutation = mutationScope([this]() { invalidate(); });
  DocumentWriteAccess& access = mutation.access();
  if (value) {
    handle_.emplace_or_replace<components::PathLengthComponent>(access, value.value());
  } else {
    handle_.remove<components::PathLengthComponent>(access);
  }
}

std::optional<Path> SVGGeometryElement::computedSpline() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  if (const components::ComputedPathComponent* computedPath =
          components::ShapeSystem().createComputedPathIfShape(handle_, FontMetrics(),
                                                              disabledSink)) {
    return computedPath->spline;
  } else {
    return std::nullopt;
  }
}

std::optional<Box2d> SVGGeometryElement::worldBounds() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  return components::ShapeSystem().getShapeWorldBounds(handle_);
}

void SVGGeometryElement::invalidate() {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  handle_.remove<components::ComputedPathComponent>(access);
  handle_.get_or_emplace<components::DirtyFlagsComponent>(access).mark(
      components::DirtyFlagsComponent::Shape | components::DirtyFlagsComponent::RenderInstance);
}

}  // namespace donner::svg
