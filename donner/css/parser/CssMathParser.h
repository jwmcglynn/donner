#pragma once
/// @file

#include <compare>
#include <limits>
#include <span>
#include <string_view>

#include "donner/base/Box.h"
#include "donner/base/CssMathExpr.h"
#include "donner/base/Length.h"
#include "donner/base/ParseResult.h"
#include "donner/css/ComponentValue.h"

namespace donner::css::parser {

using CssMathScalar = ::donner::CssMathScalar;

/// Returns true if \p name is one of the 20 CSS Values 4 math functions (ASCII case-insensitive).
bool IsMathFunctionName(std::string_view name);

/// Returns true if \p component is a `css::Function` whose name is a CSS Values 4 math function.
bool IsMathFunction(const css::ComponentValue& component);

/**
 * Parse a CSS Values 4 math function returning `<length-percentage>` (or `<length>`, or
 * `<length-percentage> | <number>` when \p allowNumber is true).
 *
 * Purely constant expressions are eagerly simplified to `Lengthd(px, LengthUnit::Px)`.
 *
 * @param component A single component value whose root is a CSS math function.
 * @param allowPercentage Whether `<percentage>` resolves against `<length>`.
 * @param allowNumber Whether a top-level `<number>` result is accepted as unitless user units.
 * @param minClamp Top-level minimum clamp bound (e.g. `0.0` for non-negative properties).
 * @param maxClamp Top-level maximum clamp bound.
 */
ParseResult<Lengthd> ParseMathLength(const css::ComponentValue& component, bool allowPercentage,
                                     bool allowNumber = false,
                                     double minClamp = -std::numeric_limits<double>::infinity(),
                                     double maxClamp = std::numeric_limits<double>::infinity());

/**
 * Parse a CSS Values 4 math function returning `<number>` (e.g. `calc(1lh / 24px)`, `sin(pi/2)`).
 */
ParseResult<CssMathScalar> ParseMathNumber(
    const css::ComponentValue& component,
    double minClamp = -std::numeric_limits<double>::infinity(),
    double maxClamp = std::numeric_limits<double>::infinity());

/**
 * Parse a CSS Values 4 math function returning `<number> | <percentage>`.
 *
 * @param component A single component value whose root is a CSS math function.
 * @param scalePercentZeroToOne If true, `<percentage>` results are divided by 100.0 (e.g.
 * `opacity`, `scale`).
 * @param minClamp Top-level minimum clamp bound (applied after optional percentage scaling).
 * @param maxClamp Top-level maximum clamp bound (applied after optional percentage scaling).
 */
ParseResult<CssMathScalar> ParseMathNumberOrPercentage(
    const css::ComponentValue& component, bool scalePercentZeroToOne,
    double minClamp = -std::numeric_limits<double>::infinity(),
    double maxClamp = std::numeric_limits<double>::infinity());

/**
 * Parse a CSS Values 4 math function returning `<angle>` in degrees, the canonical unit.
 */
ParseResult<CssMathScalar> ParseMathAngleDegrees(
    const css::ComponentValue& component,
    double minClamp = -std::numeric_limits<double>::infinity(),
    double maxClamp = std::numeric_limits<double>::infinity());

/**
 * Parse a CSS Values 4 math function returning `<angle>` in radians.
 */
ParseResult<CssMathScalar> ParseMathAngleRadians(
    const css::ComponentValue& component,
    double minClamp = -std::numeric_limits<double>::infinity(),
    double maxClamp = std::numeric_limits<double>::infinity());

/**
 * Parse a context-free CSS Values 4 math function returning `<integer>`, rounded to nearest
 * integer with ties broken toward +infinity per CSS Values 4 `#combine-integers`.
 */
ParseResult<int> ParseMathInteger(const css::ComponentValue& component,
                                  int minClamp = std::numeric_limits<int>::min(),
                                  int maxClamp = std::numeric_limits<int>::max());

}  // namespace donner::css::parser
