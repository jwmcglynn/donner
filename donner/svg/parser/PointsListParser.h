#pragma once
/// @file

#include <string_view>

#include "donner/base/ParseResult.h"
#include "donner/base/Vector2.h"

namespace donner::svg::parser {

/**
 * @page poly_points Polyline/Polygon Points List
 *
 * The `points` attribute is used to specify line paths for \ref xml_polyline and \ref
 * xml_polygon.
 *
 * It specifies a list of numbers separated by whitespace or commas, for example: "10,20 30,40".
 * Numbers are the same as the CSS number type: "... an integer, or zero or more decimal digits
 * followed by a dot (.) followed by one or more decimal digits and optionally an exponent composed
 * of "e" or "E" and an integer".
 *
 * To parse a points list, use \ref PointsListParser::Parse.
 *
 * This is used by \ref xml_polyline and \ref xml_polygon.
 */

/**
 * Parse a SVG "points" attribute, used to specify line paths for \ref xml_polyline and \ref
 * xml_polygon elements. See https://www.w3.org/TR/SVG2/shapes.html#DataTypePoints
 */
class PointsListParser {
public:
  /// Maximum coordinate pairs retained from one points attribute.
  static constexpr size_t kMaximumPoints = 16 * 1024;

  /**
   * Parse a SVG "points" attribute, used to specify line paths for \ref xml_polyline and \ref
   * xml_polygon elements. See https://www.w3.org/TR/SVG2/shapes.html#DataTypePoints
   *
   * ```
   * <points> = [ <number>+ ]#
   * ```
   *
   * A list of numbers separated by whitespace or commas, for example: "10,20 30,40". `<number>` is
   * the same as the CSS number type: "... an integer, or zero or more decimal digits followed by a
   * dot (.) followed by one or more decimal digits and optionally an exponent composed of "e" or
   * "E" and an integer".
   *
   * In between coordinates, there may be optional whitespace and an optional comma. Due to a quirk
   * in the spec, this also means that the path-style string of "-1-2-3-4" is valid and parses as
   * (-1, -2) (-3, -4).
   *
   * Note that this parser may return both an error and a valid result, since the SVG states:
   *
   * > If an odd number of coordinates is provided, then the element is in error, with the same user
   * > agent behavior as occurs with an incorrectly specified 'path' element. In such error cases
   * > the user agent will drop the last, odd coordinate and otherwise render the shape.
   *
   * If an odd number of coordinates is provided, the parser will return an error and list of valid
   * points. The caller should use both `ParseResult::hasResult()` and `ParseResult::hasError()` to
   * determine what has been returned.
   *
   * @param str a points list, optionally separated by spaces and/or a comma.
   * @return Parsed Points list and/or an error.
   */
  static ParseResult<std::vector<Vector2d>> Parse(std::string_view str);

  /**
   * Parse the value of a "points" attribute like \ref Parse, with the comments and math functions
   * of the CSS grammar. `calc(4 + 4)` is one coordinate.
   *
   * See https://www.w3.org/TR/2026/CR-SVG2-20261006/types.html#syntax.
   *
   * @param value Attribute value.
   * @return The points, an error, or both, with offsets relative to \p value.
   */
  static ParseResult<std::vector<Vector2d>> ParseAttribute(std::string_view value);
};

}  // namespace donner::svg::parser
