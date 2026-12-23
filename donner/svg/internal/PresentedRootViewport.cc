#include "donner/svg/internal/PresentedRootViewport.h"

#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"

namespace donner::svg::internal {
namespace {

Entity RootEntity(const Registry& registry) {
  return registry.ctx().get<components::SVGDocumentContext>().rootEntity;
}

}  // namespace

std::optional<Box2d> PresentedRootViewBox(const SVGDocument& document) {
  const DocumentReadAccess access = document.readAccess();
  const Registry& registry = access.registry();
  return components::PresentedViewBox(registry, RootEntity(registry));
}

PreserveAspectRatio PresentedRootPreserveAspectRatio(const SVGDocument& document) {
  const DocumentReadAccess access = document.readAccess();
  const Registry& registry = access.registry();
  return components::PresentedPreserveAspectRatio(registry, RootEntity(registry));
}

}  // namespace donner::svg::internal
