#pragma once
/// @file

#include <span>
#include <string_view>

#include "donner/base/ParseResult.h"
#include "donner/css/Color.h"
#include "donner/css/ComponentValue.h"

namespace donner::css::parser {

/**
 * Parse a CSS color, either from a string or the CSS intermediate representation, a list of
 * ComponentValues.
 */
class ColorParser {
public:
  /**
   * Parse a CSS color, per https://www.w3.org/TR/css-color-4/
   *
   * Supports named colors, hex colors, and the color functions `rgb()`, `hsl()`, `hwb()`, `lab()`,
   * `lch()`, `oklab()`, `oklch()` and `color()`. The last five are converted to sRGB, see \ref
   * ColorToSRGB.
   *
   * @param components List of component values from the color declaration.
   * @return Parsed color.
   */
  static ParseResult<Color> Parse(std::span<const ComponentValue> components);

  /**
   * Parse a CSS color from a string, per https://www.w3.org/TR/css-color-4/
   *
   * Supports named colors, hex colors, and the color functions `rgb()`, `hsl()`, `hwb()`, `lab()`,
   * `lch()`, `oklab()`, `oklch()` and `color()`. The last five are converted to sRGB, see \ref
   * ColorToSRGB.
   *
   * @param str String that can be parsed into a list color declaration.
   * @return Parsed color.
   */
  static ParseResult<Color> ParseString(std::string_view str);
};

}  // namespace donner::css::parser
