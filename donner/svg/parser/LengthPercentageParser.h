#pragma once
/// @file

#include <limits>
#include <span>

#include "donner/base/Length.h"
#include "donner/base/ParseResult.h"
#include "donner/css/ComponentValue.h"

namespace donner::svg::parser {

/**
 * Parse a `<length-percentage>` or `<length>` value, including CSS Values 4 math functions
 * (`calc()`, `min()`, `max()`, `clamp()`, `round()`, etc.).
 *
 * @param component A single component value.
 * @param allowUserUnits Whether to allow unitless values, if this is a parse in the context of XML
 *   attributes or unitless SVG presentation attributes.
 * @param allowPercentage Whether `<percentage>` values are permitted.
 * @param minClamp Minimum clamp applied to CSS math function evaluation results (does not clamp
 *   raw literal negative tokens so callers can reject invalid negative literals at parse time).
 * @param maxClamp Maximum clamp applied to CSS math function evaluation results.
 * @return Return a Length or a parse error.
 */
ParseResult<Lengthd> ParseLengthPercentage(
    const css::ComponentValue& component, bool allowUserUnits, bool allowPercentage = true,
    double minClamp = -std::numeric_limits<double>::infinity(),
    double maxClamp = std::numeric_limits<double>::infinity());

/**
 * Parse a `<length-percentage>` or `<length>` value from a trimmed component span.
 *
 * @param components Component values, which should already be trimmed.
 * @param allowUserUnits Whether to allow unitless values.
 * @param allowPercentage Whether `<percentage>` values are permitted.
 * @param minClamp Minimum clamp applied to CSS math function evaluation results.
 * @param maxClamp Maximum clamp applied to CSS math function evaluation results.
 * @return Return a Length or a parse error.
 */
ParseResult<Lengthd> ParseLengthPercentage(
    std::span<const css::ComponentValue> components, bool allowUserUnits,
    bool allowPercentage = true, double minClamp = -std::numeric_limits<double>::infinity(),
    double maxClamp = std::numeric_limits<double>::infinity());

}  // namespace donner::svg::parser
