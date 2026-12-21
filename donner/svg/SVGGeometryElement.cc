#include "donner/svg/SVGGeometryElement.h"

#include <algorithm>
#include <cmath>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/shape/StrokeGeometry.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {

double SVGGeometryElement::computedPathLength() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  if (!handle_.registry()->ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(*handle_.registry());
  }
  components::ShapeSystem::preparePendingGeometryForPublicQuery(*handle_.registry());
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  std::ignore = components::StyleSystem().computeStyle(handle_, disabledSink);
  if (const components::ComputedPathComponent* path =
          components::ShapeSystem().createComputedPathIfShape(
              handle_,
              components::LayoutSystem::resolveFontMetrics(*handle_.registry(), handle_.entity(),
                                                           Box2d()),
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
  DocumentMutationBatch mutation = handle_.mutationBatch();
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
  if (!handle_.registry()->ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(*handle_.registry());
  }
  components::ShapeSystem::preparePendingGeometryForPublicQuery(*handle_.registry());
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  std::ignore = components::StyleSystem().computeStyle(handle_, disabledSink);
  if (const components::ComputedPathComponent* computedPath =
          components::ShapeSystem().createComputedPathIfShape(
              handle_,
              components::LayoutSystem::resolveFontMetrics(*handle_.registry(), handle_.entity(),
                                                           Box2d()),
              disabledSink)) {
    return computedPath->spline;
  } else {
    return std::nullopt;
  }
}

std::optional<Box2d> SVGGeometryElement::worldBounds() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  if (!handle_.registry()->ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(*handle_.registry());
  }
  components::ShapeSystem::preparePendingGeometryForPublicQuery(*handle_.registry());
  return components::ShapeSystem().getShapeWorldBounds(handle_);
}

namespace {

/// The computed style and geometry a geometry query reads, prepared under document write access.
struct GeometryQueryInputs {
  const PropertyRegistry* properties = nullptr;             ///< Computed style; null if none.
  const components::ComputedPathComponent* path = nullptr;  ///< Geometry; null if none.
};

GeometryQueryInputs PrepareGeometryQuery(EntityHandle handle) {
  Registry& registry = *handle.registry();
  if (!registry.ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(registry);
  }
  components::ShapeSystem::preparePendingGeometryForPublicQuery(registry);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  std::ignore = components::StyleSystem().computeStyle(handle, disabledSink);
  GeometryQueryInputs inputs;
  inputs.path = components::ShapeSystem().createComputedPathIfShape(
      handle, components::LayoutSystem::resolveFontMetrics(registry, handle.entity(), Box2d()),
      disabledSink);
  // Read the style after building the geometry, which can compute other elements' styles.
  if (const auto* style = handle.try_get<components::ComputedStyleComponent>()) {
    inputs.properties = style->properties();
  }
  return inputs;
}

}  // namespace

bool SVGGeometryElement::isPointInFill(const Vector2d& point) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  const GeometryQueryInputs inputs = PrepareGeometryQuery(handle_);
  if (!inputs.path || !inputs.properties) {
    return false;
  }
  return components::IsPointInFillArea(inputs.path->spline,
                                       inputs.properties->fillRule.get().value(), point);
}

bool SVGGeometryElement::isPointInStroke(const Vector2d& point) const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle_.registry());
  // The host space for `vector-effect` is the canvas, as the renderer composes it: the element's
  // world transform followed by the root viewBox mapping when that world is the canvas.
  const components::ComputedAbsoluteTransformComponent& absolute =
      components::LayoutSystem().getAbsoluteTransformComponent(handle_);
  const bool worldIsCanvas = absolute.worldIsCanvas;
  Transform2d worldFromEntity = absolute.worldFromEntity;
  if (worldIsCanvas) {
    worldFromEntity = worldFromEntity * components::LayoutSystem().getCanvasFromDocumentTransform(
                                            *handle_.registry());
  }
  const GeometryQueryInputs inputs = PrepareGeometryQuery(handle_);
  if (!inputs.path || !inputs.properties) {
    return false;
  }
  return components::IsPointInStrokeOutline(handle_, *inputs.properties, *inputs.path,
                                            worldFromEntity, point);
}

std::optional<Vector2d> SVGGeometryElement::getPointAtLength(double distance) const {
  if (!std::isfinite(distance)) {
    return std::nullopt;
  }
  const std::optional<Path> spline = computedSpline();
  if (!spline || spline->empty()) {
    return std::nullopt;
  }
  const Path::MeasuredPath measured = spline->measure();
  if (!measured.valid() || !std::isfinite(measured.pathLength())) {
    return std::nullopt;
  }
  if (measured.segmentCount() == 0) {
    // A path that only moves has no length; its only point is where it starts.
    return spline->points().front();
  }
  const Path::PointOnPath result =
      measured.pointAtArcLength(std::clamp(distance, 0.0, measured.pathLength()));
  if (!result.valid) {
    return std::nullopt;
  }
  return result.point;
}

void SVGGeometryElement::invalidate() {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  handle_.remove<components::ComputedPathComponent>(access);
  handle_.get_or_emplace<components::DirtyFlagsComponent>(access).mark(
      components::DirtyFlagsComponent::Shape | components::DirtyFlagsComponent::RenderInstance);
}

}  // namespace donner::svg
