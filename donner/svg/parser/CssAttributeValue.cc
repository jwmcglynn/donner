#include "donner/svg/parser/CssAttributeValue.h"

#include <utility>
#include <vector>

#include "donner/base/StringUtils.h"
#include "donner/base/parser/LengthParser.h"
#include "donner/css/ComponentValue.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/parser/ListParser.h"

namespace donner::svg::parser {

namespace {

/// Offset of \p part in \p text, or 0 if \p part is empty.
size_t OffsetIn(std::string_view text, std::string_view part) {
  return part.empty() ? 0 : static_cast<size_t>(part.data() - text.data());
}

/// Moves an error about the text at \p offset to the string that contains the text.
ParseDiagnostic AtOffset(ParseDiagnostic error, size_t offset) {
  if (offset != 0) {
    error.range.start = error.range.start.addParentOffset(FileOffset::Offset(offset));
    error.range.end = error.range.end.addParentOffset(FileOffset::Offset(offset));
  }
  return error;
}

/// Parses \p value with the CSS parser.
ParseResult<Lengthd> ParseCssLength(std::string_view value, double minClamp) {
  const std::string_view source = SkipSurroundingComments(value);
  const std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(source);
  auto result = ParseLengthPercentage(components, /*allowUserUnits=*/true,
                                      /*allowPercentage=*/true, minClamp);
  if (result.hasError()) {
    return AtOffset(std::move(result.error()), OffsetIn(value, source));
  }
  return result;
}

}  // namespace

std::string_view SkipSurroundingComments(std::string_view value) {
  if (value.find('/') == std::string_view::npos) {
    return value;
  }

  std::string_view single;
  size_t count = 0;
  const auto error =
      ListParser::Parse(value, [&](const css::ComponentValue&, std::string_view source) {
        single = source;
        ++count;
      });
  return !error && count == 1 ? single : value;
}

RcString KeywordText(std::string_view value) {
  value = StringUtils::TrimCssWhitespace(SkipSurroundingComments(value));
  if (value.find('\\') != std::string_view::npos) {
    const std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(value);
    const auto* ident =
        components.size() == 1 ? components.front().tryGetToken<css::Token::Ident>() : nullptr;
    if (ident != nullptr) {
      return ident->value;
    }
  }
  return RcString(value);
}

bool IsKeyword(std::string_view value, std::string_view keyword) {
  return KeywordText(value) == keyword;
}

ParseResult<Lengthd> ParseLengthAttributeValue(std::string_view value, double minClamp) {
  if (value.find_first_of("(\\") != std::string_view::npos) {
    return ParseCssLength(value, minClamp);
  }

  using donner::parser::LengthParser;

  const CssAttributeText attribute(value);
  const std::string_view source = StringUtils::TrimCssWhitespace(attribute.text());
  const size_t offset = OffsetIn(attribute.text(), source);
  LengthParser::Options options;
  options.unitOptional = true;

  auto result = LengthParser::Parse(source, options);
  if (result.hasError()) {
    // LengthParser refuses a number out of range, which CSS clamps.
    auto clamped = ParseCssLength(value, minClamp);
    return clamped.hasResult() ? std::move(clamped) : AtOffset(std::move(result.error()), offset);
  }
  if (result.result().consumedChars != source.size()) {
    ParseDiagnostic err;
    err.reason = "Unexpected data at end of attribute";
    err.range.start = FileOffset::Offset(offset + result.result().consumedChars);
    return err;
  }
  return result.result().length;
}

}  // namespace donner::svg::parser
