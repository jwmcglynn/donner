#pragma once
/// @file

#include <string_view>

#include "donner/svg/SVGElement.h"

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

}  // namespace donner::svg::details
