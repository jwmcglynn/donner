#include "donner/svg/renderer/RendererUtils.h"

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg {

void RendererUtils::prepareDocumentForRendering(SVGDocument& document, bool verbose,
                                                ParseWarningSink& warningSink,
                                                StylePassScheduler scheduler) {
  Registry& registry = document.registry();
  if (!registry.ctx().contains<components::RenderingContext>()) {
    registry.ctx().emplace<components::RenderingContext>(registry);
  }

  auto& context = registry.ctx().get<components::RenderingContext>();
  context.instantiateRenderTree(verbose, warningSink, scheduler);
  // The caller draws the prepared tree, which reads every bound frame.
  context.consumeContentFrameMarks();
}

}  // namespace donner::svg
