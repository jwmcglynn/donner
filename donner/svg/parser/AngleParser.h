#pragma once
/// @file

#include "donner/base/CssMathExpr.h"
#include "donner/base/ParseResult.h"
#include "donner/css/ComponentValue.h"

namespace donner::svg::parser {

/**
 * Options for \ref donner::svg::parser::ParseAngle, which controls whether bare zero is allowed.
 */
enum class AngleParseOptions {
  None,                   ///< Angles require a dimension suffix, such as '30deg' or '2rad'.
  AllowBareZero,          ///< Allow '0' to be parsed as an angle.
  AllowNumbersInDegrees,  ///< Allow raw numbers to be parsed as an angle in degrees.
};

/**
 * Parse an angle value within a CSS property, such as '30deg', '2rad', or a CSS Values 4 math
 * function returning a constant angle (`calc(45deg * 2)`, `atan2(1, 1)`).
 *
 * @param component The CSS component value to parse.
 * @param options Options for parsing.
 * @return The angle in radians, or a \ref ParseDiagnostic if parsing failed.
 */
ParseResult<double> ParseAngle(const css::ComponentValue& component,
                               AngleParseOptions options = AngleParseOptions::None);

/**
 * Parse an angle value that may be a constant angle or a deferred CSS Values 4 math expression
 * (for example, `calc(1lh / 24px * 1deg)`).
 *
 * @param component The CSS component value to parse.
 * @param options Options for parsing.
 * @return A \ref CssMathScalar in radians, or a \ref ParseDiagnostic if parsing failed.
 */
ParseResult<CssMathScalar> ParseAngleOrDeferred(
    const css::ComponentValue& component, AngleParseOptions options = AngleParseOptions::None);

}  // namespace donner::svg::parser
