#include "donner/svg/SVGGeometryElement.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/ShapeSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg {

namespace {

void PrepareGeometryQuery(EntityHandle handle) {
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle.registry());
  auto* state = handle.registry()->ctx().find<components::RenderTreeState>();
  if (state && !state->preRenderGeometryCurrent) {
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    components::ShapeSystem().instantiateAllComputedPaths(*handle.registry(), disabledSink);
    state->preRenderGeometryCurrent = true;
  }
}

}  // namespace

double SVGGeometryElement::computedPathLength() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  if (!handle_.registry()->ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(*handle_.registry());
  }
  PrepareGeometryQuery(handle_);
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
  PrepareGeometryQuery(handle_);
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
  PrepareGeometryQuery(handle_);
  return components::ShapeSystem().getShapeWorldBounds(handle_);
}

void SVGGeometryElement::invalidate() {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  handle_.remove<components::ComputedPathComponent>(access);
  handle_.get_or_emplace<components::DirtyFlagsComponent>(access).mark(
      components::DirtyFlagsComponent::Shape | components::DirtyFlagsComponent::RenderInstance);
}

}  // namespace donner::svg
