#include "donner/svg/SizedElementAttributes.h"

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/DocumentState.h"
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
  components::ExternalUseStyleRetention::RestoreStandaloneForRead(*handle.registry());
  components::LayoutSystem::preparePendingLayoutForPublicQuery(*handle.registry());
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  const components::ComputedStyleComponent& style =
      components::StyleSystem().computeStyle(handle, disabledSink);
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
