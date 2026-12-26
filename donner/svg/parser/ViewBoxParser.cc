#include "donner/svg/parser/ViewBoxParser.h"

#include <limits>

#include "donner/base/StringUtils.h"
#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/CssNumberParser.h"

namespace donner::svg::parser {

namespace {

/// Implementation class for \ref ViewBoxParser.
class ViewBoxParserImpl : public CssNumberListParserBase {
public:
  /// Construct with the attribute value, and its text without comments.
  ViewBoxParserImpl(std::string_view value, std::string_view text)
      : CssNumberListParserBase(value, text) {}

  /// Parse the viewBox string.
  ParseResult<Box2d> parse() {
    skipWhitespace();
    double numbers[4];
    for (int i = 0; i < 4; ++i) {
      if (i != 0) {
        skipCommaWhitespace();
      }
      // The width and height cannot be negative, so a math function is clamped to 0 there.
      auto number = readCssNumber(/*minClamp=*/i < 2 ? std::numeric_limits<double>::lowest() : 0.0);
      if (number.hasError()) {
        return std::move(number.error());
      }
      numbers[i] = number.result();
    }

    if (numbers[2] < 0.0 || numbers[3] < 0.0) {
      ParseDiagnostic err;
      err.reason = "Width and height should be positive";
      return err;
    }

    if (!StringUtils::TrimCssWhitespace(remaining_).empty()) {
      ParseDiagnostic err;
      err.reason = "Expected end of string";
      err.range = currentRange(0, 1);
      return err;
    }

    return Box2d({numbers[0], numbers[1]}, {numbers[0] + numbers[2], numbers[1] + numbers[3]});
  }
};

}  // namespace

ParseResult<Box2d> ViewBoxParser::Parse(std::string_view str) {
  const CssAttributeText css(str);
  ViewBoxParserImpl parser(str, css.text());
  return parser.parse();
}

}  // namespace donner::svg::parser
