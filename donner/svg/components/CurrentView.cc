#include "donner/svg/components/CurrentView.h"

#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"

namespace donner::svg::components {

Entity FindViewById(const Registry& registry, const RcString& id) {
  const auto* context = registry.ctx().find<SVGDocumentContext>();
  if (context == nullptr || id.empty()) {
    return entt::null;
  }

  const Entity entity = context->getEntityById(id);
  if (!IsEntityAttachedToDocument(registry, entity)) {
    return entt::null;
  }

  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  return type != nullptr && type->type() == ElementType::View ? entity : Entity(entt::null);
}

Entity ViewOverridingRoot(const Registry& registry, Entity entity) {
  const auto* context = registry.ctx().find<SVGDocumentContext>();
  if (context == nullptr || context->currentViewId.empty() || context->rootEntity != entity) {
    return entt::null;
  }
  return FindViewById(registry, context->currentViewId);
}

void UpdateCurrentView(Registry& registry, const RcString& changedId) {
  auto* context = registry.ctx().find<SVGDocumentContext>();
  if (context == nullptr || changedId.empty() || context->currentViewId != changedId) {
    return;
  }
  if (const Entity entity = FindFirstAttachedEntityById(registry, changedId);
      entity != entt::null) {
    context->setEntityForId(changedId, entity);
  }
}

bool ViewHasPreserveAspectRatioAttribute(const Registry& registry, Entity view) {
  const auto* attributes = registry.try_get<donner::components::AttributesComponent>(view);
  return attributes != nullptr &&
         attributes->hasAttribute(xml::XMLQualifiedNameRef("preserveAspectRatio"));
}

}  // namespace donner::svg::components
