#include "donner/svg/parser/TextPositionListParser.h"

#include <limits>
#include <optional>
#include <string>
#include <utility>

#include "donner/base/parser/LengthParser.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/css/parser/CssMathParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/parser/ListParser.h"

namespace donner::svg::parser {

namespace {

bool HasFunction(std::string_view item) {
  return item.find('(') != std::string_view::npos;
}

std::optional<Lengthd> ParseLengthItem(std::string_view item) {
  if (HasFunction(item)) {
    auto length =
        ParseLengthPercentage(css::parser::ValueParser::Parse(item), /*allowUserUnits=*/true);
    return length.hasResult() ? std::make_optional(std::move(length.result())) : std::nullopt;
  }

  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  const auto length = donner::parser::LengthParser::Parse(item, options);
  if (length.hasError() || length.result().consumedChars != item.size()) {
    return std::nullopt;
  }
  return length.result().length;
}

std::optional<double> ParseNumberItem(std::string_view item) {
  if (HasFunction(item)) {
    const auto components = css::parser::ValueParser::Parse(item);
    if (components.size() != 1 || !css::parser::IsMathFunction(components.front())) {
      return std::nullopt;
    }
    const auto number =
        css::parser::ParseMathNumber(components.front(), std::numeric_limits<double>::lowest(),
                                     std::numeric_limits<double>::max());
    // A number that depends on font metrics, such as `calc(1em / 1px)`, is not supported here.
    if (number.hasError() || !number.result().isConstant()) {
      return std::nullopt;
    }
    return number.result().constantValue;
  }

  const auto number = donner::parser::NumberParser::Parse(item);
  if (number.hasError() || number.result().consumedChars != item.size()) {
    return std::nullopt;
  }
  return number.result().number;
}

template <typename T>
ParseResult<SmallVector<T, 1>> ParseItems(std::string_view value, std::string_view itemName,
                                          std::optional<T> (*parseItem)(std::string_view)) {
  SmallVector<T, 1> list;
  std::optional<ParseDiagnostic> itemError;
  std::optional<ParseDiagnostic> listError = ListParser::Parse(value, [&](std::string_view item) {
    if (itemError) {
      return;
    }
    if (std::optional<T> parsed = parseItem(item)) {
      list.push_back(std::move(*parsed));
    } else {
      itemError = ParseDiagnostic::Error(
          RcString("Invalid " + std::string(itemName) + " value '" + std::string(item) + "'"),
          FileOffset::Offset(static_cast<size_t>(item.data() - value.data())));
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
