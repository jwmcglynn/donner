#include "donner/svg/SizedElementAttributes.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/DocumentState.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/style/StyleSystem.h"
#include "donner/svg/renderer/ExternalUseStyleRetention.h"

namespace donner::svg::details {

std::optional<Lengthd> GetSizedElementLength(const ElementAnchor& handle,
                                             SizedElementLength property) {
  if (const auto* component = handle.try_get<components::SizedElementComponent>()) {
    return (component->properties.*property).get();
  }
  return (components::SizedElementProperties().*property).get();
}

std::optional<Lengthd> GetComputedSizedElementLength(const ElementAnchor& handle,
                                                     SizedElementLength property) {
  [[maybe_unused]] DocumentWriteAccess access = handle.writeAccess();
  Registry& registry = *handle.registry();
  components::ExternalUseStyleRetention::RestoreStandaloneForRead(registry);
  components::LayoutSystem::preparePendingLayoutForPublicQuery(registry);
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStyleComponent& style =
      components::StyleSystem().computeStyle(handle, disabledSink);

  // Document sizing reads the outermost svg's width and height with its own rules.
  if ((property == &components::SizedElementProperties::width ||
       property == &components::SizedElementProperties::height) &&
      registry.ctx().get<components::SVGDocumentContext>().rootEntity == handle.entity()) {
    return (components::LayoutSystem().resolveRootSizeProperties(registry).*property).get();
  }

  const auto* component = handle.try_get<components::SizedElementComponent>();
  const components::SizedElementProperties properties =
      components::LayoutSystem().resolveSizeProperties(
          component ? component->properties : components::SizedElementProperties(),
          style.properties()->unparsedProperties, disabledSink);
  return (properties.*property).get();
}

void SetSizedElementLength(const ElementAnchor& handle, DocumentWriteAccess& access,
                           SizedElementLength property, std::optional<Lengthd> value) {
  (handle.get_or_emplace<components::SizedElementComponent>(access).properties.*property)
      .set(value, css::Specificity::Override());
}

}  // namespace donner::svg::details
