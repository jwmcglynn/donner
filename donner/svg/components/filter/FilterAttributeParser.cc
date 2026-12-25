#include "donner/svg/components/filter/FilterAttributeParser.h"

#include <algorithm>
#include <span>
#include <utility>
#include <vector>

#include "donner/base/StringUtils.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/svg/core/EnumKeywords.h"
#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/CssAttributeValue.h"

namespace donner::svg::components {
namespace {

using donner::parser::NumberParser;

/// Characters between the numbers of a list: CSS white space and the comma.
constexpr std::string_view kSeparators = " ,\t\n\r\f";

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

NumberList ParseNumberList(std::string_view value) {
  const parser::CssAttributeText attribute(value);
  value = attribute.text();
  NumberList list;
  while (true) {
    value.remove_prefix(std::min(value.find_first_not_of(kSeparators), value.size()));
    if (value.empty()) {
      return list;
    }
    const auto number = NumberParser::Parse(value);
    if (number.hasError()) {
      list.valid = false;
      return list;
    }
    list.values.push_back(number.result().number);
    value.remove_prefix(number.result().consumedChars);
  }
}

/// Value of a `<number-optional-number>` attribute.
struct NumberPair {
  double x = 0.0;  ///< First number.
  double y = 0.0;  ///< Second number, or the first if there is no valid second number.
};

std::optional<NumberPair> ParseNumberPair(std::string_view value) {
  const parser::CssAttributeText attribute(value);
  value = StringUtils::TrimCssWhitespace(attribute.text());
  const auto first = NumberParser::Parse(value);
  if (first.hasError()) {
    return std::nullopt;
  }
  NumberPair pair{first.result().number, first.result().number};
  value.remove_prefix(first.result().consumedChars);
  value.remove_prefix(std::min(value.find_first_not_of(kSeparators), value.size()));
  if (const auto second = NumberParser::Parse(value); second.hasResult()) {
    pair.y = second.result().number;
  }
  return pair;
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
    const NumberPair stdDeviation =
        ParseNumberPair(value).value_or(NumberPair{initial.stdDeviationX, initial.stdDeviationY});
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
    component.values = ParseNumberList(value).values;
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

}  // namespace donner::svg::components
