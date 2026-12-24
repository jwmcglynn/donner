#include "donner/svg/ComputedGeometryQuery.h"

#include <tuple>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"
#include "donner/svg/text/TextEngine.h"

namespace donner::svg::details {

FontMetrics PrepareComputedGeometryQuery(const ElementAnchor& handle) {
  Registry& registry = *handle.registry();
  components::ExternalUseStyleRetention::RestoreStandaloneForRead(registry);
  if (!registry.ctx().contains<FontMetricsProvider>()) {
    TextEngine::ensureDocumentFontsPrepared(registry);
  }
  components::LayoutSystem::preparePendingLayoutForPublicQuery(registry);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  std::ignore = components::StyleSystem().computeStyle(handle, disabledSink);
  return components::LayoutSystem::resolveFontMetrics(registry, handle.entity(), Box2d());
}

}  // namespace donner::svg::details
