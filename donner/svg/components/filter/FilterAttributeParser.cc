#include "donner/svg/components/filter/FilterAttributeParser.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "donner/base/StringUtils.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/core/EnumKeywords.h"
#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/CssAttributeValue.h"
#include "donner/svg/parser/PreserveAspectRatioParser.h"

namespace donner::svg::components {
namespace {

using donner::parser::NumberParser;

/// Parses an attribute keyword by the CSS syntax rules, see \ref parser::KeywordText. Returns \p
/// initial if \p value is not one of the \p keywords.
template <typename Enum>
Enum ParseKeyword(std::span<const std::string_view> keywords, std::string_view value,
                  Enum initial) {
  return EnumFromKeyword(keywords, parser::KeywordText(value), initial);
}

/// Numbers at the start of a list attribute.
struct NumberList {
  std::vector<double> values;  ///< The numbers before the first invalid item.
  bool valid = true;           ///< False if the list has an invalid item.
};

/// Parses a list of numbers up to its first invalid item, and at most \p maximumCount numbers.
/// Leading commas and consecutive commas are rejected; a single trailing comma is accepted.
NumberList ParseNumberList(std::string_view value,
                           std::size_t maximumCount = std::numeric_limits<std::size_t>::max()) {
  const parser::CssAttributeText attribute(value);
  value = StringUtils::TrimCssWhitespace(attribute.text());
  NumberList list;
  while (!value.empty() && list.values.size() < maximumCount) {
    const auto number = NumberParser::Parse(value);
    if (number.hasError()) {
      list.valid = false;
      break;
    }
    list.values.push_back(number.result().number);
    value.remove_prefix(number.result().consumedChars);

    const std::string_view afterWs = StringUtils::TrimCssWhitespace(value);
    const bool hadWs = afterWs.size() != value.size();
    value = afterWs;
    if (value.empty()) {
      break;
    }
    if (value.front() == ',') {
      value.remove_prefix(1);
      value = StringUtils::TrimCssWhitespace(value);
      if (value.empty()) {
        break;
      }
      continue;
    }
    if (!hadWs && value.front() != '-' && value.front() != '+') {
      list.valid = false;
      break;
    }
  }
  return list;
}

/// Converts to an integer, towards zero. Returns \c std::nullopt if \p value is outside the range.
std::optional<int> CheckedInteger(double value, int minimum, int maximum) {
  if (!std::isfinite(value) || value < static_cast<double>(minimum) ||
      value > static_cast<double>(maximum)) {
    return std::nullopt;
  }
  return static_cast<int>(value);
}

/// Parses the number at the start of \p value, and ignores the rest.
std::optional<double> ParseNumberPrefix(std::string_view value) {
  const parser::CssAttributeText attribute(value);
  const auto number = NumberParser::Parse(StringUtils::TrimCssWhitespace(attribute.text()));
  return number.hasResult() ? std::optional(number.result().number) : std::nullopt;
}

/// Parses the integer at the start of \p value, and ignores the rest.
std::optional<int> ParseIntegerPrefix(std::string_view value) {
  const std::optional<double> number = ParseNumberPrefix(value);
  return number ? CheckedInteger(*number, std::numeric_limits<int>::min(),
                                 std::numeric_limits<int>::max())
                : std::nullopt;
}

/// Parses the `order` of an \ref xml_feConvolveMatrix. An order above the limit sets \ref
/// FEConvolveMatrixComponent::orderExceedsLimit, so that the filter fails closed.
void ParseConvolveOrder(FEConvolveMatrixComponent& component, std::string_view value) {
  const FEConvolveMatrixComponent initial;
  component.orderX = initial.orderX;
  component.orderY = initial.orderY;
  component.orderExceedsLimit = false;
  const std::optional<Vector2d> order = ParseFilterNumberPair(value);
  if (!order) {
    return;
  }

  const auto exceedsLimit = [](double number) {
    return std::isfinite(number) && number > static_cast<double>(kMaximumFilterConvolveOrder);
  };
  const std::optional<int> orderX = CheckedInteger(order->x, 1, kMaximumFilterConvolveOrder);
  const std::optional<int> orderY = CheckedInteger(order->y, 1, kMaximumFilterConvolveOrder);
  if (!orderX || !orderY) {
    component.orderExceedsLimit = exceedsLimit(order->x) || exceedsLimit(order->y);
    return;
  }
  component.orderX = *orderX;
  component.orderY = *orderY;
}

/// Attribute name and component field of a single number.
template <typename Component>
using NumberField = std::pair<std::string_view, double Component::*>;

/// Parses \p value into the field that \p fields has for \p name. Returns false if there is none.
template <typename Component>
bool ParseNumberField(Component& component, const Component& initial,
                      std::span<const NumberField<Component>> fields, std::string_view name,
                      std::string_view value) {
  for (const auto& [attribute, field] : fields) {
    if (attribute == name) {
      component.*field = ParseFilterNumber(value).value_or(initial.*field);
      return true;
    }
  }
  return false;
}

}  // namespace

std::optional<double> ParseFilterNumber(std::string_view value) {
  const parser::CssAttributeText attribute(value);
  value = StringUtils::TrimCssWhitespace(attribute.text());
  const auto number = NumberParser::Parse(value);
  if (number.hasError() || number.result().consumedChars != value.size()) {
    return std::nullopt;
  }
  return number.result().number;
}

bool HasOnlyOptionalTrailingComma(std::string_view value) {
  value = StringUtils::TrimCssWhitespace(value);
  if (!value.empty() && value.front() == ',') {
    value.remove_prefix(1);
    value = StringUtils::TrimCssWhitespace(value);
  }
  return value.empty();
}

std::optional<Vector2d> ParseFilterNumberPair(std::string_view value) {
  const parser::CssAttributeText attribute(value);
  value = StringUtils::TrimCssWhitespace(attribute.text());
  const auto first = NumberParser::Parse(value);
  if (first.hasError()) {
    return std::nullopt;
  }
  const double x = first.result().number;
  value.remove_prefix(first.result().consumedChars);
  const std::string_view afterWs = StringUtils::TrimCssWhitespace(value);
  const bool hadWs = afterWs.size() != value.size();
  value = afterWs;
  if (value.empty()) {
    return Vector2d(x, x);
  }
  if (value.front() == ',') {
    value.remove_prefix(1);
    value = StringUtils::TrimCssWhitespace(value);
    if (value.empty()) {
      return Vector2d(x, x);
    }
  } else if (!hadWs && value.front() != '-' && value.front() != '+') {
    return std::nullopt;
  }
  const auto second = NumberParser::Parse(value);
  if (second.hasError()) {
    return std::nullopt;
  }
  const double y = second.result().number;
  value.remove_prefix(second.result().consumedChars);
  if (!HasOnlyOptionalTrailingComma(value)) {
    return std::nullopt;
  }
  return Vector2d(x, y);
}

std::optional<Vector2d> ParseKernelUnitLength(std::string_view value) {
  // A third number already makes the value invalid, so a long list is not stored.
  const NumberList list = ParseNumberList(value, /*maximumCount=*/3);
  const std::vector<double>& values = list.values;
  if (!list.valid || values.empty() || values.size() > 2 ||
      !std::ranges::all_of(values,
                           [](double number) { return std::isfinite(number) && number > 0.0; })) {
    return std::nullopt;
  }
  return Vector2d(values.front(), values.back());
}

bool ParseFilterAttribute(FEGaussianBlurComponent& component, std::string_view name,
                          std::string_view value) {
  if (name != "edgeMode") {
    return false;
  }
  component.edgeMode =
      ParseKeyword(kFilterEdgeModeKeywords, value, FEGaussianBlurComponent().edgeMode);
  return true;
}

bool ParseFilterAttribute(FEDropShadowComponent& component, std::string_view name,
                          std::string_view value) {
  const FEDropShadowComponent initial;
  if (name == "dx") {
    component.dx = ParseFilterNumber(value).value_or(initial.dx);
  } else if (name == "dy") {
    component.dy = ParseFilterNumber(value).value_or(initial.dy);
  } else if (name == "stdDeviation") {
    const Vector2d stdDeviation = ParseFilterNumberPair(value).value_or(
        Vector2d(initial.stdDeviationX, initial.stdDeviationY));
    component.stdDeviationX = stdDeviation.x;
    component.stdDeviationY = stdDeviation.y;
  } else {
    return false;
  }
  return true;
}

bool ParseFilterAttribute(FEColorMatrixComponent& component, std::string_view name,
                          std::string_view value) {
  if (name == "type") {
    component.type = ParseKeyword(kColorMatrixTypeKeywords, value, FEColorMatrixComponent().type);
  } else if (name == "values") {
    NumberList list = ParseNumberList(value);
    component.values = list.valid ? std::move(list.values) : std::vector<double>();
  } else {
    return false;
  }
  return true;
}

bool ParseFilterAttribute(FEFuncComponent& component, std::string_view name,
                          std::string_view value) {
  const FEFuncComponent initial(component.channel);
  if (name == "type") {
    component.type = ParseKeyword(kTransferFunctionTypeKeywords, value, initial.type);
    return true;
  }
  if (name == "tableValues") {
    NumberList list = ParseNumberList(value);
    component.tableValues = list.valid ? std::move(list.values) : std::vector<double>();
    return true;
  }

  static constexpr NumberField<FEFuncComponent> kNumbers[] = {
      {"slope", &FEFuncComponent::slope},         {"intercept", &FEFuncComponent::intercept},
      {"amplitude", &FEFuncComponent::amplitude}, {"exponent", &FEFuncComponent::exponent},
      {"offset", &FEFuncComponent::offset},
  };
  return ParseNumberField<FEFuncComponent>(component, initial, kNumbers, name, value);
}

bool ParseFilterAttribute(FEConvolveMatrixComponent& component, std::string_view name,
                          std::string_view value) {
  const FEConvolveMatrixComponent initial;
  if (name == "order") {
    ParseConvolveOrder(component, value);
  } else if (name == "kernelMatrix") {
    NumberList list = ParseNumberList(value);
    component.kernelMatrix = list.valid ? std::move(list.values) : std::vector<double>();
  } else if (name == "divisor") {
    component.divisor = ParseFilterNumber(value);
  } else if (name == "bias") {
    component.bias = ParseFilterNumber(value).value_or(initial.bias);
  } else if (name == "targetX") {
    component.targetX = ParseIntegerPrefix(value);
  } else if (name == "targetY") {
    component.targetY = ParseIntegerPrefix(value);
  } else if (name == "edgeMode") {
    component.edgeMode = ParseKeyword(kFilterEdgeModeKeywords, value, initial.edgeMode);
  } else if (name == "kernelUnitLength") {
    component.kernelUnitLength = ParseKernelUnitLength(value);
  } else if (name == "preserveAlpha") {
    component.preserveAlpha = parser::IsKeyword(value, "true");
  } else {
    return false;
  }
  return true;
}

bool ParseFilterAttribute(FEDiffuseLightingComponent& component, std::string_view name,
                          std::string_view value) {
  static constexpr NumberField<FEDiffuseLightingComponent> kNumbers[] = {
      {"surfaceScale", &FEDiffuseLightingComponent::surfaceScale},
      {"diffuseConstant", &FEDiffuseLightingComponent::diffuseConstant},
  };
  if (!ParseNumberField<FEDiffuseLightingComponent>(component, FEDiffuseLightingComponent(),
                                                    kNumbers, name, value)) {
    return false;
  }
  component.diffuseConstant = std::max(0.0, component.diffuseConstant);
  return true;
}

bool ParseFilterAttribute(FESpecularLightingComponent& component, std::string_view name,
                          std::string_view value) {
  static constexpr NumberField<FESpecularLightingComponent> kNumbers[] = {
      {"surfaceScale", &FESpecularLightingComponent::surfaceScale},
      {"specularConstant", &FESpecularLightingComponent::specularConstant},
      {"specularExponent", &FESpecularLightingComponent::specularExponent},
  };
  if (!ParseNumberField<FESpecularLightingComponent>(component, FESpecularLightingComponent(),
                                                     kNumbers, name, value)) {
    return false;
  }
  component.specularConstant = std::max(0.0, component.specularConstant);
  return true;
}

bool ParseFilterAttribute(LightSourceComponent& component, std::string_view name,
                          std::string_view value) {
  using Light = LightSourceComponent;
  static constexpr NumberField<Light> kDistantNumbers[] = {
      {"azimuth", &Light::azimuth},
      {"elevation", &Light::elevation},
  };
  // A point light has the first three.
  static constexpr NumberField<Light> kSpotNumbers[] = {
      {"x", &Light::x},
      {"y", &Light::y},
      {"z", &Light::z},
      {"pointsAtX", &Light::pointsAtX},
      {"pointsAtY", &Light::pointsAtY},
      {"pointsAtZ", &Light::pointsAtZ},
      {"specularExponent", &Light::spotExponent},
  };
  if (component.type == Light::Type::Spot && name == "limitingConeAngle") {
    component.limitingConeAngle = ParseFilterNumber(value);
    return true;
  }
  std::span<const NumberField<Light>> numbers = kSpotNumbers;
  if (component.type == Light::Type::Distant) {
    numbers = kDistantNumbers;
  } else if (component.type == Light::Type::Point) {
    numbers = numbers.first(3);
  }
  return ParseNumberField<Light>(component, Light(component.type), numbers, name, value);
}

bool ParseFilterAttribute(FEDisplacementMapComponent& component, std::string_view name,
                          std::string_view value) {
  const FEDisplacementMapComponent initial;
  if (name == "scale") {
    component.scale = ParseFilterNumber(value).value_or(initial.scale);
  } else if (name == "xChannelSelector") {
    component.xChannelSelector =
        ParseKeyword(kChannelSelectorKeywords, value, initial.xChannelSelector);
  } else if (name == "yChannelSelector") {
    component.yChannelSelector =
        ParseKeyword(kChannelSelectorKeywords, value, initial.yChannelSelector);
  } else {
    return false;
  }
  return true;
}

bool ParseFilterAttribute(FEMorphologyComponent& component, std::string_view name,
                          std::string_view value) {
  const FEMorphologyComponent initial;
  if (name == "operator") {
    component.op = ParseKeyword(kMorphologyOperatorKeywords, value, initial.op);
  } else if (name == "radius") {
    const Vector2d radius =
        ParseFilterNumberPair(value).value_or(Vector2d(initial.radiusX, initial.radiusY));
    component.radiusX = radius.x;
    component.radiusY = radius.y;
  } else {
    return false;
  }
  return true;
}

bool ParseFilterAttribute(FETurbulenceComponent& component, std::string_view name,
                          std::string_view value) {
  const FETurbulenceComponent initial;
  if (name == "baseFrequency") {
    const Vector2d frequency = ParseFilterNumberPair(value).value_or(
        Vector2d(initial.baseFrequencyX, initial.baseFrequencyY));
    component.baseFrequencyX = frequency.x;
    component.baseFrequencyY = frequency.y;
  } else if (name == "numOctaves") {
    const std::optional<double> number = ParseFilterNumber(value);
    const std::optional<int> numOctaves =
        number ? CheckedInteger(*number, std::numeric_limits<int>::min(),
                                std::numeric_limits<int>::max())
               : std::nullopt;
    component.numOctaves = numOctaves.value_or(initial.numOctaves);
  } else if (name == "seed") {
    component.seed = ParseFilterNumber(value).value_or(initial.seed);
  } else if (name == "stitchTiles") {
    component.stitchTiles = parser::IsKeyword(value, "stitch");
  } else if (name == "type") {
    component.type = ParseKeyword(kTurbulenceTypeKeywords, value, initial.type);
  } else {
    return false;
  }
  return true;
}

bool ParseFilterAttribute(FEImageComponent& component, std::string_view name,
                          std::string_view value) {
  if (name != "preserveAspectRatio") {
    return false;
  }
  const auto parsed = parser::PreserveAspectRatioParser::Parse(value);
  component.preserveAspectRatio =
      parsed.hasResult() ? parsed.result() : FEImageComponent().preserveAspectRatio;
  return true;
}

}  // namespace donner::svg::components
