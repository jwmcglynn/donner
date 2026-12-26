#include "donner/svg/parser/CssNumberParser.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>

#include "donner/base/StringUtils.h"
#include "donner/base/parser/LengthParser.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/css/ComponentValue.h"
#include "donner/css/parser/CssMathParser.h"
#include "donner/css/parser/details/ComponentValueParser.h"
#include "donner/css/parser/details/Tokenizer.h"
#include "donner/svg/parser/CssAttributeValue.h"

namespace donner::svg::parser {

namespace {

/// The result of a math function at the start of a text.
struct MathFunctionResult {
  double value = 0.0;  ///< Result of the function.
  size_t length = 0;   ///< Length of the function's text.
};

/// Moves an error about the text at \p offset to the string that contains the text.
ParseDiagnostic AtOffset(ParseDiagnostic error, size_t offset) {
  if (offset != 0) {
    error.range.start = error.range.start.addParentOffset(FileOffset::Offset(offset));
    error.range.end = error.range.end.addParentOffset(FileOffset::Offset(offset));
  }
  return error;
}

ParseDiagnostic UnexpectedDataAt(size_t offset) {
  return ParseDiagnostic::Error("Unexpected data at end of attribute", FileOffset::Offset(offset));
}

/// Evaluates a math function to a number. See \ref css::parser::ParseMathNumber.
using MathEvaluator = ParseResult<css::parser::CssMathScalar> (*)(const css::ComponentValue&,
                                                                  double minClamp, double maxClamp);

/**
 * Read the math function at the start of \p source.
 *
 * @return The result, an error if the function is invalid, or `std::nullopt` if \p source does not
 *   start with a math function.
 */
std::optional<ParseResult<MathFunctionResult>> ReadMathFunction(std::string_view source,
                                                                MathEvaluator evaluate,
                                                                double minClamp, double maxClamp) {
  if (source.find('(') == std::string_view::npos) {
    return std::nullopt;
  }

  css::parser::details::Tokenizer tokenizer(source);
  css::Token token = tokenizer.next();
  if (!token.is<css::Token::Function>()) {
    return std::nullopt;
  }

  css::parser::details::ComponentValueParsingContext context;
  const css::ComponentValue component = css::parser::details::consumeComponentValue(
      tokenizer, std::move(token), css::parser::details::ParseMode::Keep, context);
  if (!css::parser::IsMathFunction(component)) {
    return std::nullopt;
  }
  if (context.resourceLimitExceeded()) {
    return ParseDiagnostic::Error("Math function is too complex", FileOffset::Offset(0));
  }

  auto result = evaluate(component, minClamp, maxClamp);
  if (result.hasError()) {
    return std::move(result.error());
  }
  if (!result.result().isConstant()) {
    return ParseDiagnostic::Error("Math function in this attribute cannot depend on the font",
                                  FileOffset::Offset(0));
  }
  return MathFunctionResult{result.result().constantValue, tokenizer.endOffset()};
}

/// Reads \p source, which has no surrounding white space, as a single math function.
std::optional<ParseResult<double>> ReadSingleMathFunction(std::string_view source,
                                                          MathEvaluator evaluate, double minClamp,
                                                          double maxClamp) {
  auto function = ReadMathFunction(source, evaluate, minClamp, maxClamp);
  if (!function) {
    return std::nullopt;
  }
  if (function->hasError()) {
    return std::move(function->error());
  }
  if (function->result().length != source.size()) {
    return UnexpectedDataAt(function->result().length);
  }
  return function->result().value;
}

ParseResult<css::parser::CssMathScalar> EvaluateFraction(const css::ComponentValue& component,
                                                         double minClamp, double maxClamp) {
  return css::parser::ParseMathNumberOrPercentage(component, /*scalePercentZeroToOne=*/true,
                                                  minClamp, maxClamp);
}

/// Offset of \p part in \p text, or 0 if \p part is empty.
size_t OffsetIn(std::string_view text, std::string_view part) {
  return part.empty() ? 0 : static_cast<size_t>(part.data() - text.data());
}

}  // namespace

ParseResult<double> ParseNumberAttributeValue(std::string_view value, double minClamp) {
  const std::string_view source = StringUtils::TrimCssWhitespace(SkipSurroundingComments(value));
  const size_t offset = OffsetIn(value, source);

  auto number = donner::parser::NumberParser::Parse(source);
  if (number.hasResult() && number.result().consumedChars == source.size()) {
    return number.result().number;
  }

  if (auto function = ReadSingleMathFunction(source, &css::parser::ParseMathNumber, minClamp,
                                             std::numeric_limits<double>::max())) {
    return function->hasError() ? ParseResult<double>(AtOffset(function->error(), offset))
                                : std::move(*function);
  }
  return number.hasError() ? AtOffset(std::move(number.error()), offset)
                           : UnexpectedDataAt(offset + number.result().consumedChars);
}

ParseResult<double> ParseFractionAttributeValue(std::string_view value) {
  const std::string_view source = StringUtils::TrimCssWhitespace(SkipSurroundingComments(value));
  const size_t offset = OffsetIn(value, source);

  // A length without a unit is a number.
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  options.limitUnitToPercentage = true;
  auto length = donner::parser::LengthParser::Parse(source, options);
  if (length.hasResult() && length.result().consumedChars == source.size()) {
    const Lengthd& parsed = length.result().length;
    const double number =
        parsed.unit == Lengthd::Unit::Percent ? parsed.value / 100.0 : parsed.value;
    return std::clamp(number, 0.0, 1.0);
  }

  if (auto function = ReadSingleMathFunction(source, &EvaluateFraction, 0.0, 1.0)) {
    return function->hasError() ? ParseResult<double>(AtOffset(function->error(), offset))
                                : std::move(*function);
  }
  return length.hasError() ? AtOffset(std::move(length.error()), offset)
                           : UnexpectedDataAt(offset + length.result().consumedChars);
}

ParseResult<double> CssNumberListParserBase::readCssNumber(double minClamp) {
  ParseResult<double> number = readNumber();
  if (!number.hasError()) {
    return number;
  }

  const size_t offset = consumedChars();
  // Directly after a number, the name of a function is the number's unit, as in `5calc(3)`.
  const bool isUnit =
      offset > 0 && (StringUtils::IsAsciiDigit(str_[offset - 1]) || str_[offset - 1] == '.');
  if (isUnit) {
    return number;
  }
  auto function = ReadMathFunction(value_.substr(offset), &css::parser::ParseMathNumber, minClamp,
                                   std::numeric_limits<double>::max());
  if (!function) {
    return number;
  }
  if (function->hasError()) {
    return AtOffset(std::move(function->error()), offset);
  }
  take(function->result().length);
  return function->result().value;
}

}  // namespace donner::svg::parser
