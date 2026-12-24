#include "donner/css/parser/ConditionParser.h"

#include <algorithm>
#include <limits>
#include <variant>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Length.h"
#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"
#include "donner/base/Utils.h"
#include "donner/css/Selector.h"
#include "donner/css/parser/CssMathParser.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/SelectorParser.h"
#include "donner/css/parser/ValueParser.h"

namespace donner::css::parser {

namespace {

using Values = std::span<const ComponentValue>;

/// Three-valued logic of https://www.w3.org/TR/mediaqueries-4/#evaluating, ordered so that `and` is
/// the minimum and `or` the maximum.
enum class Truth : std::uint8_t { False, Unknown, True };

Truth ToTruth(bool value) {
  return value ? Truth::True : Truth::False;
}

Truth Not(Truth value) {
  return static_cast<Truth>(static_cast<int>(Truth::True) - static_cast<int>(value));
}

bool IsWhitespace(const ComponentValue& value) {
  return value.isToken<Token::Whitespace>();
}

bool IsDelim(const ComponentValue& value, char delim) {
  const auto* token = value.tryGetToken<Token::Delim>();
  return token != nullptr && token->value == delim;
}

Values Trim(Values values UTILS_LIFETIME_BOUND) {
  while (!values.empty() && IsWhitespace(values.front())) {
    values = values.subspan(1);
  }
  while (!values.empty() && IsWhitespace(values.back())) {
    values = values.first(values.size() - 1);
  }
  return values;
}

/// The name of \p values if they are a single identifier, otherwise null.
const RcString* SingleIdent(Values values UTILS_LIFETIME_BOUND) {
  const auto* ident = values.size() == 1 ? values.front().tryGetToken<Token::Ident>() : nullptr;
  return ident ? &ident->value : nullptr;
}

/// Contents of a parenthesized block, or null for any other component.
const std::vector<ComponentValue>* Parenthesized(const ComponentValue& value UTILS_LIFETIME_BOUND) {
  const auto* block = std::get_if<SimpleBlock>(&value.value);
  return block && block->associatedToken == Token::indexOf<Token::Parenthesis>() ? &block->values
                                                                                 : nullptr;
}

/// Reads the components of a condition, skipping whitespace between them. Returned pointers refer
/// to the components, not to the reader.
class ConditionReader {
public:
  explicit ConditionReader(Values values UTILS_LIFETIME_BOUND) : values_(Trim(values)) {}

  bool empty() const { return values_.empty(); }

  const ComponentValue* peek() const { return values_.empty() ? nullptr : &values_.front(); }

  const ComponentValue* next() {
    const ComponentValue* result = peek();
    if (result) {
      values_ = Trim(values_.subspan(1));
    }
    return result;
  }

  const RcString* peekIdent() const { return SingleIdent(values_.first(empty() ? 0 : 1)); }

  bool peekKeyword(std::string_view keyword) const {
    const RcString* ident = peekIdent();
    return ident && ident->equalsLowercase(keyword);
  }

