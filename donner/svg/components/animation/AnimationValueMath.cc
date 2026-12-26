#include "donner/svg/components/animation/AnimationValueMath.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "donner/base/FormatNumber.h"
#include "donner/base/StringUtils.h"
#include "donner/base/parser/LengthParser.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/parser/AngleParser.h"
#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/CssAttributeValue.h"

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

/// Parse at most \p maximumCount lengths; a longer list is cut there when \p keepLeading is set,
/// without reading the rest, and rejected otherwise.
std::optional<std::vector<Lengthd>> ParseLengthList(std::string_view input,
                                                    std::size_t maximumCount, bool keepLeading) {
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  std::vector<Lengthd> values;
  const parser::CssAttributeText attribute(input);
  input = StringUtils::TrimWhitespace(attribute.text());
  while (!input.empty()) {
    if (values.size() >= maximumCount) {
      if (keepLeading) {
        break;
      }
      return std::nullopt;
    }
    auto parsed = donner::parser::LengthParser::Parse(input, options);
    if (parsed.hasError() || !std::isfinite(parsed.result().length.value)) {
      return std::nullopt;
    }
    values.push_back(parsed.result().length);
    input.remove_prefix(parsed.result().consumedChars);
    if (!ConsumeLengthSeparator(input)) {
      return std::nullopt;
    }
  }
  return values.empty() ? std::nullopt : std::optional(std::move(values));
}

}  // namespace

std::optional<std::vector<Lengthd>> ParseAnimationLengths(std::string_view input) {
  return ParseLengthList(input, AnimationResourceBudget::kMaximumNumbersPerValue, false);
}

std::optional<std::vector<Lengthd>> ParseAnimationOperandLengths(
    std::string_view input, const AnimationValueContext& context) {
  return context.keepLeadingNumbers ? ParseLengthList(input, context.maximumNumbers, true)
                                    : ParseAnimationLengths(input);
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
  if (value == (x ? "left" : "top")) {
    return Lengthd(0, Lengthd::Unit::Percent);
  }
  if (value == "center") {
    return Lengthd(50, Lengthd::Unit::Percent);
  }
  if (value == (x ? "right" : "bottom")) {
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

}  // namespace

void ExpandNumberPair(std::optional<std::vector<Lengthd>>& values, bool numberPair) {
  if (numberPair && values && values->size() == 1) {
    values->push_back(values->front());
  }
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
  if (context.preserveCalcPercentage) {
    if (auto combined = TryCombineCalcAwareValues(first, second, firstWeight, secondWeight, context,
                                                  secondIsOffset)) {
      return combined;
    }
  }
  auto a = ParseAnimationOperandLengths(first, context);
  auto b = ParseAnimationOperandLengths(second, context);
  ExpandNumberPair(a, context.numberPair);
  ExpandNumberPair(b, context.numberPair);
  if (a && b) {
    return CombineLengths(*a, *b, firstWeight, secondWeight, context, secondIsOffset);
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
