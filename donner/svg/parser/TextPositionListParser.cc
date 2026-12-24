#include "donner/svg/parser/TextPositionListParser.h"

#include <limits>
#include <optional>
#include <string>
#include <utility>

#include "donner/css/ComponentValue.h"
#include "donner/css/parser/CssMathParser.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/parser/ListParser.h"

namespace donner::svg::parser {

namespace {

std::optional<Lengthd> ParseLengthItem(const css::ComponentValue& item) {
  auto length = ParseLengthPercentage(item, /*allowUserUnits=*/true);
  return length.hasResult() ? std::make_optional(length.result()) : std::nullopt;
}

std::optional<double> ParseNumberItem(const css::ComponentValue& item) {
  if (const auto* number = item.tryGetToken<css::Token::Number>()) {
    return number->value;
  }
  if (!css::parser::IsMathFunction(item)) {
    return std::nullopt;
  }

  const auto number = css::parser::ParseMathNumber(item, std::numeric_limits<double>::lowest(),
                                                   std::numeric_limits<double>::max());
  // A number that depends on font metrics, such as `calc(1em / 1px)`, is not supported here.
  if (number.hasError() || !number.result().isConstant()) {
    return std::nullopt;
  }
  return number.result().constantValue;
}

template <typename T>
ParseResult<SmallVector<T, 1>> ParseItems(
    std::string_view value, std::string_view itemName,
    std::optional<T> (*parseItem)(const css::ComponentValue&)) {
  SmallVector<T, 1> list;
  std::optional<ParseDiagnostic> itemError;
  std::optional<ParseDiagnostic> listError =
      ListParser::Parse(value, [&](const css::ComponentValue& item, std::string_view source) {
        if (itemError) {
          return;
        }
        if (std::optional<T> parsed = parseItem(item)) {
          list.push_back(std::move(*parsed));
        } else {
          itemError = ParseDiagnostic::Error(
              RcString("Invalid " + std::string(itemName) + " value '" + std::string(source) + "'"),
              FileOffset::Offset(static_cast<size_t>(source.data() - value.data())));
        }
      });
  if (itemError) {
    return std::move(*itemError);
  }
  if (listError) {
    return std::move(*listError);
  }
  return list;
}

}  // namespace

ParseResult<SmallVector<Lengthd, 1>> ParseTextLengthList(std::string_view value) {
  return ParseItems<Lengthd>(value, "length", &ParseLengthItem);
}

ParseResult<SmallVector<double, 1>> ParseTextRotateList(std::string_view value) {
  return ParseItems<double>(value, "rotate", &ParseNumberItem);
}

}  // namespace donner::svg::parser
