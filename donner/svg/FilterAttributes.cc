#include "donner/svg/FilterAttributes.h"

#include <cmath>
#include <string>

#include "donner/base/FormatNumber.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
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

  /// See \ref RemoveFilterAttribute.
  void remove(std::string_view name, FilterAttributeApplier apply) {
    DocumentMutationBatch mutation = handle_.mutationBatch();
    (void)removeAttributeFromXMLMutation(name);
    apply(handle_, mutation.access(), name, "");
    InvalidateComputedFilters(handle_);
  }
};

/// Whether an attribute with a value of \p valueSize bytes can fit the document's limit for parsed
/// values. The estimate allows for more memory than building a list of the entries takes. It does
/// not depend on what else the document holds, so a value that a setter wrote can be read again.
bool ListAttributeFits(const SVGElement& element, std::string_view name, std::size_t valueSize) {
  using Budget = components::ParsedPayloadResourceBudget;
  return element.withReadAccess([&](DocumentReadAccess& /*access*/, EntityHandle handle) {
    const std::optional<std::size_t> bytes =
        Budget::estimateAttributeBytes(name.size() + valueSize, /*attributeCount=*/1);
    return bytes && *bytes <= handle.registry()->ctx().get<Budget>().maximumRetainedBytes();
  });
}

DomError ListTooLargeError() {
  return DomError{DomErrorType::OperationError,
                  "The list exceeds the document's limit for parsed values"};
}

/// Text of an attribute that takes numbers, separated by spaces, or \c std::nullopt if one of them
/// is NaN or infinite.
std::optional<std::string> FormatFilterNumbers(std::span<const double> values) {
  std::string text;
  for (const double value : values) {
    if (!std::isfinite(value)) {
      return std::nullopt;
    }
    if (!text.empty()) {
      text += ' ';
    }
    text += donner::detail::FormatNumberForSVG(value);
  }
  return text;
}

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

Expected<std::optional<RcString>, DomError> GetListAttribute(const SVGElement& element,
                                                             std::string_view name) {
  std::optional<RcString> value = element.getAttribute(xml::XMLQualifiedNameRef(name));
  if (value && !ListAttributeFits(element, name, value->size())) {
    return Unexpected(ListTooLargeError());
  }
  return value;
}

components::LightSourceComponent ParseAuthoredLight(const SVGElement& element,
                                                    std::string_view name,
                                                    components::LightSourceComponent::Type type) {
  return ParseAuthoredAttribute(element, name, components::LightSourceComponent(type));
}

void WriteFilterAttribute(const SVGElement& element, std::string_view name, std::string_view value,
                          FilterAttributeApplier apply) {
  AttributeWriter(element).write(name, value, apply);
}

void RemoveFilterAttribute(const SVGElement& element, std::string_view name,
                           FilterAttributeApplier apply) {
  AttributeWriter(element).remove(name, apply);
}

void WriteFilterNumbers(const SVGElement& element, std::string_view name,
                        std::span<const double> values, FilterAttributeApplier apply) {
  if (const std::optional<std::string> text = FormatFilterNumbers(values)) {
    WriteFilterAttribute(element, name, *text, apply);
  }
}

Expected<void, DomError> WriteFilterNumberList(const SVGElement& element, std::string_view name,
                                               std::span<const double> values,
                                               FilterAttributeApplier apply) {
  const std::optional<std::string> text = FormatFilterNumbers(values);
  if (!text) {
    return Unexpected(DomError{DomErrorType::TypeError, "A number in the list is not finite"});
  }
  if (!ListAttributeFits(element, name, text->size())) {
    return Unexpected(ListTooLargeError());
  }
  WriteFilterAttribute(element, name, *text, apply);
  return {};
}

void WriteFilterNumberPair(const SVGElement& element, std::string_view name, double x, double y,
                           FilterAttributeApplier apply) {
  const double values[] = {x, y};
  WriteFilterNumbers(element, name, std::span(values, x == y ? 1 : 2), apply);
}

}  // namespace donner::svg::details
