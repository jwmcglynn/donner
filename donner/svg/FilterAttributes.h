#pragma once
/// @file

#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/filter/FilterAttributeParser.h"

namespace donner::svg::details {

/**
 * Drops every computed filter of the document and invalidates the render tree, so that an edit to a
 * filter or one of its primitives reaches the next frame.
 *
 * @param handle Handle of the edited element, with write access held.
 */
void InvalidateComputedFilters(const ElementAnchor& handle);

/**
 * Get the authored value of an attribute that takes a single `<number>`.
 *
 * @param element Element that has the attribute.
 * @param name Name of the attribute.
 * @param initialValue Returned if the attribute is missing or is not a number.
 */
double GetNumberAttribute(const SVGElement& element, std::string_view name, double initialValue);

/**
 * Get the parameters of a filter element with only one attribute applied, parsed from the authored
 * value of the attribute.
 *
 * @tparam Component Component that holds the parameters.
 * @param element Element that has the attribute.
 * @param name Name of the attribute.
 * @param initial Initial values, returned if the attribute is missing.
 */
template <typename Component>
Component ParseAuthoredAttribute(const SVGElement& element, std::string_view name,
                                 Component initial = Component()) {
  if (const std::optional<RcString> value = element.getAttribute(xml::XMLQualifiedNameRef(name))) {
    components::ParseFilterAttribute(initial, name, *value);
  }
  return initial;
}

/**
 * Get the authored value of an attribute that takes a list, unless it is too long to parse.
 *
 * The parser does not store a value that exceeds the document's limit for parsed values, \ref
 * parser::SVGParser::Options::maximumParsedPayloadSize, but the attribute keeps its text. A getter
 * that parses the text must apply the limit too, since a list takes many times the memory of the
 * text. The result does not depend on what else the document holds.
 *
 * @param element Element that has the attribute.
 * @param name Name of the attribute.
 * @return The text, or \c std::nullopt if the attribute is missing. `OperationError` if the value
 *   alone exceeds the limit.
 */
Expected<std::optional<RcString>, DomError> GetListAttribute(const SVGElement& element,
                                                             std::string_view name);

/**
 * Get the authored value of an attribute that takes a list of numbers, parsed as for \ref
 * ParseAuthoredAttribute.
 *
 * @tparam Component Component that holds the parameters.
 * @param element Element that has the attribute.
 * @param name Name of the attribute.
 * @param list Member that holds the numbers.
 * @param initial Initial values, whose list is returned if the attribute is missing.
 * @return The numbers, or the error of \ref GetListAttribute.
 */
template <typename Component>
Expected<std::vector<double>, DomError> GetFilterNumberList(const SVGElement& element,
                                                            std::string_view name,
                                                            std::vector<double> Component::* list,
                                                            Component initial = Component()) {
  const Expected<std::optional<RcString>, DomError> value = GetListAttribute(element, name);
  if (!value.has_value()) {
    return Unexpected(value.error());
  }
  if (const std::optional<RcString>& text = value.value()) {
    components::ParseFilterAttribute(initial, name, *text);
  }
  return std::move(initial.*list);
}

/// Same as \ref ParseAuthoredAttribute, for a light source element of the given \p type.
components::LightSourceComponent ParseAuthoredLight(const SVGElement& element,
                                                    std::string_view name,
                                                    components::LightSourceComponent::Type type);

/// Parses an attribute value into the component of an element, with write access held.
using FilterAttributeApplier = void (*)(const ElementAnchor& handle, DocumentWriteAccess& access,
                                        std::string_view name, std::string_view value);

/**
 * Write an attribute of a filter element without editing the document's source text, and update the
 * element's component and the render tree.
 *
 * @param element Element to change.
 * @param name Name of the attribute.
 * @param value New attribute value.
 * @param apply Updates the component of the element.
 */
void WriteFilterAttribute(const SVGElement& element, std::string_view name, std::string_view value,
                          FilterAttributeApplier apply);

/**
 * Write an attribute that takes numbers, see \ref WriteFilterAttribute. Does nothing if one of the
 * numbers is NaN or infinite, since an attribute cannot represent it.
 *
 * @param element Element to change.
 * @param name Name of the attribute.
 * @param values Numbers to write, separated by spaces.
 * @param apply Updates the component of the element.
 */
void WriteFilterNumbers(const SVGElement& element, std::string_view name,
                        std::span<const double> values, FilterAttributeApplier apply);

/**
 * Write an attribute that takes a list of numbers, see \ref WriteFilterAttribute.
 *
 * @param element Element to change.
 * @param name Name of the attribute.
 * @param values Numbers to write, separated by spaces.
 * @param apply Updates the component of the element.
 * @return `TypeError` if one of the numbers is NaN or infinite, or `OperationError` if \ref
 *   GetListAttribute would refuse the written value. The attribute is then unchanged.
 */
Expected<void, DomError> WriteFilterNumberList(const SVGElement& element, std::string_view name,
                                               std::span<const double> values,
                                               FilterAttributeApplier apply);

/// Write a `<number-optional-number>` attribute, see \ref WriteFilterNumbers. Two equal numbers are
/// written as one.
void WriteFilterNumberPair(const SVGElement& element, std::string_view name, double x, double y,
                           FilterAttributeApplier apply);

/**
 * Remove an attribute of a filter element without editing the document's source text, and update
 * the element's component and the render tree.
 *
 * @param element Element to change.
 * @param name Name of the attribute.
 * @param apply Updates the component of the element, called with an empty value, which has to be
 * invalid for the attribute.
 */
void RemoveFilterAttribute(const SVGElement& element, std::string_view name,
                           FilterAttributeApplier apply);

/// \ref FilterAttributeApplier for elements whose parameters are in \p Component.
template <typename Component>
void ApplyFilterAttribute(const ElementAnchor& handle, DocumentWriteAccess& access,
                          std::string_view name, std::string_view value) {
  components::ParseFilterAttribute(handle.get<Component>(access), name, value);
}

/// Write a keyword attribute of an element whose parameters are in \p Component, see \ref
/// WriteFilterAttribute.
template <typename Component>
void SetFilterKeyword(const SVGElement& element, std::string_view name, std::string_view keyword) {
  WriteFilterAttribute(element, name, keyword, &ApplyFilterAttribute<Component>);
}

/// Write a `<number>` attribute of an element whose parameters are in \p Component, see \ref
/// WriteFilterNumbers.
template <typename Component>
void SetFilterNumber(const SVGElement& element, std::string_view name, double value) {
  WriteFilterNumbers(element, name, std::span(&value, 1), &ApplyFilterAttribute<Component>);
}

/// Write a `<number>` attribute, or remove it if \p value is \c std::nullopt, see \ref
/// SetFilterNumber and \ref RemoveFilterAttribute.
template <typename Component>
void SetOptionalFilterNumber(const SVGElement& element, std::string_view name,
                             std::optional<double> value) {
  if (value) {
    SetFilterNumber<Component>(element, name, *value);
  } else {
    RemoveFilterAttribute(element, name, &ApplyFilterAttribute<Component>);
  }
}

/// Write a list of numbers to an attribute of an element whose parameters are in \p Component, see
/// \ref WriteFilterNumberList.
template <typename Component>
Expected<void, DomError> SetFilterNumberList(const SVGElement& element, std::string_view name,
                                             std::span<const double> values) {
  return WriteFilterNumberList(element, name, values, &ApplyFilterAttribute<Component>);
}

/// Write a `<number-optional-number>` attribute of an element whose parameters are in \p Component,
/// see \ref WriteFilterNumberPair.
template <typename Component>
void SetFilterNumberPair(const SVGElement& element, std::string_view name, double x, double y) {
  WriteFilterNumberPair(element, name, x, y, &ApplyFilterAttribute<Component>);
}

}  // namespace donner::svg::details
