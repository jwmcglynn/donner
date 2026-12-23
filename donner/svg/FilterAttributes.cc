#include "donner/svg/FilterAttributes.h"

#include "donner/base/parser/NumberParser.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg::details {

void InvalidateComputedFilters(const ElementAnchor& handle) {
  [[maybe_unused]] DocumentWriteAccess access = handle.writeAccess();
  Registry& registry = *handle.registry();
  registry.clear<components::ComputedFilterComponent>();
  components::RenderingContext(registry).invalidateRenderTree();
}

double GetNumberAttribute(const SVGElement& element, std::string_view name, double initialValue) {
  const std::optional<RcString> value = element.getAttribute(xml::XMLQualifiedNameRef(name));
  if (!value) {
    return initialValue;
  }
  const auto parsed = donner::parser::NumberParser::Parse(*value);
  return parsed.hasResult() && parsed.result().consumedChars == value->size()
             ? parsed.result().number
             : initialValue;
}

}  // namespace donner::svg::details
