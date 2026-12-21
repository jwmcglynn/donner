#include "donner/svg/SizedElementAttributes.h"

#include "donner/svg/DocumentState.h"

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
  return GetSizedElementLength(handle, property);
}

void SetSizedElementLength(const ElementAnchor& handle, DocumentWriteAccess& access,
                           SizedElementLength property, std::optional<Lengthd> value) {
  (handle.get_or_emplace<components::SizedElementComponent>(access).properties.*property)
      .set(value, css::Specificity::Override());
}

}  // namespace donner::svg::details
