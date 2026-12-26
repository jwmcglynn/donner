#include "donner/svg/components/animation/AnimationValueMath.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "donner/base/FormatNumber.h"
#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/base/parser/LengthParser.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/parser/AngleParser.h"
#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/CssAttributeValue.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/parser/ListParser.h"

namespace donner::svg::components {

bool IsContextualScalarAttribute(std::string_view attribute) {
  static constexpr std::array<std::string_view, 6> names = {"opacity",        "fill-opacity",
                                                            "stroke-opacity", "stop-opacity",
                                                            "flood-opacity",  "stroke-miterlimit"};
  return std::find(names.begin(), names.end(), attribute) != names.end();
}

bool IsContextualPaintAttribute(std::string_view attribute) {
  return attribute == "color" || attribute == "fill" || attribute == "stroke" ||
         attribute == "stop-color" || attribute == "flood-color" || attribute == "lighting-color";
}

std::optional<std::string> SerializeAnimationUrl(std::string_view href) {
  if (href.size() > (AnimationResourceBudget::kMaximumOutputBytes - 32) / 4) {
    return std::nullopt;
  }
  std::string result = "url(\"";
  result.reserve(href.size() * 4 + 32);
  constexpr char hex[] = "0123456789abcdef";
  for (const unsigned char character : href) {
    if (character < 32 || character == 127) {
      result += '\\';
      result += hex[character >> 4];
      result += hex[character & 15];
      result += ' ';
    } else {
      if (character == '\\' || character == '"') {
        result += '\\';
      }
      result += static_cast<char>(character);
    }
  }
  result += "\")";
  return result;
}

namespace {

/// Remove white space, and one comma if \p comma is set, from the start of \p input.
/// @return Whether anything was removed.
bool SkipListSpace(std::string_view& input, bool comma) {
  const std::size_t size = input.size();
  input.remove_prefix(std::min(input.find_first_not_of(" \t\n\r\f"), size));
  if (comma && input.starts_with(',')) {
    input.remove_prefix(1);
    SkipListSpace(input, false);
  }
  return input.size() != size;
}

/// Whether \p input starts with a number or a comment. A color, for example, does not.
bool StartsLengthList(std::string_view input) {
  return !input.empty() &&
         std::string_view("+-.0123456789/").find(input.front()) != std::string_view::npos;
}

/// Shortcut for \ref ParseLengthList: reads a list of plain lengths with white space or a comma
/// between them. Any other list, valid or not, returns nullopt and is left to the list parser.
std::optional<std::vector<Lengthd>> ParsePlainLengthList(std::string_view input,
                                                         std::size_t maximumCount,
                                                         bool keepLeading) {
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  std::vector<Lengthd> values;
  while (values.size() < maximumCount) {
    const auto parsed = donner::parser::LengthParser::Parse(input, options);
    if (parsed.hasError()) {
      return std::nullopt;
    }
    values.push_back(parsed.result().length);
    input.remove_prefix(parsed.result().consumedChars);
    if (input.empty()) {
      return values;
    }
    if (!SkipListSpace(input, true)) {
      return std::nullopt;
    }
    if (keepLeading && values.size() == maximumCount) {
      return values;
    }
  }
  return std::nullopt;
}

/// Parse one length of a list. A number out of range is clamped when \p clampNumbers is set, and
/// invalid otherwise.
std::optional<Lengthd> ParseListItem(const css::ComponentValue& item, std::string_view text,
                                     bool clampNumbers) {
  if (!item.is<css::Token>() ||
      (!clampNumbers && donner::parser::NumberParser::Parse(text).hasError())) {
    return std::nullopt;
  }
  const auto length = parser::ParseLengthPercentage(item, /*allowUserUnits=*/true);
  return length.hasResult() ? std::optional(length.result()) : std::nullopt;
}

/// Parse at most \p maximumCount lengths; a longer list is cut there when \p keepLeading is set,
/// without reading the rest, and rejected otherwise. See \ref ParseListItem for \p clampNumbers.
std::optional<std::vector<Lengthd>> ParseLengthList(std::string_view input,
                                                    std::size_t maximumCount, bool keepLeading,
                                                    bool clampNumbers) {
  SkipListSpace(input, false);
  if (!StartsLengthList(input)) {
    return std::nullopt;
  }
  if (auto plain = ParsePlainLengthList(input, maximumCount, keepLeading)) {
    return plain;
  }
  std::vector<Lengthd> values;
  bool valid = true;
  const auto error =
      parser::ListParser::Parse(input, [&](const css::ComponentValue& item, std::string_view text) {
        const auto length = ParseListItem(item, text, clampNumbers);
        valid = values.size() < maximumCount && length;
        if (valid) {
          values.push_back(*length);
        }
        return valid && !(keepLeading && values.size() == maximumCount);
      });
  return !error && valid && !values.empty() ? std::optional(std::move(values)) : std::nullopt;
}

}  // namespace

std::optional<std::vector<Lengthd>> ParseAnimationLengths(std::string_view input) {
  return ParseLengthList(input, AnimationResourceBudget::kMaximumNumbersPerValue,
                         /*keepLeading=*/false, /*clampNumbers=*/true);
}

std::optional<std::vector<Lengthd>> ParseAnimationOperandLengths(
    std::string_view input, const AnimationValueContext& context) {
  const std::size_t maximumCount = context.keepLeadingNumbers
                                       ? context.maximumNumbers
                                       : AnimationResourceBudget::kMaximumNumbersPerValue;
  return ParseLengthList(input, maximumCount, context.keepLeadingNumbers,
                         /*clampNumbers=*/context.maximumNumbers == 0);
}

namespace {

std::optional<double> ParseAnimationAngle(std::string_view input) {
  if (input.size() > AnimationResourceBudget::kMaximumPathValueBytes) {
    return std::nullopt;
  }
  const auto tokens = css::parser::ValueParser::Parse(StringUtils::TrimWhitespace(input));
  if (tokens.size() != 1) {
    return std::nullopt;
  }
  const auto angle =
      parser::ParseAngle(tokens.front(), parser::AngleParseOptions::AllowNumbersInDegrees);
  return angle.hasResult() && std::isfinite(angle.result()) ? std::optional(angle.result())
                                                            : std::nullopt;
}

std::optional<std::string> CombineAngles(std::string_view first, std::string_view second,
                                         double firstWeight, double secondWeight) {
  const auto a = ParseAnimationAngle(first);
  const auto b = ParseAnimationAngle(second);
  if (!a || !b) {
    return std::nullopt;
  }
  const double result = *a * firstWeight + *b * secondWeight;
  if (!std::isfinite(result)) {
    return std::nullopt;
  }
  return donner::detail::FormatNumberForSVG(result) + "rad";
}

}  // namespace

bool ValidAnimationNumericOperand(std::string_view input, const AnimationValueContext& context) {
  if (context.angleValue) {
    return parser::IsKeyword(input, "auto") || parser::IsKeyword(input, "auto-start-reverse") ||
           ParseAnimationAngle(input).has_value();
  }
  if (!context.maximumNumbers) {
    return true;
  }
  input = StringUtils::TrimWhitespace(input);
  const auto values = ParseAnimationOperandLengths(input, context);
  return values && values->size() <= context.maximumNumbers &&
         std::all_of(values->begin(), values->end(), [&](const Lengthd& value) {
           return value.unit == Lengthd::Unit::None ||
                  (context.percentageNumbers && value.unit == Lengthd::Unit::Percent);
         });
}

std::optional<Lengthd> ParseAnimationLength(std::string_view attribute, std::string_view value) {
  if (const auto lengths = ParseAnimationLengths(value); lengths && lengths->size() == 1) {
    return lengths->front();
  }
  if (attribute != "refX" && attribute != "refY") {
    return std::nullopt;
  }
  const bool x = attribute == "refX";
  const RcString keyword = parser::KeywordText(value);
  if (keyword == (x ? "left" : "top")) {
    return Lengthd(0, Lengthd::Unit::Percent);
  }
  if (keyword == "center") {
    return Lengthd(50, Lengthd::Unit::Percent);
  }
  if (keyword == (x ? "right" : "bottom")) {
    return Lengthd(100, Lengthd::Unit::Percent);
  }
  return std::nullopt;
}

namespace {

std::optional<css::RGBA> ParseColor(std::string_view input, const AnimationValueContext& context) {
  if (input.size() > AnimationResourceBudget::kMaximumPathValueBytes) {
    return std::nullopt;
  }
  auto parsed = css::parser::ColorParser::ParseString(input);
  if (parsed.hasError()) {
    return std::nullopt;
  }
  return parsed.result().isCurrentColor() ? context.currentColor : parsed.result().asRGBA();
}

double LinearColorChannel(double value) {
  value /= 255;
  return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

double EncodedColorChannel(double value) {
  return 255 * (value <= 0.0031308 ? value * 12.92 : 1.055 * std::pow(value, 1 / 2.4) - 0.055);
}

std::optional<std::string> CombineColors(css::RGBA first, css::RGBA second, double firstWeight,
                                         double secondWeight, bool linearRgb) {
  const auto channel = [firstWeight, secondWeight, linearRgb](uint8_t a, uint8_t b) {
    const double value =
        linearRgb ? EncodedColorChannel(std::clamp(
                        LinearColorChannel(a) * firstWeight + LinearColorChannel(b) * secondWeight,
                        0.0, 1.0))
                  : a * firstWeight + b * secondWeight;
    return static_cast<uint8_t>(std::round(std::clamp(value, 0.0, 255.0)));
  };
  const auto alpha = static_cast<uint8_t>(
      std::round(std::clamp(first.a * firstWeight + second.a * secondWeight, 0.0, 255.0)));
  return css::RGBA(channel(first.r, second.r), channel(first.g, second.g),
                   channel(first.b, second.b), alpha)
      .toHexString();
}

double ResolveAnimationLength(const Lengthd& length, const AnimationValueContext& context,
                              bool offset) {
  if (length.usesFontMetricUnit() && context.usedFallbackFontMetrics != nullptr) {
    *context.usedFallbackFontMetrics = true;
  }
  if (context.percentageNumbers && length.unit == Lengthd::Unit::Percent) {
    return length.value / 100;
  }
  if (!context.mappedLengths) {
    return length.toPixels(context.viewBox, context.fontMetrics, context.extent);
  }
  const bool displacement = offset || context.lengthValuesAreOffsets;
  if (length.unit == Lengthd::Unit::None) {
    return length.value * context.unitlessScale + (displacement ? 0 : context.unitlessOrigin);
  }
  const double pixels = length.toPixels(context.viewBox, context.fontMetrics, context.extent);
  return pixels +
         (length.unit == Lengthd::Unit::Percent && !displacement ? context.percentageOrigin : 0);
}

struct SplitCalcLength {
  double px = 0.0;
  double pct = 0.0;
};

std::optional<double> ParseSignedPercentTerm(std::string_view inner) {
  if (inner.empty() || (inner.front() != '+' && inner.front() != '-')) {
    return std::nullopt;
  }
  const double sign = inner.front() == '-' ? -1.0 : 1.0;
  inner = StringUtils::TrimWhitespace(inner.substr(1));
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  const auto second = donner::parser::LengthParser::Parse(inner, options);
  if (second.hasError() || !std::isfinite(second.result().length.value)) {
    return std::nullopt;
  }
  const Lengthd term = second.result().length;
  if (term.unit != Lengthd::Unit::Percent ||
      !StringUtils::TrimWhitespace(inner.substr(second.result().consumedChars)).empty()) {
    return std::nullopt;
  }
  return sign * term.value;
}

/// Parse a `calc(<length> +/- <percentage>)` produced by mixed length/percentage interpolation.
std::optional<SplitCalcLength> TryParseCalcPair(std::string_view& input) {
  if (input.size() < 6 ||
      !StringUtils::StartsWith<StringComparison::IgnoreCase>(input, std::string_view("calc("))) {
    return std::nullopt;
  }
  const std::size_t close = input.find(')');
  if (close == std::string_view::npos) {
    return std::nullopt;
  }
  std::string_view inner = StringUtils::TrimWhitespace(input.substr(5, close - 5));
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  const auto first = donner::parser::LengthParser::Parse(inner, options);
  if (first.hasError() || !std::isfinite(first.result().length.value) ||
      first.result().length.unit != Lengthd::Unit::Px) {
    return std::nullopt;
  }
  inner = StringUtils::TrimWhitespace(inner.substr(first.result().consumedChars));
  const std::optional<double> pct = ParseSignedPercentTerm(inner);
  if (!pct) {
    return std::nullopt;
  }
  input.remove_prefix(close + 1);
  return SplitCalcLength{first.result().length.value, *pct};
}

struct ParsedLengthItem {
  Lengthd length;
  std::optional<SplitCalcLength> calcPair;
};

/// Consume the separator after a list item: whitespace, a comma, or nothing before a signed number.
/// @return False when \p input continues without a valid separator or ends after a comma.
bool ConsumeLengthSeparator(std::string_view& input) {
  const auto trimmed = StringUtils::TrimWhitespace(input);
  const bool separated = trimmed.size() != input.size();
  input = trimmed;
  if (input.empty()) {
    return true;
  }
  if (input.front() == ',') {
    input = StringUtils::TrimWhitespace(input.substr(1));
    return !input.empty();
  }
  return separated || input.front() == '-' || input.front() == '+';
}

std::optional<std::vector<ParsedLengthItem>> ParseCalcAwareLengthList(std::string_view input,
                                                                      std::size_t maximumCount) {
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  std::vector<ParsedLengthItem> values;
  const parser::CssAttributeText attribute(input);
  input = StringUtils::TrimWhitespace(attribute.text());
  while (!input.empty()) {
    if (values.size() >= maximumCount) {
      return std::nullopt;
    }
    if (auto calc = TryParseCalcPair(input)) {
      values.push_back(ParsedLengthItem{Lengthd(), calc});
    } else {
      auto parsed = donner::parser::LengthParser::Parse(input, options);
      if (parsed.hasError() || !std::isfinite(parsed.result().length.value)) {
        return std::nullopt;
      }
      values.push_back(ParsedLengthItem{parsed.result().length, std::nullopt});
      input.remove_prefix(parsed.result().consumedChars);
    }
    if (!ConsumeLengthSeparator(input)) {
      return std::nullopt;
    }
  }
  return values.empty() ? std::nullopt : std::optional(std::move(values));
}

SplitCalcLength ToSplitCalc(const ParsedLengthItem& item, const AnimationValueContext& context,
                            bool isOffset) {
  if (item.calcPair) {
    return *item.calcPair;
  }
  if (item.length.unit == Lengthd::Unit::Percent) {
    return SplitCalcLength{0.0, item.length.value};
  }
  return SplitCalcLength{ResolveAnimationLength(item.length, context, isOffset), 0.0};
}

bool NeedsSplitCalc(const ParsedLengthItem& first, const ParsedLengthItem& second) {
  if (first.calcPair.has_value() || second.calcPair.has_value()) {
    return true;
  }
  if (first.length.unit == second.length.unit) {
    return false;
  }
  return first.length.unit == Lengthd::Unit::Percent ||
         second.length.unit == Lengthd::Unit::Percent;
}

bool AppendSplitCalcItem(std::string& output, const ParsedLengthItem& first,
                         const ParsedLengthItem& second, double firstWeight, double secondWeight,
                         const AnimationValueContext& context, bool secondIsOffset) {
  const SplitCalcLength a = ToSplitCalc(first, context, false);
  const SplitCalcLength b = ToSplitCalc(second, context, secondIsOffset);
  const double px = a.px * firstWeight + b.px * secondWeight;
  const double pct = a.pct * firstWeight + b.pct * secondWeight;
  if (!std::isfinite(px) || !std::isfinite(pct)) {
    return false;
  }
  if (pct == 0.0) {
    output.append(std::string_view(Lengthd(px, Lengthd::Unit::Px).toRcString()));
  } else if (px == 0.0) {
    output.append(std::string_view(Lengthd(pct, Lengthd::Unit::Percent).toRcString()));
  } else {
    output.append("calc(");
    output.append(donner::detail::FormatNumberForSVG(px));
    output.append(pct >= 0.0 ? "px + " : "px - ");
    output.append(donner::detail::FormatNumberForSVG(std::abs(pct)));
    output.append("%)");
  }
  return true;
}

bool AppendCalcAwareItem(std::string& output, const ParsedLengthItem& first,
                         const ParsedLengthItem& second, double firstWeight, double secondWeight,
                         const AnimationValueContext& context, bool secondIsOffset) {
  if (NeedsSplitCalc(first, second)) {
    return AppendSplitCalcItem(output, first, second, firstWeight, secondWeight, context,
                               secondIsOffset);
  }
  const bool sameUnit = first.length.unit == second.length.unit;
  const double a =
      sameUnit ? first.length.value : ResolveAnimationLength(first.length, context, false);
  const double b = sameUnit ? second.length.value
                            : ResolveAnimationLength(second.length, context, secondIsOffset);
  const double value = a * firstWeight + b * secondWeight;
  if (!std::isfinite(value)) {
    return false;
  }
  const Lengthd::Unit unit = sameUnit ? first.length.unit : Lengthd::Unit::None;
  output.append(std::string_view(Lengthd(value, unit).toRcString()));
  return true;
}

std::optional<std::string> CombineCalcAwareLengths(const std::vector<ParsedLengthItem>& first,
                                                   const std::vector<ParsedLengthItem>& second,
                                                   double firstWeight, double secondWeight,
                                                   const AnimationValueContext& context,
                                                   bool secondIsOffset) {
  if (first.size() != second.size()) {
    return std::nullopt;
  }
  std::string output;
  for (std::size_t i = 0; i < first.size(); ++i) {
    if (i != 0) {
      output.push_back(' ');
    }
    if (!AppendCalcAwareItem(output, first[i], second[i], firstWeight, secondWeight, context,
                             secondIsOffset)) {
      return std::nullopt;
    }
  }
  return output;
}

std::optional<std::string> TryCombineCalcAwareValues(std::string_view first,
                                                     std::string_view second, double firstWeight,
                                                     double secondWeight,
                                                     const AnimationValueContext& context,
                                                     bool secondIsOffset) {
  const auto a = ParseCalcAwareLengthList(first, AnimationResourceBudget::kMaximumNumbersPerValue);
  const auto b = ParseCalcAwareLengthList(second, AnimationResourceBudget::kMaximumNumbersPerValue);
  if (!a || !b) {
    return std::nullopt;
  }
  return CombineCalcAwareLengths(*a, *b, firstWeight, secondWeight, context, secondIsOffset);
}

double ResolveCalcAwareLength(const ParsedLengthItem& item, const AnimationValueContext& context) {
  if (item.calcPair) {
    return item.calcPair->px +
           ResolveAnimationLength(Lengthd(item.calcPair->pct, Lengthd::Unit::Percent), context,
                                  false);
  }
  return ResolveAnimationLength(item.length, context, false);
}

std::optional<double> TryCalcAwareValueDistance(std::string_view first, std::string_view second,
                                                const AnimationValueContext& context) {
  const auto a = ParseCalcAwareLengthList(first, AnimationResourceBudget::kMaximumNumbersPerValue);
  const auto b = ParseCalcAwareLengthList(second, AnimationResourceBudget::kMaximumNumbersPerValue);
  if (!a || !b || a->size() != b->size()) {
    return std::nullopt;
  }
  double distance = 0.0;
  for (std::size_t i = 0; i < a->size(); ++i) {
    distance = std::hypot(distance, ResolveCalcAwareLength((*a)[i], context) -
                                        ResolveCalcAwareLength((*b)[i], context));
  }
  return std::isfinite(distance) ? std::optional(distance) : std::nullopt;
}

std::optional<std::string> CombineLengths(const std::vector<Lengthd>& first,
                                          const std::vector<Lengthd>& second, double firstWeight,
                                          double secondWeight, const AnimationValueContext& context,
                                          bool secondIsOffset) {
  if (first.size() != second.size()) {
    return std::nullopt;
  }
  std::string output;
  for (std::size_t i = 0; i < first.size(); ++i) {
    const bool sameUnit = first[i].unit == second[i].unit;
    const double a = sameUnit ? first[i].value : ResolveAnimationLength(first[i], context, false);
    const double b =
        sameUnit ? second[i].value : ResolveAnimationLength(second[i], context, secondIsOffset);
    const double value = a * firstWeight + b * secondWeight;
    if (!std::isfinite(value)) {
      return std::nullopt;
    }
    if (i != 0) {
      output.push_back(' ');
    }
    const Lengthd::Unit unit =
        sameUnit ? first[i].unit
                 : (context.mappedLengths ? Lengthd::Unit::Px : Lengthd::Unit::None);
    output.append(std::string_view(Lengthd(value, unit).toRcString()));
  }
  return output;
}

/// A sum of lengths with at most one term for each unit. Absolute lengths share one unitless term.
using LengthSum = std::vector<Lengthd>;

bool IsFontRelative(const Lengthd& length) {
  return length.unit == Lengthd::Unit::Em || length.unit == Lengthd::Unit::Rem ||
         length.usesFontMetricUnit();
}

/// Whether a font-relative length has to be combined with a length in another unit.
bool MixesFontUnits(const std::vector<Lengthd>& first, const std::vector<Lengthd>& second) {
  if (first.size() != second.size()) {
    return false;
  }
  for (std::size_t i = 0; i < first.size(); ++i) {
    if (first[i].unit != second[i].unit &&
        (IsFontRelative(first[i]) || IsFontRelative(second[i]))) {
      return true;
    }
  }
  return false;
}

bool AddTerm(LengthSum& sum, const Lengthd& length, double weight) {
  Lengthd term =
      length.isAbsoluteSize() ? Lengthd(length.toPixels(Box2d(), FontMetrics())) : length;
  term.value *= weight;
  if (!std::isfinite(term.value)) {
    return false;
  }
  const auto same = std::find_if(sum.begin(), sum.end(),
                                 [&](const Lengthd& other) { return other.unit == term.unit; });
  if (same == sum.end()) {
    sum.push_back(term);
  } else {
    same->value += term.value;
    if (!std::isfinite(same->value)) {
      return false;
    }
  }
  return true;
}

/// Read the terms between the parentheses of a `calc()` sum. A number is refused, also 0, because
/// `calc()` cannot add it to a length.
std::optional<LengthSum> ReadSumTerms(std::string_view input) {
  constexpr std::string_view kPlus = " + ";
  LengthSum sum;
  while (true) {
    const std::size_t end = std::min(input.find(kPlus), input.size());
    const auto parsed = donner::parser::LengthParser::Parse(input.substr(0, end));
    if (parsed.hasError() || parsed.result().consumedChars != end ||
        !std::isfinite(parsed.result().length.value) ||
        parsed.result().length.unit == Lengthd::Unit::None ||
        !AddTerm(sum, parsed.result().length, 1)) {
      return std::nullopt;
    }
    if (end == input.size()) {
      return sum;
    }
    input.remove_prefix(end + kPlus.size());
  }
}

/// Remove one item of a list from the start of \p input: a `calc()` sum as written by \ref SumText,
/// or a plain length. Any other function is refused.
std::optional<LengthSum> TakeListItem(std::string_view& input) {
  constexpr std::string_view kCalc = "calc(";
  std::optional<LengthSum> sum;
  if (StringUtils::StartsWith<StringComparison::IgnoreCase>(input, kCalc)) {
    const std::size_t end = input.find(')');
    if (end == std::string_view::npos) {
      return std::nullopt;
    }
    sum = ReadSumTerms(input.substr(kCalc.size(), end - kCalc.size()));
    input.remove_prefix(end + 1);
    return sum;
  }
  const std::size_t end = std::min(input.find_first_of(" ,"), input.size());
  if (const auto length = ParseAnimationLengths(input.substr(0, end));
      length && length->size() == 1 && AddTerm(sum.emplace(), length->front(), 1)) {
    input.remove_prefix(end);
    return sum;
  }
  input.remove_prefix(end);
  return std::nullopt;
}

/// Read a list of lengths and `calc()` sums.
std::optional<std::vector<LengthSum>> ReadSumList(std::string_view input) {
  std::vector<LengthSum> sums;
  input = StringUtils::TrimWhitespace(input);
  while (!input.empty()) {
    auto sum = TakeListItem(input);
    if (!sum || sums.size() == AnimationResourceBudget::kMaximumNumbersPerValue) {
      return std::nullopt;
    }
    sums.push_back(std::move(*sum));
    input = StringUtils::TrimWhitespace(input);
    if (input.starts_with(',')) {
      input = StringUtils::TrimWhitespace(input.substr(1));
    }
  }
  return sums.empty() ? std::nullopt : std::optional(std::move(sums));
}

std::optional<std::vector<LengthSum>> SumsOf(const std::vector<Lengthd>& lengths) {
  std::vector<LengthSum> sums(lengths.size());
  for (std::size_t i = 0; i < lengths.size(); ++i) {
    if (!AddTerm(sums[i], lengths[i], 1)) {
      return std::nullopt;
    }
  }
  return sums;
}

/// Write one sum: a plain length if one term is left without the zeros, otherwise `calc()`.
std::string SumText(LengthSum sum) {
  std::erase_if(sum, [](const Lengthd& term) { return term.value == 0; });
  if (sum.empty()) {
    return "0";
  }
  if (sum.size() == 1) {
    return std::string(std::string_view(sum.front().toRcString()));
  }
  std::string output = "calc(";
  for (Lengthd& term : sum) {
    if (&term != &sum.front()) {
      output += " + ";
    }
    if (term.unit == Lengthd::Unit::None) {
      term.unit = Lengthd::Unit::Px;
    }
    output += std::string_view(term.toRcString());
  }
  return output + ")";
}

std::optional<std::string> CombineLengthSums(const std::vector<LengthSum>& first,
                                             const std::vector<LengthSum>& second,
                                             double firstWeight, double secondWeight) {
  if (first.size() != second.size()) {
    return std::nullopt;
  }
  std::string output;
  for (std::size_t i = 0; i < first.size(); ++i) {
    LengthSum sum;
    for (const Lengthd& term : first[i]) {
      if (!AddTerm(sum, term, firstWeight)) {
        return std::nullopt;
      }
    }
    for (const Lengthd& term : second[i]) {
      if (!AddTerm(sum, term, secondWeight)) {
        return std::nullopt;
      }
    }
    if (i != 0) {
      output.push_back(' ');
    }
    output += SumText(std::move(sum));
  }
  return output;
}

void ExpandNumberPair(std::optional<std::vector<Lengthd>>& values, bool numberPair) {
  if (numberPair && values && values->size() == 1) {
    values->push_back(values->front());
  }
}

/// Whether two lists have to be combined as \ref LengthSum values. A list that is not made of plain
/// lengths can hold sums of a lower layer.
bool NeedsLengthSums(const std::optional<std::vector<Lengthd>>& a,
                     const std::optional<std::vector<Lengthd>>& b,
                     const AnimationValueContext& context) {
  return context.keepFontUnits && (!a || !b || MixesFontUnits(*a, *b));
}

/// Combine two lists in which font-relative units meet other units.
/// @param a The lengths of \p first, or nullopt if it is not a list of plain lengths.
/// @param b The lengths of \p second, likewise.
/// @return The combined list, or nullopt if one of them is no list of lengths and sums.
std::optional<std::string> CombineFontUnits(std::string_view first, std::string_view second,
                                            const std::optional<std::vector<Lengthd>>& a,
                                            const std::optional<std::vector<Lengthd>>& b,
                                            double firstWeight, double secondWeight) {
  const auto firstSums = a ? SumsOf(*a) : ReadSumList(first);
  const auto secondSums = b ? SumsOf(*b) : ReadSumList(second);
  return firstSums && secondSums
             ? CombineLengthSums(*firstSums, *secondSums, firstWeight, secondWeight)
             : std::nullopt;
}

std::optional<double> AngleValueDistance(std::string_view first, std::string_view second) {
  const auto a = ParseAnimationAngle(first);
  const auto b = ParseAnimationAngle(second);
  if (!a || !b || !std::isfinite(*b - *a)) {
    return std::nullopt;
  }
  return std::abs(*b - *a);
}

std::optional<double> ColorValueDistance(std::string_view first, std::string_view second,
                                         const AnimationValueContext& context) {
  const auto ca = ParseColor(first, context);
  const auto cb = ParseColor(second, context);
  if (!ca || !cb) {
    return std::nullopt;
  }
  const auto channel = [&](uint8_t value) {
    return context.linearRgb ? LinearColorChannel(value) : static_cast<double>(value);
  };
  return std::hypot(channel(ca->r) - channel(cb->r), channel(ca->g) - channel(cb->g),
                    channel(ca->b) - channel(cb->b));
}

std::optional<std::string> TryCombineLengthOrCalcValues(std::string_view first,
                                                        std::string_view second, double firstWeight,
                                                        double secondWeight,
                                                        const AnimationValueContext& context,
                                                        bool secondIsOffset) {
  auto a = ParseAnimationOperandLengths(first, context);
  auto b = ParseAnimationOperandLengths(second, context);
  ExpandNumberPair(a, context.numberPair);
  ExpandNumberPair(b, context.numberPair);
  if (NeedsLengthSums(a, b, context)) {
    if (auto combined = CombineFontUnits(first, second, a, b, firstWeight, secondWeight)) {
      return combined;
    }
  }
  if (context.preserveCalcPercentage) {
    if (auto combined = TryCombineCalcAwareValues(first, second, firstWeight, secondWeight, context,
                                                  secondIsOffset)) {
      return combined;
    }
  }
  if (a && b) {
    return CombineLengths(*a, *b, firstWeight, secondWeight, context, secondIsOffset);
  }
  return std::nullopt;
}

}  // namespace

bool AnimationValueIsNonNegative(std::string_view attribute) {
  static constexpr std::array<std::string_view, 12> kNonNegative = {"width",
                                                                    "height",
                                                                    "r",
                                                                    "rx",
                                                                    "ry",
                                                                    "fr",
                                                                    "stroke-width",
                                                                    "stroke-dasharray",
                                                                    "font-size",
                                                                    "markerWidth",
                                                                    "markerHeight",
                                                                    "stroke-miterlimit"};
  return std::find(kNonNegative.begin(), kNonNegative.end(), attribute) != kNonNegative.end();
}

std::string ClampCombinedAnimationValue(std::string_view attribute, std::string value) {
  if (!AnimationValueIsNonNegative(attribute)) {
    return value;
  }
  // The reader of the value clamps a `calc()` sum with the font of the element.
  auto sums = ReadSumList(value);
  const auto negative = [](const LengthSum& sum) {
    return sum.size() == 1 && sum.front().value < 0;
  };
  if (!sums || std::none_of(sums->begin(), sums->end(), negative)) {
    return value;
  }
  std::string output;
  for (LengthSum& sum : *sums) {
    if (!output.empty()) {
      output.push_back(' ');
    }
    output += negative(sum) ? "0" : SumText(std::move(sum));
  }
  return output;
}

std::optional<std::string> CombineAnimationValues(std::string_view first, std::string_view second,
                                                  double firstWeight, double secondWeight,
                                                  const AnimationValueContext& context,
                                                  bool secondIsOffset) {
  if (!std::isfinite(firstWeight) || !std::isfinite(secondWeight)) {
    return std::nullopt;
  }
  if (context.angleValue) {
    return CombineAngles(first, second, firstWeight, secondWeight);
  }
  if (auto combined = TryCombineLengthOrCalcValues(first, second, firstWeight, secondWeight,
                                                   context, secondIsOffset)) {
    return combined;
  }
  const auto firstColor = ParseColor(first, context);
  const auto secondColor = ParseColor(second, context);
  if (firstColor && secondColor) {
    return CombineColors(*firstColor, *secondColor, firstWeight, secondWeight, context.linearRgb);
  }
  return std::nullopt;
}

std::optional<double> LengthValueDistance(std::span<const Lengthd> first,
                                          std::span<const Lengthd> second,
                                          const AnimationValueContext& context) {
  if (first.size() != second.size()) {
    return std::nullopt;
  }
  double distance = 0;
  for (std::size_t i = 0; i < first.size(); ++i) {
    distance = std::hypot(distance, ResolveAnimationLength(first[i], context, false) -
                                        ResolveAnimationLength(second[i], context, false));
  }
  return distance;
}

std::optional<double> AnimationValueDistance(std::string_view first, std::string_view second,
                                             const AnimationValueContext& context) {
  if (context.angleValue) {
    return AngleValueDistance(first, second);
  }
  if (context.preserveCalcPercentage) {
    if (auto distance = TryCalcAwareValueDistance(first, second, context)) {
      return distance;
    }
  }
  auto a = ParseAnimationOperandLengths(first, context);
  auto b = ParseAnimationOperandLengths(second, context);
  ExpandNumberPair(a, context.numberPair);
  ExpandNumberPair(b, context.numberPair);
  if (a && b && a->size() == b->size()) {
    return LengthValueDistance(*a, *b, context);
  }
  return ColorValueDistance(first, second, context);
}

}  // namespace donner::svg::components
