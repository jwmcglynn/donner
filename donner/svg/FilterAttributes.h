#pragma once
/// @file

#include <optional>
#include <span>
#include <string_view>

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

/// Write a list of numbers to an attribute of an element whose parameters are in \p Component, see
/// \ref WriteFilterNumbers.
template <typename Component>
void SetFilterNumberList(const SVGElement& element, std::string_view name,
                         std::span<const double> values) {
  WriteFilterNumbers(element, name, values, &ApplyFilterAttribute<Component>);
}

/// Write a `<number-optional-number>` attribute of an element whose parameters are in \p Component,
/// see \ref WriteFilterNumbers. Two equal numbers are written as one.
template <typename Component>
void SetFilterNumberPair(const SVGElement& element, std::string_view name, double x, double y) {
  const double values[] = {x, y};
  WriteFilterNumbers(element, name, std::span(values, x == y ? 1 : 2),
                     &ApplyFilterAttribute<Component>);
}

}  // namespace donner::svg::details
