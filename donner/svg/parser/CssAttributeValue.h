#pragma once
/// @file

#include <limits>
#include <string_view>

#include "donner/base/Length.h"
#include "donner/base/ParseResult.h"
#include "donner/base/RcString.h"
#include "donner/base/Utils.h"

namespace donner::svg::parser {

/**
 * The text of the only CSS component value in \p value, without the comments around it. Returns
 * \p value unchanged if it has no comment, or if it does not hold exactly one component value.
 *
 * See https://www.w3.org/TR/2026/CR-SVG2-20261006/types.html#syntax.
 *
 * @param value Attribute value.
 */
std::string_view SkipSurroundingComments(std::string_view value UTILS_LIFETIME_BOUND);

/**
 * The keyword that \p value holds. Attributes with a CSS grammar allow white space and comments
 * around the keyword, and escapes in it. Any other value is returned as text, which matches no
 * keyword.
 *
 * See https://www.w3.org/TR/2026/CR-SVG2-20261006/types.html#syntax.
 *
 * @param value Attribute value.
 */
RcString KeywordText(std::string_view value);

/**
 * Whether \p value is \p keyword, see \ref KeywordText.
 *
 * @param value Attribute value.
 * @param keyword Keyword to compare with, case-sensitively.
 */
bool IsKeyword(std::string_view value, std::string_view keyword);

/**
 * Parse an attribute that holds one `<length-percentage>` or `<number>`, with the white space,
 * comments, escapes and math functions of the CSS grammar. A number out of range is clamped.
 *
 * @param value Attribute value.
 * @param minClamp Minimum for the result of a math function such as `calc()`. A literal is not
 *   clamped.
 * @return The length, or an error with offsets relative to \p value.
 */
ParseResult<Lengthd> ParseLengthAttributeValue(
    std::string_view value, double minClamp = -std::numeric_limits<double>::infinity());

}  // namespace donner::svg::parser