  bool takeKeyword(std::string_view keyword) {
    const bool found = peekKeyword(keyword);
    if (found) {
      next();
    }
    return found;
  }

private:
  Values values_;  ///< Components left to read, viewing the caller's condition.
};

/// Evaluate the rest of `X [and X]*` or `X [or X]*` after its first operand, which has the value
/// \p first. Returns std::nullopt if the components do not follow the grammar.
template <typename Operand>
std::optional<Truth> EvaluateOperators(ConditionReader& reader, Truth first, bool allowOr,
                                       const Operand& operand) {
  const bool isOr = allowOr && reader.peekKeyword("or");
  while (reader.takeKeyword(isOr ? "or" : "and")) {
    const std::optional<Truth> next = operand();
    if (!next) {
      return std::nullopt;
    }
    first = isOr ? std::max(first, *next) : std::min(first, *next);
  }
  return reader.empty() ? std::optional(first) : std::nullopt;
}

/**
 * Evaluate `not X`, `X [and X]*` or `X [or X]*`, the shape that media and supports conditions
 * share.
 *
 * @param reader Condition to consume.
 * @param allowOr Whether a top-level `or` is permitted.
 * @param evaluateInParens Evaluates one operand, returning std::nullopt if it is not an operand.
 * @return The value, or std::nullopt if the components do not follow the grammar.
 */
template <typename EvaluateInParens>
std::optional<Truth> EvaluateCondition(ConditionReader reader, bool allowOr,
                                       const EvaluateInParens& evaluateInParens) {
  const auto operand = [&]() -> std::optional<Truth> {
    const ComponentValue* value = reader.next();
    return value ? evaluateInParens(*value) : std::nullopt;
  };
  const bool negated = reader.takeKeyword("not");
  const std::optional<Truth> first = operand();
  if (!first) {
    return std::nullopt;
  }
  if (negated) {
    return reader.empty() ? std::optional(Not(*first)) : std::nullopt;
  }
  return EvaluateOperators(reader, *first, allowOr, operand);
}

/// Comparison in a media feature, oriented as `feature <op> value`.
enum class Comparison : std::uint8_t { Less, LessOrEqual, Equal, GreaterOrEqual, Greater };

Comparison Flip(Comparison comparison) {
  return static_cast<Comparison>(static_cast<int>(Comparison::Greater) -
                                 static_cast<int>(comparison));
}

bool Compare(double feature, Comparison comparison, double value) {
  // Unit conversion of a length such as 2.54cm is not exact.
  const bool equal = NearEquals(feature, value, 1e-6);
  switch (comparison) {
    case Comparison::Less: return !equal && feature < value;
    case Comparison::LessOrEqual: return equal || feature < value;
    case Comparison::Equal: return equal;
    case Comparison::GreaterOrEqual: return equal || feature > value;
    case Comparison::Greater: return !equal && feature > value;
  }
  UTILS_UNREACHABLE();
}

/// Operands of a media feature in range syntax, with the comparisons between them.
struct RangeSyntax {
  std::vector<Values> operands;  ///< Views of the components passed to SplitRange.
  std::vector<Comparison> comparisons;
};

/// Read the comparison operator at the start of \p values, returning its number of components, or
/// zero if there is none.
std::size_t ReadComparison(Values values, Comparison& comparison) {
  if (IsDelim(values.front(), '=')) {
    comparison = Comparison::Equal;
    return 1;
  }
  const bool less = IsDelim(values.front(), '<');
  if (!less && !IsDelim(values.front(), '>')) {
    return 0;
  }
  if (values.size() > 1 && IsDelim(values[1], '=')) {
    comparison = less ? Comparison::LessOrEqual : Comparison::GreaterOrEqual;
    return 2;
  }
  comparison = less ? Comparison::Less : Comparison::Greater;
  return 1;
}

RangeSyntax SplitRange(Values values UTILS_LIFETIME_BOUND) {
  RangeSyntax result;
  std::size_t start = 0;
  for (std::size_t i = 0; i < values.size();) {
    Comparison comparison = Comparison::Equal;
    const std::size_t length = ReadComparison(values.subspan(i), comparison);
    if (length == 0) {
      ++i;
      continue;
    }
    result.operands.push_back(Trim(values.subspan(start, i - start)));
    result.comparisons.push_back(comparison);
    i += length;
    start = i;
  }
  result.operands.push_back(Trim(values.subspan(start)));
  return result;
}

/// Whether both comparisons of `a < feature < b` point the same way, as the grammar requires.
bool HaveSameDirection(Comparison first, Comparison second) {
  return (first < Comparison::Equal && second < Comparison::Equal) ||
         (first > Comparison::Equal && second > Comparison::Equal);
}

/// A supported media feature with its value in the environment.
struct MediaFeature {
  enum class Type : std::uint8_t { Length, Ratio, Resolution, Integer, Flag, Keyword };

  std::string_view name;  ///< Feature name, a string literal.
  Type type;
  double value = 0.0;          ///< Value of a numeric feature.
  std::string_view keyword{};  ///< Value of a keyword feature, a string literal.

  /// Whether the feature accepts `min-`, `max-` and comparisons.
  bool isRange() const { return type != Type::Flag && type != Type::Keyword; }
};

/// Evaluates media queries against one environment.
class MediaQueryEvaluator {
public:
  explicit MediaQueryEvaluator(const MediaEnvironment& environment) : environment_(environment) {
    metrics_.viewportSize = environment.viewportSize;
  }

  bool hasUnknownPart() const { return hasUnknownPart_; }

