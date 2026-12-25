#include "donner/svg/FilterAttributes.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "donner/base/FormatNumber.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg::details {
namespace {

/// Reaches the attribute writer that \ref SVGElement only offers to the classes derived from it.
class AttributeWriter : public SVGElement {
public:
  /// Create a writer for the attributes of \p element.
  explicit AttributeWriter(const SVGElement& element) : SVGElement(element) {}

  /// See \ref WriteFilterAttribute.
  void write(std::string_view name, std::string_view value, FilterAttributeApplier apply) {
    DocumentMutationBatch mutation = handle_.mutationBatch();
    (void)setAttributeFromXMLMutation(name, value);
    apply(handle_, mutation.access(), name, value);
    InvalidateComputedFilters(handle_);
  }
};

}  // namespace

void InvalidateComputedFilters(const ElementAnchor& handle) {
  [[maybe_unused]] DocumentWriteAccess access = handle.writeAccess();
  Registry& registry = *handle.registry();
  registry.clear<components::ComputedFilterComponent>();
  components::RenderingContext(registry).invalidateRenderTree();
}

double GetNumberAttribute(const SVGElement& element, std::string_view name, double initialValue) {
  const std::optional<RcString> value = element.getAttribute(xml::XMLQualifiedNameRef(name));
  return value ? components::ParseFilterNumber(*value).value_or(initialValue) : initialValue;
}

void WriteFilterAttribute(const SVGElement& element, std::string_view name, std::string_view value,
                          FilterAttributeApplier apply) {
  AttributeWriter(element).write(name, value, apply);
}

void WriteFilterNumbers(const SVGElement& element, std::string_view name,
                        std::span<const double> values, FilterAttributeApplier apply) {
  if (!std::ranges::all_of(values, [](double value) { return std::isfinite(value); })) {
    return;
  }

  std::string text;
  for (const double value : values) {
    if (!text.empty()) {
      text += ' ';
    }
    text += donner::detail::FormatNumberForSVG(value);
  }
  WriteFilterAttribute(element, name, text, apply);
}

}  // namespace donner::svg::details
