#include "donner/svg/parser/ViewBoxParser.h"

#include "donner/base/StringUtils.h"
#include "donner/base/parser/details/ParserBase.h"
#include "donner/svg/parser/CssAttributeText.h"

namespace donner::svg::parser {

namespace {

/// Implementation class for \ref ViewBoxParser.
class ViewBoxParserImpl : public donner::parser::ParserBase {
public:
  /// Construct with the string to parse.
  explicit ViewBoxParserImpl(std::string_view str) : ParserBase(str) {}

  /// Parse the viewBox string.
  ParseResult<Box2d> parse() {
    skipWhitespace();
    double numbers[4];
    if (auto error = readNumbers(numbers)) {
      return std::move(error.value());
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
  ViewBoxParserImpl parser(css.text());
  return parser.parse();
}

}  // namespace donner::svg::parser
