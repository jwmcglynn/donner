#include "donner/svg/renderer/RendererUtils.h"

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ReferenceInvalidation.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/resources/GifPlayback.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {
namespace {

/// Bring the render tree of \p registry to its current time, leaving pending changes unconsumed.
bool PrepareRenderTree(Registry& registry, bool verbose, ParseWarningSink& warningSink,
                       const std::function<bool()>& shouldCancel, StylePassScheduler scheduler) {
  if (shouldCancel && shouldCancel()) {
    return false;
  }

  if (!registry.ctx().contains<components::RenderingContext>()) {
    registry.ctx().emplace<components::RenderingContext>(registry);
  }

  auto& context = registry.ctx().get<components::RenderingContext>();
  const double currentTime = registry.ctx().get<components::SVGDocumentContext>().documentTime;
  const auto* state = registry.ctx().find<components::RenderTreeState>();
  if (state == nullptr || state->imagesAdvancedAheadOfDraw != currentTime) {
    components::AdvanceAnimatedImagesForDraw(registry, currentTime);
  }
  if (shouldCancel && shouldCancel()) {
    return false;
  }
  // Move bound-frame marks onto what draws them before preparing, so the retained update redraws
  // the hosts that show a frame through referenced content.
  if (components::HasContentFrameMarks(registry)) {
    components::InvalidateReferenceDependents(registry);
  }
  return context.instantiateRenderTreeInterruptibly(verbose, warningSink, shouldCancel, scheduler);
}

}  // namespace

void RendererUtils::prepareDocumentForRendering(SVGDocument& document, bool verbose,
                                                ParseWarningSink& warningSink,
                                                StylePassScheduler scheduler) {
  std::ignore = prepareDocumentForRenderingInterruptibly(document, verbose, warningSink, {},
                                                         std::move(scheduler));
}

bool RendererUtils::prepareDocumentForRenderingInterruptibly(
    SVGDocument& document, bool verbose, ParseWarningSink& warningSink,
    const std::function<bool()>& shouldCancel, StylePassScheduler scheduler) {
  Registry& registry = document.registry();
  if (!PrepareRenderTree(registry, verbose, warningSink, shouldCancel, scheduler)) {
    return false;
  }
  // The caller draws the prepared tree, which reads every bound frame.
  auto& context = registry.ctx().get<components::RenderingContext>();
  context.consumeContentFrameMarks();
  context.consumePendingRenderInvalidation();
  components::ReMarkUncaughtAnimatedImages(registry);
  return true;
}

bool RendererUtils::prepareDocumentAheadOfDrawInterruptibly(
    SVGDocument& document, ParseWarningSink& warningSink, const std::function<bool()>& shouldCancel,
    StylePassScheduler scheduler) {
  Registry& registry = document.registry();
  const auto* stateBefore = registry.ctx().find<components::RenderTreeState>();
  const bool wasBuilt = stateBefore != nullptr && stateBefore->hasBeenBuilt;
  if (!PrepareRenderTree(registry, /*verbose=*/false, warningSink, shouldCancel, scheduler)) {
    return false;
  }
  auto& state = registry.ctx().get<components::RenderTreeState>();
  state.imagesAdvancedAheadOfDraw =
      registry.ctx().get<components::SVGDocumentContext>().documentTime;
  components::RecordCarriedContentFrames(registry);
  if (!wasBuilt) {
    state.hasUnrenderedChanges = true;
    state.unrenderedNeedsFullRebuild = true;
  }
  return true;
}

}  // namespace donner::svg
