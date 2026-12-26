#pragma once
/// @file

#include <cstdint>
#include <limits>
#include <memory>

#include "donner/base/EcsRegistry_fwd.h"
#include "donner/base/ParseResult.h"
#include "donner/base/Utils.h"
#include "donner/css/Declaration.h"
#include "donner/css/Specificity.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/properties/Property.h"

namespace donner::svg::parser {

/**
 * Represents an unparsed property, which is a CSS property that is element-specific and needs to be
 * matched with the actual element before it can be parsed and applied. For example, the `transform`
 * property.
 */
struct UnparsedProperty {
  /// CSS declaration, e.g. "transform: translate(10px, 20px);". Contains the name and list of \ref
  /// css::ComponentValue for the value.
  css::Declaration declaration;

  /// Specificity of the declaration.
  css::Specificity specificity;

  /// A presentation value hidden by an inline declaration, needed if that inline value is reset.
  std::shared_ptr<const css::Declaration> presentationVariable = nullptr;
  /// Geometry parsing still needs to validate this substituted value.
  bool substituted = false;
  /// The pending winner was authored as an SVG presentation attribute.
  bool variableFromPresentation = false;

  /// One unresolved declaration can own more than one longhand.
  std::shared_ptr<const css::Declaration> variableSource = nullptr;

  const css::Declaration& sourceDeclaration() const UTILS_LIFETIME_BOUND {
    return variableSource ? *variableSource : declaration;
  }
};

/**
 * Set the parse behavior for numbers. For properties set on the XML element, units can be omitted
 * and will be considered as "user units", which are equivalent to pixels. For properties set on the
 * CSS style attribute, units must be specified.
 *
 * When set to \ref PropertyParseBehavior::AllowUserUnits, the parser will accept numbers without
 * units, such as `15`.
 */
enum class PropertyParseBehavior {
  /// Require units for numbers, such as `15px`, with the exception of `0` which may be unitless.
  Default,
  /// Allow numbers without units, e.g. `15`.
  AllowUserUnits,
};

/**
 * Parameters for a property parse function.
 */
struct PropertyParseFnParams {
  /**
   * Create a new \ref PropertyParseFnParams from a declaration and specificity.
   *
   * @param declaration CSS declaration, e.g. "transform: translate(10px, 20px);".
   * @param specificity Specificity of the declaration.
   * @param parseBehavior Behavior for parsing numbers. See \ref PropertyParseBehavior.
   */
  static PropertyParseFnParams Create(
      const css::Declaration& declaration, css::Specificity specificity,
      PropertyParseBehavior parseBehavior = PropertyParseBehavior::Default);

  /// Build a deferred parse request without losing computed-value failure semantics.
  static PropertyParseFnParams Create(
      const UnparsedProperty& property,
      PropertyParseBehavior parseBehavior = PropertyParseBehavior::Default);

  /**
   * Create a new \ref PropertyParseFnParams from a declaration and specificity.
   *
   * @param value Presentation attribute value, e.g. "translate(10px, 20px)".
   */
  static PropertyParseFnParams CreateForAttribute(std::string_view value);

  /// Property value, which may either be a string or list of \ref css::ComponentValue.
  std::variant<std::string_view, std::span<const css::ComponentValue>> valueOrComponents;

  /// Explicit state of the property, such as "inherit", "initial" or "unset". If this is \ref
  /// PropertyState::NotSet, ignore this field and parse \ref valueOrComponents.
  PropertyState explicitState = PropertyState::NotSet;

  /// Specificity of the property, used for inheritance.
  css::Specificity specificity;

  /// For presentation attributes, values may be unitless, in which case they the spec says they are
  /// specified in "user units". See https://www.w3.org/TR/SVG2/types.html#syntax.
  PropertyParseBehavior parseBehavior = PropertyParseBehavior::Default;
  /// A type failure resets the winning property instead of exposing a lower declaration.
  bool invalidAtComputedValueOnError = false;

  /// Get the list of \ref css::ComponentValue for the property value.
  std::span<const css::ComponentValue> components() const UTILS_LIFETIME_BOUND;

  /// CSS component-value tokenizations performed by \ref components() on the calling thread,
  /// so counted tests can verify when presentation-attribute fast paths avoid tokenizing.
  [[nodiscard]] static std::uint64_t componentValueTokenizationsForTesting();

