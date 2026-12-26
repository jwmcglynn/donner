#include "donner/svg/internal/TransientTransform.h"

#include <optional>
#include <tuple>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/css/Specificity.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg::internal {

void SetTransientElementTransform(const SVGElement& element, const Transform2d& transform) {
  element.withWriteAccess([&transform](DocumentWriteAccess& access, EntityHandle handle) {
    components::LayoutSystem().setRawEntityFromParentTransform(handle, transform);
    access.bumpMutationRevision();
  });
}

void ClearTransientElementTransform(const SVGElement& element) {
  // Read before acquiring write access: ConcurrentDom uses a non-recursive lock.
  const std::optional<RcString> authored = element.getAttribute("transform");
  element.withWriteAccess([&authored](DocumentWriteAccess& access, EntityHandle handle) {
    auto* component = handle.try_get<components::TransformComponent>();
    if (!component || component->transform.specificity != css::Specificity::Override()) {
      return;
    }
    component->transform.clear();
    if (authored.has_value()) {
      std::ignore = handle.get_or_emplace<components::StyleComponent>().trySetPresentationAttribute(
          handle, "transform", *authored);
    }
    components::LayoutSystem().invalidate(handle);
    components::RenderingContext(*handle.registry()).invalidateRenderTree();
    access.bumpMutationRevision();
  });
}

bool HasCssCascadedTransform(const SVGElement& element) {
  return element.withWriteAccess([](DocumentWriteAccess&, EntityHandle handle) {
    components::ExternalUseStyleRetention::RestoreStandaloneForRead(*handle.registry());
    components::StyleSystem::preparePendingStylesForPublicQuery(*handle.registry());
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    const components::ComputedStyleComponent& style =
        components::StyleSystem().computeStyle(handle, disabledSink);
    if (!style.properties()) {
      return false;
    }
    const auto& properties = style.properties()->unparsedProperties;
    const auto it = properties.find("transform");
    return it != properties.end() && !it->second.variableFromPresentation;
  });
}

}  // namespace donner::svg::internal
