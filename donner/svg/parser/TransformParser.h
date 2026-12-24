#pragma once
/// @file

#include <string_view>
#include <vector>

#include "donner/base/ParseResult.h"
#include "donner/base/Transform.h"
#include "donner/svg/core/CssTransform.h"
#include "donner/svg/core/TransformFunction.h"

namespace donner::svg::parser {

/**
 * Parse an SVG transform attribute, such as `translate(100 100)`, using the SVG syntax which does
 * not support units on numbers.
 *
 * @see https://www.w3.org/TR/css-transforms-1/#svg-transform
 */
class TransformParser {
public:
  /**
   * Parse an SVG `transform="..."` attribute.
   *
   * @see https://www.w3.org/TR/css-transforms-1/#svg-transform
   *
   * Compared to the CSS transform attribute, \ref CssTransformParser, this parser does not support
   * units on numbers, and the default units are pixels and degrees.
   *
   * - `translate(100 100)` - translates by `(100, 100)` pixels.
   * - `rotate(45)` - rotates by 45 degrees.
   *
   * Supported functions:
   * | Function | Description |
   * | -------: | :---------- |
   * | `matrix(a, b, c, d, e, f)` | Matrix transform. \see \ref donner::Transform2 |
   * | `translate(x, y=0)` | Translates by `(x, y)` pixels. |
   * | `scale(x, y=x)` | Scales by `(x, y)`. |
   * | `rotate(angle)` | Rotates by `angle` degrees. |
   * | `rotate(angle, cx, cy)` | Rotates by `angle` degrees around `(cx, cy)`. |
   * | `skewX(angle)` | Skews by `angle` degrees along the X axis. |
   * | `skewY(angle)` | Skews by `angle` degrees along the Y axis. |
   *
   * Commas between parameters are optional, and multiple transform functions may be composed for
   * more complex transforms, such as `rotate(45) translate(100 100)`.
   *
   * @param str String corresponding to the SVG transform attribute.
   * @return Parsed transform, or an error.
   */
  static ParseResult<Transform2d> Parse(std::string_view str);

  /**
   * Parse an SVG `transform="..."` attribute like \ref Parse, keeping each function instead of
   * composing them into one matrix. It accepts and rejects the same strings.
   *
   * @param str String corresponding to the SVG transform attribute.
   * @return The functions in authored order, empty for an empty string, or an error.
   */
  static ParseResult<std::vector<TransformFunction>> ParseList(std::string_view str);

  /**
   * Parse an SVG `transform="..."` attribute like \ref Parse, but keep the difference between a
   * list without functions, which is the CSS value `none`, and one that composes to the identity.
   *
   * @param str String corresponding to the SVG transform attribute.
   * @return Parsed transform, which is \ref CssTransform::isEmpty for an empty list, or an error.
   */
  static ParseResult<CssTransform> ParseCssTransform(std::string_view str);
};

}  // namespace donner::svg::parser