  bool matches(Values query) {
    const std::optional<Truth> result = evaluateQuery(ConditionReader(query));
    if (!result) {
      hasUnknownPart_ = true;
    }
    return result == Truth::True;
  }

private:
  std::optional<Truth> evaluateQuery(ConditionReader reader) {
    ConditionReader afterModifier = reader;
    const bool negated = afterModifier.takeKeyword("not");
    if (negated || afterModifier.takeKeyword("only")) {
      if (afterModifier.peekIdent()) {
        const std::optional<Truth> result = evaluateTypeQuery(afterModifier);
        return negated && result ? std::optional(Not(*result)) : result;
      }
    }
    return reader.peekIdent() && !reader.peekKeyword("not")
               ? evaluateTypeQuery(reader)
               : evaluateMediaCondition(reader, /*allowOr=*/true);
  }

  /// Evaluate `<media-type> [ and <media-condition-without-or> ]?`.
  std::optional<Truth> evaluateTypeQuery(ConditionReader reader) {
    for (const std::string_view reserved : {"only", "not", "and", "or", "layer"}) {
      if (reader.peekKeyword(reserved)) {
        return std::nullopt;
      }
    }
    const bool typeMatches =
        reader.peekKeyword("all") ||
        reader.peekKeyword(environment_.settings.mediaType == MediaType::Print ? "print"
                                                                               : "screen");
    reader.next();
    if (reader.empty()) {
      return ToTruth(typeMatches);
    }
    if (!reader.takeKeyword("and")) {
      return std::nullopt;
    }
    const std::optional<Truth> condition = evaluateMediaCondition(reader, /*allowOr=*/false);
    return condition ? std::optional(std::min(ToTruth(typeMatches), *condition)) : std::nullopt;
  }

  std::optional<Truth> evaluateMediaCondition(ConditionReader reader, bool allowOr) {
    return EvaluateCondition(
        reader, allowOr, [this](const ComponentValue& value) { return evaluateInParens(value); });
  }

  std::optional<Truth> evaluateInParens(const ComponentValue& value) {
    std::optional<Truth> result;
    if (const auto* contents = Parenthesized(value)) {
      result = evaluateMediaCondition(ConditionReader(*contents), /*allowOr=*/true);
      if (!result) {
        result = evaluateFeature(Trim(*contents));
      }
    } else if (!value.is<Function>()) {
      return std::nullopt;
    }
    if (!result) {
      // The grammar reserves every other function and block for future use, with an unknown value.
      hasUnknownPart_ = true;
      return Truth::Unknown;
    }
    return result;
  }

  std::optional<MediaFeature> findFeature(Values values) const {
    const RcString* name = SingleIdent(values);
    return name ? findFeature(std::string_view(*name)) : std::nullopt;
  }

  std::optional<MediaFeature> findFeature(std::string_view name) const {
    using Type = MediaFeature::Type;
    const Vector2d& viewport = environment_.viewportSize;
    const bool dark = environment_.settings.colorScheme == ColorScheme::Dark;
    const MediaFeature features[] = {
        {"width", Type::Length, viewport.x},
        {"height", Type::Length, viewport.y},
        {"aspect-ratio", Type::Ratio, viewport.x / viewport.y},
        {"orientation", Type::Keyword, 0.0, viewport.y >= viewport.x ? "portrait" : "landscape"},
        {"resolution", Type::Resolution, environment_.settings.resolution},
        {"prefers-color-scheme", Type::Keyword, 0.0, dark ? "dark" : "light"},
        {"color", Type::Integer, 8.0},
        {"color-index", Type::Integer, 0.0},
        {"monochrome", Type::Integer, 0.0},
        {"grid", Type::Flag, 0.0},
        // Deprecated, but still required. The viewport is the only output size a document knows.
        {"device-width", Type::Length, viewport.x},
        {"device-height", Type::Length, viewport.y},
        {"device-aspect-ratio", Type::Ratio, viewport.x / viewport.y},
    };
    for (const MediaFeature& feature : features) {
      if (StringUtils::EqualsLowercase(name, feature.name)) {
        return feature;
      }
    }
    return std::nullopt;
  }

