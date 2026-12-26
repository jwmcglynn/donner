#pragma once
/// @file

#include <limits>
#include <string_view>

#include "donner/base/ParseResult.h"
#include "donner/base/Utils.h"
#include "donner/base/parser/details/ParserBase.h"

namespace donner::svg::parser {

/**
 * Parse an attribute that holds one `<number>`, with the white space, comments, escapes and math
 * functions of the CSS grammar.
 *
 * See https://www.w3.org/TR/2026/CR-SVG2-20261006/types.html#syntax.
 *
 * @param value Attribute value.
 * @param minClamp Minimum for the result of a math function such as `calc()`. A literal is not
 *   clamped.
 * @return The number, or an error with offsets relative to \p value.
 */
ParseResult<double> ParseNumberAttributeValue(
    std::string_view value, double minClamp = std::numeric_limits<double>::lowest());

/**
 * Parse an attribute that holds one `<number>` or `<percentage>`, such as the `offset` of a `stop`,
 * like \ref ParseNumberAttributeValue. A percentage is divided by 100, and the result is clamped to
 * the range from 0 to 1.
 *
 * @param value Attribute value.
 * @return The number, or an error with offsets relative to \p value.
 */
ParseResult<double> ParseFractionAttributeValue(std::string_view value);

/**
 * Base class for a parser of an attribute that is a list of numbers, where any of them can be a CSS
 * math function such as `calc()`.
 *
 * Literals are read the same way as by \ref donner::parser::ParserBase::readNumber. Only text that
 * is not a literal is read as CSS tokens, so a list of literals costs nothing extra.
 */
class CssNumberListParserBase : public donner::parser::ParserBase {
protected:
  /**
   * Construct the parser.
   *
   * @param value Attribute value.
   * @param text \p value without its comments, see \ref CssAttributeText. Math functions are read
   *   from \p value, since a comment inside of one does not count as white space.
   */
  CssNumberListParserBase(std::string_view value UTILS_LIFETIME_BOUND,
                          std::string_view text UTILS_LIFETIME_BOUND)
      : ParserBase(text), value_(value) {}

  /**
   * Read a literal number or a math function. Does not skip white space.
   *
   * @param minClamp Minimum for the result of a math function. A literal is not clamped.
   */
  ParseResult<double> readCssNumber(double minClamp = std::numeric_limits<double>::lowest());

private:
  std::string_view value_;  ///< Attribute value, with comments.
};

}  // namespace donner::svg::parser
