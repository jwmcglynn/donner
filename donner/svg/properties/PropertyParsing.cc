#include "donner/svg/properties/PropertyParsing.h"

#include <vector>

#include "donner/css/parser/CssMathParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/parser/LengthPercentageParser.h"

namespace donner::svg::parser {

namespace {

// Presentation attributes have a specificity of 0.
static constexpr css::Specificity kSpecificityPresentationAttribute =
    css::Specificity::FromABC(0, 0, 0);

/// Component-value tokenizations of presentation-attribute strings on this thread.
thread_local std::uint64_t gComponentValueTokenizations = 0;

std::span<const css::ComponentValue> TrimWhitespace(
    std::span<const css::ComponentValue> components) {
  while (!components.empty() && components.front().isToken<css::Token::Whitespace>()) {
    components = components.subspan(1);
  }
  while (!components.empty() && components.back().isToken<css::Token::Whitespace>()) {
    components = components.subspan(0, components.size() - 1);
  }

  return components;
}

/// The state a CSS-wide keyword sets, see https://www.w3.org/TR/css-cascade-3/#defaulting-keywords,
/// or \ref PropertyState::NotSet when \p ident is not one.
PropertyState CssWideKeywordState(std::string_view ident) {
  if (StringUtils::EqualsLowercase(ident, std::string_view("initial"))) {
    return PropertyState::ExplicitInitial;
  } else if (StringUtils::EqualsLowercase(ident, std::string_view("inherit"))) {
    return PropertyState::Inherit;
  } else if (StringUtils::EqualsLowercase(ident, std::string_view("unset"))) {
    return PropertyState::ExplicitUnset;
  }
  return PropertyState::NotSet;
}

}  // namespace

PropertyParseFnParams PropertyParseFnParams::Create(const css::Declaration& declaration,
                                                    css::Specificity specificity,
                                                    PropertyParseBehavior parseBehavior) {
  PropertyParseFnParams params;
  params.valueOrComponents = TrimWhitespace(declaration.values);
  params.parseBehavior = parseBehavior;

  if (const std::optional<RcString> ident = TryGetSingleIdent(params.components())) {
    params.explicitState = CssWideKeywordState(*ident);
  }

  params.specificity =
      declaration.important ? css::Specificity::Important(specificity) : specificity;

  return params;
}

PropertyParseFnParams PropertyParseFnParams::Create(const UnparsedProperty& property,
                                                    PropertyParseBehavior parseBehavior) {
  if (property.variableFromPresentation) {
    parseBehavior = PropertyParseBehavior::AllowUserUnits;
  }
  auto params = Create(property.declaration, property.specificity, parseBehavior);
  params.invalidAtComputedValueOnError = property.substituted;
  return params;
}

PropertyParseFnParams PropertyParseFnParams::CreateForAttribute(std::string_view value) {
  PropertyParseFnParams params;
  params.valueOrComponents = value;
  params.specificity = kSpecificityPresentationAttribute;
  params.parseBehavior = parser::PropertyParseBehavior::AllowUserUnits;

  params.explicitState = CssWideKeywordState(StringUtils::TrimCssWhitespace(value));
  // Only a comment or an escape makes the text of a keyword differ from its token.
  if (params.explicitState == PropertyState::NotSet &&
      (value.find('\\') != std::string_view::npos || value.find("/*") != std::string_view::npos)) {
    if (const std::optional<RcString> ident =
            TryGetSingleIdent(TrimWhitespace(params.components()))) {
      params.explicitState = CssWideKeywordState(*ident);
    }
  }

  return params;
}

std::span<const css::ComponentValue> PropertyParseFnParams::components() const {
  if (const std::string_view* str = std::get_if<std::string_view>(&valueOrComponents)) {
    if (!parsedComponents_) {
      ++gComponentValueTokenizations;
      parsedComponents_ = std::make_optional(css::parser::ValueParser::Parse(*str));
    }

    return parsedComponents_.value();
  } else {
    return std::get<std::span<const css::ComponentValue>>(valueOrComponents);
  }
}

std::uint64_t PropertyParseFnParams::componentValueTokenizationsForTesting() {
  return gComponentValueTokenizations;
}

std::optional<RcString> TryGetSingleIdent(std::span<const css::ComponentValue> components) {
  if (components.size() == 1) {
    const css::ComponentValue& component = components.front();
    if (const auto* ident = component.tryGetToken<css::Token::Ident>()) {
      return ident->value;
    }
  }

  return std::nullopt;
}

bool IsRollbackKeyword(std::string_view value) {
  const std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(value);
  const std::optional<RcString> ident = TryGetSingleIdent(TrimWhitespace(components));
  return ident && (ident->equalsLowercase("revert") || ident->equalsLowercase("revert-layer"));
}

ParseResult<std::optional<Lengthd>> ParseLengthPercentageOrAuto(
    std::span<const css::ComponentValue> components, bool allowUserUnits, double minClamp) {
  using ReturnType = std::optional<Lengthd>;

  if (auto maybeIdent = TryGetSingleIdent(components);
      maybeIdent && maybeIdent->equalsLowercase("auto")) {
    return ReturnType(std::nullopt);
  } else {
    return ParseLengthPercentage(components, allowUserUnits, /*allowPercentage=*/true, minClamp)
        .map<ReturnType>([](Lengthd value) { return value; });
  }
}

ParseResult<std::optional<Lengthd>> ParseNonNegativeLengthOrAuto(
    const PropertyParseFnParams& params) {
  return ParseLengthPercentageOrAuto(params.components(), params.allowUserUnits(),
                                     /*minClamp=*/0.0);
}

ParseResult<double> ParseAlphaValue(std::span<const css::ComponentValue> components) {
  if (components.size() == 1) {
    const css::ComponentValue& component = components.front();
    if (css::parser::IsMathFunction(component)) {
      auto parsed = css::parser::ParseMathNumberOrPercentage(
          component, /*scalePercentZeroToOne=*/true, 0.0, 1.0);
      if (parsed.hasError()) {
        return std::move(parsed.error());
      }
      if (parsed.result().isConstant()) {
        return Clamp(parsed.result().constantValue, 0.0, 1.0);
      }
    } else if (const auto* number = component.tryGetToken<css::Token::Number>()) {
      return Clamp(number->value, 0.0, 1.0);
    } else if (const auto* percentage = component.tryGetToken<css::Token::Percentage>()) {
      return Clamp(percentage->value / 100.0, 0.0, 1.0);
    }
  }

  ParseDiagnostic err;
  err.reason = "Invalid alpha value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

ParseResult<RcString> ParsePathDataProperty(std::span<const css::ComponentValue> components) {
  if (auto maybeIdent = TryGetSingleIdent(components);
      maybeIdent && maybeIdent->equalsLowercase("none")) {
    return RcString();
  } else if (components.size() == 1) {
    if (const auto* str = components[0].tryGetToken<css::Token::String>()) {
      return str->value;
    }
  }

  ParseDiagnostic err;
  err.reason = "Expected string or 'none'";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

}  // namespace donner::svg::parser