  /// Evaluate a `<media-feature>`, or return std::nullopt if it is malformed or unsupported.
  std::optional<Truth> evaluateFeature(Values values) const {
    if (values.size() == 1) {
      const std::optional<MediaFeature> feature = findFeature(values);
      return feature ? std::optional(ToTruth(feature->type == MediaFeature::Type::Keyword ||
                                             feature->value != 0.0))
                     : std::nullopt;
    }
    const auto colon = std::ranges::find_if(
        values, [](const ComponentValue& value) { return value.isToken<Token::Colon>(); });
    if (colon == values.end()) {
      return evaluateRange(values);
    }
    const auto length = static_cast<std::size_t>(colon - values.begin());
    return evaluatePlain(Trim(values.first(length)), Trim(values.subspan(length + 1)));
  }

  /// Evaluate `<mf-name> : <mf-value>`.
  std::optional<Truth> evaluatePlain(Values nameValues, Values value) const {
    const RcString* name = SingleIdent(nameValues);
    if (!name) {
      return std::nullopt;
    }
    if (const std::optional<MediaFeature> feature = findFeature(nameValues)) {
      if (feature->type != MediaFeature::Type::Keyword) {
        return compare(*feature, Comparison::Equal, value);
      }
      const RcString* keyword = SingleIdent(value);
      return keyword ? evaluateKeyword(*feature, *keyword) : std::nullopt;
    }
    const std::string_view prefix = std::string_view(*name).substr(0, 4);
    const bool isMinimum = StringUtils::EqualsLowercase(prefix, std::string_view("min-"));
    if (!isMinimum && !StringUtils::EqualsLowercase(prefix, std::string_view("max-"))) {
      return std::nullopt;
    }
    const auto feature = findFeature(std::string_view(*name).substr(4));
    return feature ? compareRange(*feature,
                                  isMinimum ? Comparison::GreaterOrEqual : Comparison::LessOrEqual,
                                  value)
                   : std::nullopt;
  }

  static std::optional<Truth> evaluateKeyword(const MediaFeature& feature,
                                              const RcString& keyword) {
    const auto isOneOf = [&](std::string_view first, std::string_view second) {
      return keyword.equalsLowercase(first) || keyword.equalsLowercase(second);
    };
    const bool known =
        feature.name == "orientation" ? isOneOf("portrait", "landscape") : isOneOf("light", "dark");
    return known ? std::optional(ToTruth(keyword.equalsLowercase(feature.keyword))) : std::nullopt;
  }

  /// Evaluate `<mf-range>`, which has one or two comparison operators.
  std::optional<Truth> evaluateRange(Values values) const {
    const RangeSyntax range = SplitRange(values);
    switch (range.comparisons.size()) {
      case 1: return evaluateComparison(range);
      case 2: return evaluateInterval(range);
      default: return std::nullopt;
    }
  }

  /// Evaluate `feature < value` or `value < feature`.
  std::optional<Truth> evaluateComparison(const RangeSyntax& range) const {
    if (const auto feature = findFeature(range.operands[0])) {
      return compareRange(*feature, range.comparisons[0], range.operands[1]);
    }
    const auto feature = findFeature(range.operands[1]);
    return feature ? compareRange(*feature, Flip(range.comparisons[0]), range.operands[0])
                   : std::nullopt;
  }

  /// Evaluate `value < feature < value`.
  std::optional<Truth> evaluateInterval(const RangeSyntax& range) const {
    const auto feature = findFeature(range.operands[1]);
    if (!feature || !HaveSameDirection(range.comparisons[0], range.comparisons[1])) {
      return std::nullopt;
    }
    const auto first = compareRange(*feature, Flip(range.comparisons[0]), range.operands[0]);
    const auto second = compareRange(*feature, range.comparisons[1], range.operands[2]);
    return first && second ? std::optional(std::min(*first, *second)) : std::nullopt;
  }

  std::optional<Truth> compareRange(const MediaFeature& feature, Comparison comparison,
                                    Values value) const {
    return feature.isRange() ? compare(feature, comparison, value) : std::nullopt;
  }

  std::optional<Truth> compare(const MediaFeature& feature, Comparison comparison,
                               Values value) const {
    const std::optional<double> number = parseValue(feature.type, value);
    return number ? std::optional(ToTruth(Compare(feature.value, comparison, *number)))
                  : std::nullopt;
  }

  std::optional<double> parseValue(MediaFeature::Type type, Values values) const {
    if (type == MediaFeature::Type::Ratio) {
      return parseRatio(values);
    }
    if (values.size() != 1) {
      return std::nullopt;
    }
    switch (type) {
      case MediaFeature::Type::Length: return parseLength(values.front());
      case MediaFeature::Type::Resolution: return parseResolution(values.front());
      case MediaFeature::Type::Integer: return parseInteger(values.front());
      case MediaFeature::Type::Flag: {
        const std::optional<double> flag = parseInteger(values.front());
        return flag == 0.0 || flag == 1.0 ? flag : std::nullopt;
      }
      default: return std::nullopt;
    }
  }

