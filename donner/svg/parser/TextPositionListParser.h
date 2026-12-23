#pragma once
/// @file

#include <string_view>

#include "donner/base/Length.h"
#include "donner/base/ParseResult.h"
#include "donner/base/SmallVector.h"

namespace donner::svg::parser {

/**
 * Parses the `x`, `y`, `dx` or `dy` attribute of a text element, a list of `<length-percentage>` or
 * `<number>` values. Math functions such as `calc()` are valid entries.
 *
 * One invalid entry makes the whole attribute invalid. The caller then uses the empty list, see
 * https://www.w3.org/TR/2026/CR-SVG2-20261006/text.html#TSpanAttributes.
 *
 * @param value Attribute value.
 * @return The entries, or the first error with its offset in \p value.
 */
ParseResult<SmallVector<Lengthd, 1>> ParseTextLengthList(std::string_view value);

/**
 * Parses the `rotate` attribute of a text element, a list of `<number>` values in degrees. Math
 * functions that give a number are valid entries, and an angle with a unit is not.
 *
 * @param value Attribute value.
 * @return The entries, or the first error with its offset in \p value, as for \ref
 * ParseTextLengthList.
 */
ParseResult<SmallVector<double, 1>> ParseTextRotateList(std::string_view value);

}  // namespace donner::svg::parser
