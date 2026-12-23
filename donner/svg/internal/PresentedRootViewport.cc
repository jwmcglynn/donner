#include "donner/svg/internal/PresentedRootViewport.h"

#include <algorithm>
#include <cmath>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/renderer/RendererUtils.h"

namespace donner::svg::internal {
namespace {

Entity RootEntity(const Registry& registry) {
  return registry.ctx().get<components::SVGDocumentContext>().rootEntity;
}

bool DeclaresRootSize(const PropertyRegistry& style) {
  return style.unparsedProperties.contains(RcString("width")) ||
         style.unparsedProperties.contains(RcString("height"));
}

/// Size in CSS pixels, when both dimensions are absolute and positive.
std::optional<Vector2d> AbsoluteSizePx(const components::SizedElementProperties& properties) {
  const std::optional<Lengthd> width = properties.width.get();
  const std::optional<Lengthd> height = properties.height.get();
  if (!width || !height || !width->isAbsoluteSize() || !height->isAbsoluteSize()) {
    return std::nullopt;
  }
  const Vector2d size(width->toPixels(Box2d(), FontMetrics()),
                      height->toPixels(Box2d(), FontMetrics()));
  if (!std::isfinite(size.x) || !std::isfinite(size.y) || size.x <= 0.0 || size.y <= 0.0) {
    return std::nullopt;
  }
  return size;
}

PresentedRootSizeResult ResolvePresentedRootSize(Registry& registry, bool allowMutation) {
  PresentedRootSizeResult result;
  result.sizePx =
      AbsoluteSizePx(components::LayoutSystem().resolveRootSizeProperties(registry, allowMutation));
  const Entity root = RootEntity(registry);
  if (const auto* computed = registry.try_get<components::ComputedStyleComponent>(root);
      computed != nullptr && computed->properties()) {
    result.declaredInCss = DeclaresRootSize(*computed->properties());
  } else if (const auto* style = registry.try_get<components::StyleComponent>(root)) {
    result.declaredInCss = DeclaresRootSize(style->properties());
  }
  return result;
}

/// Whether the next preparation may change the animated root viewport. A dirty element elsewhere
/// cannot, and preparing for one would take the compositor off its path for dragged layers.
bool PendingChangeMayMoveRootViewport(const Registry& registry) {
  if (!components::HasAnimationState(registry)) {
    return false;
  }
  const auto* state = registry.ctx().find<components::RenderTreeState>();
  if (state == nullptr || !state->hasBeenBuilt || state->needsFullRebuild ||
      state->needsFullStyleRecompute) {
    return true;
  }
  const auto dirty = registry.view<const components::DirtyFlagsComponent>();
  return std::any_of(
      dirty.begin(), dirty.end(), [&registry, root = RootEntity(registry)](Entity entity) {
        return entity == root || registry.all_of<components::AnimationTimingComponent>(entity);
      });
}

}  // namespace

std::optional<Box2d> PresentedRootViewBox(const SVGDocument& document) {
  const DocumentReadAccess access = document.readAccess();
  const Registry& registry = access.registry();
  const std::optional<Box2d> viewBox = components::PresentedViewBox(registry, RootEntity(registry));
  return components::ViewBoxDisablesRendering(viewBox) ? std::nullopt : viewBox;
}

PreserveAspectRatio PresentedRootPreserveAspectRatio(const SVGDocument& document) {
  const DocumentReadAccess access = document.readAccess();
  const Registry& registry = access.registry();
  return components::PresentedPreserveAspectRatio(registry, RootEntity(registry));
}

PresentedRootSizeResult PresentedRootSize(const SVGDocument& document) {
  DocumentReadAccess access = document.readAccess();
  // Without a computed style, only a mutating resolve sees stylesheet rules.
  if (!access.registry().all_of<components::ComputedStyleComponent>(
          RootEntity(access.registry()))) {
    if (std::optional<DocumentWriteAccess> writeAccess = access.tryUpgrade()) {
      return ResolvePresentedRootSize(writeAccess->registry(), /*allowMutation=*/true);
    }
  }
  return ResolvePresentedRootSize(access.registry(), /*allowMutation=*/false);
}

bool PrepareAnimatedRootViewport(SVGDocument& document, const std::function<bool()>& shouldCancel,
                                 StylePassScheduler scheduler) {
  if (!PendingChangeMayMoveRootViewport(document.registry())) {
    return true;
  }
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  return RendererUtils::prepareDocumentAheadOfDrawInterruptibly(document, warnings, shouldCancel,
                                                                scheduler);
}

}  // namespace donner::svg::internal