  std::optional<double> parseLength(const ComponentValue& value) const {
    std::optional<Lengthd> length;
    if (const auto* dimension = value.tryGetToken<Token::Dimension>()) {
      if (dimension->suffixUnit) {
        length = Lengthd(dimension->value, *dimension->suffixUnit);
      }
    } else if (const auto* number = value.tryGetToken<Token::Number>()) {
      if (number->value == 0.0) {
        length = Lengthd(0.0, Lengthd::Unit::Px);
      }
    } else if (IsMathFunction(value)) {
      const auto result = ParseMathLength(value, /*allowPercentage=*/false);
      if (result.hasResult()) {
        length = result.result();
      }
    }
    if (!length) {
      return std::nullopt;
    }
    return length->toPixels(Box2d::WithSize(environment_.viewportSize), metrics_);
  }

  static std::optional<double> parseInteger(const ComponentValue& value) {
    if (IsMathFunction(value)) {
      const auto result = ParseMathInteger(value);
      return result.hasResult() ? std::optional<double>(result.result()) : std::nullopt;
    }
    const auto* number = value.tryGetToken<Token::Number>();
    return number && number->type == NumberType::Integer ? std::optional(number->value)
                                                         : std::nullopt;
  }

  /// Parse a `<resolution>` or `infinite` in device pixels per CSS pixel.
  static std::optional<double> parseResolution(const ComponentValue& value) {
    if (const auto* ident = value.tryGetToken<Token::Ident>()) {
      return ident->value.equalsLowercase("infinite")
                 ? std::optional(std::numeric_limits<double>::infinity())
                 : std::nullopt;
    }
    const auto* dimension = value.tryGetToken<Token::Dimension>();
    if (!dimension) {
      return std::nullopt;
    }
    const RcString& unit = dimension->suffixString;
    if (unit.equalsLowercase("dppx") || unit.equalsLowercase("x")) {
      return dimension->value;
    } else if (unit.equalsLowercase("dpi")) {
      return dimension->value / 96.0;
    } else if (unit.equalsLowercase("dpcm")) {
      return dimension->value * 2.54 / 96.0;
    }
    return std::nullopt;
  }

  static std::optional<double> parseRatioNumber(Values values) {
    if (values.size() != 1) {
      return std::nullopt;
    }
    if (IsMathFunction(values.front())) {
      const auto result = ParseMathNumber(values.front(), 0.0);
      return result.hasResult() && !result.result().expr
                 ? std::optional(result.result().constantValue)
                 : std::nullopt;
    }
    const auto* number = values.front().tryGetToken<Token::Number>();
    return number && number->value >= 0.0 ? std::optional(number->value) : std::nullopt;
  }

  static std::optional<double> parseRatio(Values values) {
    const auto slash = std::ranges::find_if(
        values, [](const ComponentValue& value) { return IsDelim(value, '/'); });
    const auto length = static_cast<std::size_t>(slash - values.begin());
    const std::optional<double> width = parseRatioNumber(Trim(values.first(length)));
    if (slash == values.end()) {
      return width;
    }
    const std::optional<double> height = parseRatioNumber(Trim(values.subspan(length + 1)));
    if (!width || !height) {
      return std::nullopt;
    }
    return *height == 0.0 ? std::numeric_limits<double>::infinity() : *width / *height;
  }

