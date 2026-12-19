#include "donner/svg/renderer/RendererUtils.h"

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/ReferenceInvalidation.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/resources/GifPlayback.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

void RendererUtils::prepareDocumentForRendering(SVGDocument& document, bool verbose,
                                                ParseWarningSink& warningSink,
                                                StylePassScheduler scheduler) {
  std::ignore = prepareDocumentForRenderingInterruptibly(document, verbose, warningSink, {},
                                                         std::move(scheduler));
}

bool RendererUtils::prepareDocumentForRenderingInterruptibly(
    SVGDocument& document, bool verbose, ParseWarningSink& warningSink,
    const std::function<bool()>& shouldCancel, StylePassScheduler scheduler) {
  if (shouldCancel && shouldCancel()) {
    return false;
  }

  Registry& registry = document.registry();
  if (!registry.ctx().contains<components::RenderingContext>()) {
    registry.ctx().emplace<components::RenderingContext>(registry);
  }

  auto& context = registry.ctx().get<components::RenderingContext>();
  const double currentTime = registry.ctx().get<components::SVGDocumentContext>().documentTime;
  components::AdvanceAnimatedImagesForDraw(registry, currentTime);
  if (shouldCancel && shouldCancel()) {
    return false;
  }
  // Move bound-frame marks onto what draws them before preparing, so the retained update redraws
  // the hosts that show a frame through referenced content.
  if (components::HasContentFrameMarks(registry)) {
    components::InvalidateReferenceDependents(registry);
  }
  if (!context.instantiateRenderTreeInterruptibly(verbose, warningSink, shouldCancel, scheduler)) {
    return false;
  }
  // The caller draws the prepared tree, which reads every bound frame.
  context.consumeContentFrameMarks();
  context.consumePendingRenderInvalidation();
  components::ReMarkUncaughtAnimatedImages(registry);
  return true;
}

}  // namespace donner::svg
