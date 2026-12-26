#include "donner/svg/parser/PointsListParser.h"

#include <vector>

#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/CssNumberParser.h"

namespace donner::svg::parser {

namespace {

/// Implementation of \ref PointsListParser.
class PointsListParserImpl : public CssNumberListParserBase {
public:
  /**
   * Construct a PointsListParserImpl.
   *
   * @param value The string to parse, used to read math functions.
   * @param text \p value without its comments.
   * @param allowMath Whether a coordinate can be a math function.
   */
  PointsListParserImpl(std::string_view value, std::string_view text, bool allowMath)
      : CssNumberListParserBase(value, text), allowMath_(allowMath) {}

  /**
   * Parse the points list.
   *
   * @return The parsed points list, or an error if parsing failed.
   */
  ParseResult<std::vector<Vector2d>> parse() {
    skipWhitespace();

    while (!remaining_.empty()) {
      if (points_.size() >= PointsListParser::kMaximumPoints) {
        ParseDiagnostic err;
        err.reason = "Points list item limit exceeded";
        err.range = currentRange(0, 0);
        return resultAndError(std::move(err));
      }
      if (!points_.empty()) {
        // Allow commas after the first coordinate.
        skipCommaWhitespace();

        // To provide better error messages, detect an extraneous comma here.
        if (remaining_.starts_with(',')) {
          ParseDiagnostic err;
          err.reason = "Extra ',' before coordinate";
          err.range = currentRange(0, 1);
          return err;
        }
      }

      auto maybeX = readCoordinate();
      if (maybeX.hasError()) {
        return resultAndError(std::move(maybeX.error()));
      }

      skipCommaWhitespace();

      auto maybeY = readCoordinate();
      if (maybeY.hasError()) {
        return resultAndError(std::move(maybeY.error()));
      }

      points_.emplace_back(maybeX.result(), maybeY.result());
      skipWhitespace();
    }

    return std::move(points_);
  }

private:
  ParseResult<double> readCoordinate() { return allowMath_ ? readCssNumber() : readNumber(); }

  ParseResult<std::vector<Vector2d>> resultAndError(ParseDiagnostic&& error) {
    return ParseResult<std::vector<Vector2d>>(std::move(points_), std::move(error));
  }

  bool allowMath_;
  std::vector<Vector2d> points_;
};

}  // namespace

ParseResult<std::vector<Vector2d>> PointsListParser::Parse(std::string_view str) {
  PointsListParserImpl parser(str, str, /*allowMath=*/false);
  return parser.parse();
}

ParseResult<std::vector<Vector2d>> PointsListParser::ParseAttribute(std::string_view value) {
  const CssAttributeText css(value);
  PointsListParserImpl parser(value, css.text(), /*allowMath=*/true);
  return parser.parse();
}

}  // namespace donner::svg::parser