  const MediaEnvironment& environment_;
  FontMetrics metrics_;  ///< Initial font metrics, which relative units in media queries use.
  bool hasUnknownPart_ = false;
};

bool IsSelectorSupported(const Selector& selector);

/// Whether every argument of a pseudo-class survived parsing. The forgiving pseudo-classes drop the
/// arguments they do not understand, but `selector()` tests whether all of them are understood.
bool HasSupportedArguments(const PseudoClassSelector& pseudo) {
  if (!pseudo.selector) {
    return true;
  }
  if (pseudo.argsIfFunction && !Trim(*pseudo.argsIfFunction).empty() &&
      !pseudo.ident.equalsLowercase("nth-child") &&
      !pseudo.ident.equalsLowercase("nth-last-child")) {
    const auto commas = std::ranges::count_if(
        *pseudo.argsIfFunction,
        [](const ComponentValue& value) { return value.isToken<Token::Comma>(); });
    if (pseudo.selector->entries.size() != static_cast<std::size_t>(commas) + 1) {
      return false;
    }
  }
  return IsSelectorSupported(*pseudo.selector);
}

bool IsSelectorSupported(const Selector& selector) {
  return std::ranges::all_of(selector.entries, [](const ComplexSelector& complex) {
    return complex.isValid() && std::ranges::all_of(complex.entries, [](const auto& entry) {
             return std::ranges::all_of(entry.compoundSelector.entries, [](const auto& simple) {
               const auto* pseudo = std::get_if<PseudoClassSelector>(&simple);
               return !pseudo || HasSupportedArguments(*pseudo);
             });
           });
  });
}

/// Evaluate `selector( <complex-selector> )`.
bool SupportsSelector(Values argument) {
  const ParseResult<Selector> selector = SelectorParser::ParseComponents(argument);
  return selector.hasResult() && selector.result().entries.size() == 1 &&
         IsSelectorSupported(selector.result());
}

/// Evaluate a single declaration, or return std::nullopt if \p values are not one.
std::optional<bool> SupportsDeclaration(Values values, SupportsDeclarationFn supportsDeclaration) {
  values = Trim(values);
  if (values.empty() || !values.front().isToken<Token::Ident>() ||
      std::ranges::any_of(
          values, [](const ComponentValue& value) { return value.isToken<Token::Semicolon>(); })) {
    return std::nullopt;
  }
  std::vector<ComponentValue> copy(values.begin(), values.end());
  const std::vector<Declaration> declarations = DeclarationListParser::ParseRuleDeclarations(copy);
  if (declarations.size() != 1) {
    return std::nullopt;
  }
  return supportsDeclaration != nullptr && supportsDeclaration(declarations.front());
}

std::optional<Truth> EvaluateSupportsInParens(const ComponentValue& value,
                                              SupportsDeclarationFn supportsDeclaration) {
  if (const auto* function = std::get_if<Function>(&value.value)) {
    return ToTruth(function->name.equalsLowercase("selector") &&
                   SupportsSelector(function->values));
  }
  const auto* contents = Parenthesized(value);
  if (!contents) {
    return std::nullopt;
  }
  // The grammar reserves blocks that are neither a condition nor a declaration, as false.
  return ToTruth(EvaluateImportSupports(*contents, supportsDeclaration).value_or(false));
}

}  // namespace

MediaQueryResult EvaluateMediaQueryList(std::span<const ComponentValue> query,
                                        const MediaEnvironment& environment) {
  if (Trim(query).empty()) {
    return {.matches = true};
  }
  MediaQueryEvaluator evaluator(environment);
  bool matches = false;
  for (;;) {
    const auto comma = std::ranges::find_if(
        query, [](const ComponentValue& value) { return value.isToken<Token::Comma>(); });
    const auto length = static_cast<std::size_t>(comma - query.begin());
    matches |= evaluator.matches(query.first(length));
    if (comma == query.end()) {
      return {.matches = matches, .hasUnknownPart = evaluator.hasUnknownPart()};
    }
    query = query.subspan(length + 1);
  }
}

MediaQueryResult EvaluateMediaQueryList(std::string_view query,
                                        const MediaEnvironment& environment) {
  return EvaluateMediaQueryList(ValueParser::Parse(query), environment);
}

std::optional<bool> EvaluateSupportsCondition(std::span<const ComponentValue> condition,
                                              SupportsDeclarationFn supportsDeclaration) {
  const std::optional<Truth> result =
      EvaluateCondition(ConditionReader(condition), /*allowOr=*/true,
                        [supportsDeclaration](const ComponentValue& value) {
                          return EvaluateSupportsInParens(value, supportsDeclaration);
                        });
  return result ? std::optional(*result == Truth::True) : std::nullopt;
}

std::optional<bool> EvaluateImportSupports(std::span<const ComponentValue> argument,
                                           SupportsDeclarationFn supportsDeclaration) {
  if (const auto condition = EvaluateSupportsCondition(argument, supportsDeclaration)) {
    return condition;
  }
  return SupportsDeclaration(argument, supportsDeclaration);
}

}  // namespace donner::css::parser