  /// Returns true if user units are allowed for the property.
  bool allowUserUnits() const { return parseBehavior == PropertyParseBehavior::AllowUserUnits; }

private:
  /// Parsed list of \ref css::ComponentValue for the property value.
  mutable std::optional<std::vector<css::ComponentValue>> parsedComponents_;
};

/**
 * Parse a property value into a \ref Property.
 *
 * @tparam T The type of the property value.
 * @param params Parameters for the property parse function.
 * @param callbackFn Function to parse the property value.
 * @param destination The property to set the value on.
 */
template <typename T, PropertyCascade kCascade, typename ParseCallbackFn>
std::optional<ParseDiagnostic> Parse(const PropertyParseFnParams& params,
                                     ParseCallbackFn callbackFn,
                                     Property<T, kCascade>* destination) {
  if (destination->isSpecified() && params.specificity < destination->specificity) {
    // Existing specificity is higher than the new one, so we don't need to parse.
    return std::nullopt;
  }

  // If the property is set to a built-in keyword, such as "inherit", the property has already been
  // parsed so we can just set based on the value of explicitState.
  if (params.explicitState != PropertyState::NotSet) {
    destination->set(params.explicitState, params.specificity);
    return std::nullopt;
  }

  auto result = callbackFn(params);
  if (result.hasError()) {
    if (params.invalidAtComputedValueOnError) {
      destination->set(PropertyState::ExplicitUnset, params.specificity);
      return std::nullopt;
    }
    // If there is a parse error, the CSS specification requires user agents to ignore the
    // declaration, and not modify the existing value.
    // See https://www.w3.org/TR/CSS2/syndata.html#ignore.
    return std::move(result.error());
  }

  destination->set(std::move(result.result()), params.specificity);
  return std::nullopt;
}

/// Parse a CSS path-data property using the renderer's string-or-none syntax.
/// @param components Trimmed CSS component values.
/// @return Path data, or a diagnostic for an unsupported value.
ParseResult<RcString> ParsePathDataProperty(std::span<const css::ComponentValue> components);

/**
 * If the components contain only a single ident, returns an RcString for that ident's contents.
 *
 * @param components Component values, which should already be trimmed.
 * @return A string if the components contain a single ident, otherwise std::nullopt.
 */
std::optional<RcString> TryGetSingleIdent(std::span<const css::ComponentValue> components);

/**
 * Whether a presentation attribute holds `revert` or `revert-layer`. These CSS-wide keywords roll
 * the attribute's own declaration back, which leaves the property as if the attribute were absent.
 * The property parsers do not support them.
 *
 * @param value Presentation attribute value, which may contain comments and escapes.
 */
bool IsRollbackKeyword(std::string_view value);

/**
 * Parse a `<length-percentage>`, which may optionally be set to "auto", in which case this returns
 * `std::nullopt`.
 *
 * @param components Component values, which should already be trimmed.
 * @param allowUserUnits Whether to allow unitless values, if this is a parse in the context of XML
 *   attributes.
 * @param minClamp Minimum of a CSS math function result. A negative literal is not clamped.
 * @return Return an optional, which is set to `std::nullopt` if the value is "auto", or a Length,
 * or a parse error.
 */
ParseResult<std::optional<Lengthd>> ParseLengthPercentageOrAuto(
    std::span<const css::ComponentValue> components, bool allowUserUnits,
    double minClamp = -std::numeric_limits<double>::infinity());

/**
 * Parse a property that takes a non-negative `<length-percentage>` or `auto`, such as `width` or
 * `rx`. A negative math function result is clamped to zero, see
 * https://www.w3.org/TR/css-values-4/#calc-range. A negative literal is kept, for the caller to
 * handle as invalid.
 *
 * @param params Property parameters.
 * @return The length, `std::nullopt` for `auto`, or a parse error.
 */
ParseResult<std::optional<Lengthd>> ParseNonNegativeLengthOrAuto(
    const PropertyParseFnParams& params);

/**
 * Parse an `<alpha-value>`, defined by CSS Color:
 * https://www.w3.org/TR/css-color/#typedef-alpha-value
 *
 * ```
 * <alpha-value> = <number> | <percentage>
 * ```
 *
 * Where if a number is specified, it's represented with `1.0` being `100%`.
 *
 * @param components
 * @return ParseResult<double> Parsed alpha value as a double, in the range of [0, 1].
 */
ParseResult<double> ParseAlphaValue(std::span<const css::ComponentValue> components);

}  // namespace donner::svg::parser
