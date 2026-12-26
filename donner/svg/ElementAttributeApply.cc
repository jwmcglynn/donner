#include "donner/svg/ElementAttributeApply.h"

#include <array>
#include <cctype>
#include <cmath>
#include <entt/entity/fwd.hpp>  // entt::type_list, entt::type_list_element
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseResult.h"
#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/base/StringUtils.h"
#include "donner/base/parser/LengthParser.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/css/VariableSubstitution.h"
#include "donner/css/parser/ConditionParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/AllSVGElements.h"  // IWYU pragma: keep
#include "donner/svg/SVGAnimateElement.h"
#include "donner/svg/SVGAnimateTransformElement.h"
#include "donner/svg/SVGClipPathElement.h"
#include "donner/svg/SVGFilterElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGMarkerElement.h"
#include "donner/svg/SVGSetElement.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/DocumentMedia.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/HyperlinkComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/animation/AnimateMotionComponent.h"
#include "donner/svg/components/animation/AnimateTransformComponent.h"
#include "donner/svg/components/animation/AnimateValueComponent.h"
#include "donner/svg/components/animation/AnimationTimingComponent.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"
#include "donner/svg/components/filter/FilterAttributeParser.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/filter/FilterUnits.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/LinearGradientComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/paint/RadialGradientComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/shape/LineComponent.h"
#include "donner/svg/components/shape/PolyComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/core/MaskUnits.h"
#include "donner/svg/parser/AngleParser.h"
#include "donner/svg/parser/AnimationAttributeParser.h"
#include "donner/svg/parser/ClockValueParser.h"
#include "donner/svg/parser/CssAttributeText.h"
#include "donner/svg/parser/CssAttributeValue.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/parser/ListParser.h"
#include "donner/svg/parser/PathParser.h"
#include "donner/svg/parser/PointsListParser.h"  // IWYU pragma: keep, used by PointsListParser
#include "donner/svg/parser/PreserveAspectRatioParser.h"
#include "donner/svg/parser/TextPositionListParser.h"
#include "donner/svg/parser/ViewBoxParser.h"

namespace donner::svg {

using namespace parser;

using xml::XMLQualifiedNameRef;

namespace {

bool IsAlwaysGenericAttribute(const XMLQualifiedNameRef& name) {
  return name == XMLQualifiedNameRef("id") || name == XMLQualifiedNameRef("class") ||
         name == XMLQualifiedNameRef("style");
}

/// Per SVG 2 section 16.1.3, when both `href` and `xlink:href` are specified on an element,
/// `href` takes precedence and `xlink:href` is ignored.
bool IsOverriddenXLinkHref(const SVGElement& element, const XMLQualifiedNameRef& name) {
  return name == XMLQualifiedNameRef("xlink", "href") &&
         element.hasAttribute(XMLQualifiedNameRef("href"));
}

std::optional<double> ParseNumberNoSuffix(std::string_view str) {
  str = StringUtils::TrimCssWhitespace(str);
  const auto maybeResult = donner::parser::NumberParser::Parse(str);
  if (maybeResult.hasResult()) {
    if (maybeResult.result().consumedChars != str.size()) {
      // We had extra characters, treat as invalid.
      return std::nullopt;
    }

    return maybeResult.result().number;
  } else {
    return std::nullopt;
  }
}

/// Parses a length attribute, or adds a warning and returns \c std::nullopt. See
/// \ref ParseLengthAttributeValue for \p minClamp.
std::optional<Lengthd> ParseLengthAttribute(
    AttributeParseContext& context, std::string_view value,
    double minClamp = -std::numeric_limits<double>::infinity()) {
  auto length = ParseLengthAttributeValue(value, minClamp);
  if (length.hasError()) {
    context.addSubparserWarning(std::move(length.error()), value);
    return std::nullopt;
  }
  return length.result();
}

/// The entries of a text positioning list, or the empty list with a warning when \p list has an
/// error.
template <typename T>
SmallVector<T, 1> ListOrEmpty(AttributeParseContext& context, std::string_view value,
                              ParseResult<SmallVector<T, 1>> list) {
  if (list.hasError()) {
    context.addSubparserWarning(std::move(list.error()), value);
    return SmallVector<T, 1>();
  }
  return std::move(list.result());
}

/// Parses the `x`, `y`, `dx` and `dy` lists of text elements.
SmallVector<Lengthd, 1> ParseLengthListAttribute(AttributeParseContext& context,
                                                 std::string_view value) {
  return ListOrEmpty(context, value, ParseTextLengthList(value));
}

/// Parses the `rotate` list of text elements, numbers in degrees.
SmallVector<double, 1> ParseRotateListAttribute(AttributeParseContext& context,
                                                std::string_view value) {
  return ListOrEmpty(context, value, ParseTextRotateList(value));
}

/// Parses the `points` of `<polygon>` and `<polyline>`. After an error, the points before it apply.
std::vector<Vector2d> ParsePoints(AttributeParseContext& context, std::string_view value) {
  auto points = PointsListParser::Parse(CssAttributeText(value).text());
  if (points.hasError()) {
    context.addSubparserWarning(std::move(points.error()), value);
  }
  return points.hasResult() ? std::move(points.result()) : std::vector<Vector2d>();
}

/**
 * Parses a `<symbol>` `refX`/`refY` attribute, which per SVG2 accepts a `<length>` or one of the
 * axis keywords. Keywords map to a percentage `Lengthd` resolved against the symbol's viewBox at
 * layout time: refX `left`/`center`/`right` → 0%/50%/100%, refY `top`/`center`/`bottom` →
 * 0%/50%/100%.
 *
 * See https://www.w3.org/TR/SVG2/struct.html#SymbolElementRefXAttribute.
 *
 * @param context The parser context, used to report warnings on invalid values.
 * @param value The raw attribute value.
 * @param isX True for `refX` (left/center/right keywords), false for `refY`
 *   (top/center/bottom keywords).
 * @return The parsed length, or \c std::nullopt if the value was invalid (a warning is reported).
 */
std::optional<Lengthd> ParseSymbolRefAttribute(AttributeParseContext& context,
                                               std::string_view value, bool isX) {
  // Keyword → percentage mapping. `center` is valid on both axes.
  if (IsKeyword(value, "center")) {
    return Lengthd(50.0, Lengthd::Unit::Percent);
  } else if (isX && IsKeyword(value, "left")) {
    return Lengthd(0.0, Lengthd::Unit::Percent);
  } else if (isX && IsKeyword(value, "right")) {
    return Lengthd(100.0, Lengthd::Unit::Percent);
  } else if (!isX && IsKeyword(value, "top")) {
    return Lengthd(0.0, Lengthd::Unit::Percent);
  } else if (!isX && IsKeyword(value, "bottom")) {
    return Lengthd(100.0, Lengthd::Unit::Percent);
  }

  return ParseLengthAttribute(context, value);
}

std::optional<float> ParseStopOffset(AttributeParseContext& context, std::string_view value) {
  using donner::parser::LengthParser;

  value = StringUtils::TrimCssWhitespace(SkipSurroundingComments(value));
  // Since we want to both parse a number or percent, use a LengthParser and then filter the allowed
  // suffixes.
  LengthParser::Options options;
  options.unitOptional = true;
  options.limitUnitToPercentage = true;

  auto maybeLengthResult = LengthParser::Parse(value, options);
  if (maybeLengthResult.hasError()) {
    context.addSubparserWarning(std::move(maybeLengthResult.error()), value);
    return std::nullopt;
  }

  if (maybeLengthResult.result().consumedChars != value.size()) {
    ParseDiagnostic err;
    err.reason = "Unexpected data at end of attribute";
    err.range.start = FileOffset::Offset(maybeLengthResult.result().consumedChars);
    context.addSubparserWarning(std::move(err), value);
    return std::nullopt;
  }

  // Convert to the [0, 1] range.
  const Lengthd length = maybeLengthResult.result().length;
  if (length.unit == Lengthd::Unit::Percent) {
    return Clamp(NarrowToFloat(length.value / 100.0), 0.0f, 1.0f);
  } else {
    return Clamp(NarrowToFloat(length.value), 0.0f, 1.0f);
  }
}

bool ParseMaskXYWidthHeight(AttributeParseContext& context, SVGMaskElement element,
                            const XMLQualifiedNameRef& name, std::string_view value) {
  auto& mask = element.entityHandle().get_or_emplace<components::MaskComponent>();
  if (name == XMLQualifiedNameRef("x")) {
    mask.x = ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("y")) {
    mask.y = ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("width")) {
    mask.width = ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("height")) {
    mask.height = ParseLengthAttribute(context, value);
  } else {
    return false;
  }
  return true;
}

bool ParseSizedXYWidthHeight(AttributeParseContext& context,
                             components::SizedElementProperties& properties,
                             const XMLQualifiedNameRef& name, std::string_view value) {
  if (name == XMLQualifiedNameRef("x")) {
    properties.x.set(ParseLengthAttribute(context, value).value_or(Lengthd()),
                     css::Specificity::Override());
  } else if (name == XMLQualifiedNameRef("y")) {
    properties.y.set(ParseLengthAttribute(context, value).value_or(Lengthd()),
                     css::Specificity::Override());
  } else if (name == XMLQualifiedNameRef("width")) {
    properties.width.set(ParseLengthAttribute(context, value), css::Specificity::Override());
  } else if (name == XMLQualifiedNameRef("height")) {
    properties.height.set(ParseLengthAttribute(context, value), css::Specificity::Override());
  } else {
    return false;
  }
  return true;
}

bool ParseUseWidthHeight(AttributeParseContext& context, SVGUseElement element,
                         const XMLQualifiedNameRef& name, std::string_view value) {
  auto& properties =
      element.entityHandle().get_or_emplace<components::SizedElementComponent>().properties;
  if (name == XMLQualifiedNameRef("width")) {
    properties.width.set(ParseLengthAttribute(context, value, /*minClamp=*/0.0),
                         css::Specificity::Override());
  } else if (name == XMLQualifiedNameRef("height")) {
    properties.height.set(ParseLengthAttribute(context, value, /*minClamp=*/0.0),
                          css::Specificity::Override());
  } else {
    return false;
  }
  return true;
}

bool ContainsVariableReference(std::string_view value) {
  return value.find('(') != std::string_view::npos &&
         css::InspectVariableReferences(css::parser::ValueParser::Parse(value)) !=
             css::VariableReferences::None;
}

/// Whether \p name is a size attribute whose \p value contains `var()`. Such a value is resolved
/// with the computed style, so it is a presentation attribute rather than a typed length.
bool IsVariableSizeAttribute(const XMLQualifiedNameRef& name, std::string_view value) {
  return name.namespacePrefix.empty() &&
         (name.name == "x" || name.name == "y" || name.name == "width" || name.name == "height") &&
         ContainsVariableReference(value);
}

/**
 * Parse the `in` attribute value into a \ref FilterInput.
 *
 * Standard keywords: SourceGraphic, SourceAlpha, FillPaint, StrokePaint, BackgroundImage and
 * BackgroundAlpha. Any other non-empty string is treated as a named result reference.
 *
 * BackgroundImage and BackgroundAlpha read the Filter Effects backdrop, what the nearest isolation
 * group painted beneath the element. The SVG 1.1 `enable-background` snapshot they once read was
 * removed in SVG 2 and is not implemented.
 *
 * @param value Attribute value.
 * @return The parsed FilterInput.
 */
components::FilterInput ParseFilterInput(std::string_view value) {
  return components::FilterInput::FromAttribute(value);
}

/// \ref ParseFilterInput, where an empty value means the attribute is absent. Filter Effects
/// treats a reference to a result that does not exist like an unspecified input.
std::optional<components::FilterInput> ParseOptionalFilterInput(std::string_view value) {
  if (value.empty()) {
    return std::nullopt;
  }
  return ParseFilterInput(value);
}

/**
 * Parses the `in`, `in2`, and `result` attributes common to all filter primitives.
 * Returns true if the attribute was handled.
 *
 * @param element The filter primitive element to set the values on.
 * @param name The attribute name.
 * @param value The attribute value.
 * @return True if the attribute was `in`, `in2`, or `result`.
 */
bool ParseFilterPrimitiveAttributes(SVGElement& element, const XMLQualifiedNameRef& name,
                                    std::string_view value) {
  auto& primitive = element.entityHandle().get<components::FilterPrimitiveComponent>();
  if (name == XMLQualifiedNameRef("in")) {
    primitive.in = ParseOptionalFilterInput(value);
    return true;
  }
  if (name == XMLQualifiedNameRef("in2")) {
    primitive.in2 = ParseOptionalFilterInput(value);
    return true;
  }
  if (name == XMLQualifiedNameRef("result")) {
    primitive.result = value.empty() ? std::nullopt : std::optional<RcString>(RcString(value));
    return true;
  }
  return false;
}

/**
 * Parses an attribute that is specific to one kind of filter element into its \p Component.
 *
 * @param element The filter element, which must have a \p Component.
 * @param name The attribute name.
 * @param value The attribute value.
 * @return True if the element has its own meaning for the attribute.
 */
template <typename Component>
bool ParseFilterElementAttribute(SVGElement& element, const XMLQualifiedNameRef& name,
                                 std::string_view value) {
  return name.namespacePrefix.empty() &&
         components::ParseFilterAttribute(element.entityHandle().get<Component>(), name.name,
                                          value);
}

/**
 * Parses `x`, `y`, `width` and `height` of a filter or filter primitive into \p region, a
 * component whose region fields are optional. A value that does not parse leaves the field unset,
 * as it is when the attribute is absent, so parsing an empty value restores the default.
 *
 * @return True if the attribute was one of the four.
 */
template <typename Region>
bool ParseFilterRegionAttribute(AttributeParseContext& context, Region& region,
                                const XMLQualifiedNameRef& name, std::string_view value) {
  std::optional<Lengthd>* field = nullptr;
  if (name == XMLQualifiedNameRef("x")) {
    field = &region.x;
  } else if (name == XMLQualifiedNameRef("y")) {
    field = &region.y;
  } else if (name == XMLQualifiedNameRef("width")) {
    field = &region.width;
  } else if (name == XMLQualifiedNameRef("height")) {
    field = &region.height;
  } else {
    return false;
  }
  *field = value.empty() ? std::nullopt : ParseLengthAttribute(context, value);
  return true;
}

/// \ref ParseFilterRegionAttribute for a filter primitive's subregion.
bool ParsePrimitiveSubregion(AttributeParseContext& context, SVGElement& element,
                             const XMLQualifiedNameRef& name, std::string_view value) {
  return ParseFilterRegionAttribute(
      context, element.entityHandle().get<components::FilterPrimitiveComponent>(), name, value);
}

/**
 * Parses `viewBox` and `preserveAspectRatio` values for elements that have them. Returns true if
 * the attribute was found, so that the caller may use that information to skip other attribute
 * parsing.
 *
 * @tparam T Element type, should should have setter methods for `setViewBox` and
 * `setPreserveAspectRatio`.
 * @param context The XML parser context.
 * @param element The element to set the values on.
 * @param name The name of the attribute.
 * @param value The value of the attribute.
 * @return True if the attribute was `viewBox` or `preserveAspectRatio`.
 */
template <typename T>
bool ParseViewBoxPreserveAspectRatio(AttributeParseContext& context, T element,
                                     const XMLQualifiedNameRef& name, std::string_view value) {
  if (name == XMLQualifiedNameRef("viewBox")) {
    auto maybeViewBox = ViewBoxParser::Parse(value);
    if (maybeViewBox.hasError()) {
      context.addSubparserWarning(std::move(maybeViewBox.error()), value);
      element.entityHandle().template get_or_emplace<components::ViewBoxComponent>().viewBox =
          std::nullopt;
    } else {
      element.entityHandle().template get_or_emplace<components::ViewBoxComponent>().viewBox =
          maybeViewBox.result();
    }
  } else if (name == XMLQualifiedNameRef("preserveAspectRatio")) {
    auto maybeAspectRatio = PreserveAspectRatioParser::Parse(value);
    if (maybeAspectRatio.hasError()) {
      context.addSubparserWarning(std::move(maybeAspectRatio.error()), value);
      element.entityHandle()
          .template get_or_emplace<components::PreserveAspectRatioComponent>()
          .preserveAspectRatio = PreserveAspectRatio();
    } else {
      element.entityHandle()
          .template get_or_emplace<components::PreserveAspectRatioComponent>()
          .preserveAspectRatio = maybeAspectRatio.result();
    }
  } else {
    return false;
  }

  return true;
}

std::optional<double> ParseAngleAttribute(AttributeParseContext& context, std::string_view value) {
  value = StringUtils::TrimCssWhitespace(SkipSurroundingComments(value));
  // Use the ValueParser to parse the string into ComponentValues
  auto componentValues = css::parser::ValueParser::Parse(value);

  if (componentValues.empty()) {
    ParseDiagnostic err;
    err.reason = "Invalid angle value '" + std::string(value) + "'";
    context.addSubparserWarning(std::move(err), value);
    return std::nullopt;
  }

  // Use the first ComponentValue to parse the angle
  const css::ComponentValue& componentValue = componentValues.front();

  // Use ParseAngle with AllowBareZero to accept bare numbers as degrees
  auto parseResult =
      svg::parser::ParseAngle(componentValue, AngleParseOptions::AllowNumbersInDegrees);

  if (parseResult.hasError()) {
    context.addSubparserWarning(std::move(parseResult.error()), value);
    return std::nullopt;
  }

  // Check if there are extra tokens after the angle
  if (componentValues.size() > 1) {
    ParseDiagnostic err;
    err.reason = "Unexpected data after angle value in '" + std::string(value) + "'";
    context.addSubparserWarning(std::move(err), value);
  }

  return parseResult.result();
}

void ParsePresentationAttribute(AttributeParseContext& context, SVGElement& element,
                                const XMLQualifiedNameRef& name, std::string_view value) {
  // TODO: Move this logic into SVGElement::setAttribute.

  // Storing the attribute already performs the presentation-attribute parse and reports both its
  // diagnostic and whether the value was recognized, so this asks for the outcome instead of
  // parsing the value once here and a second time inside the store.
  bool consumedAsPresentationAttribute = false;
  std::optional<ParseDiagnostic> error =
      ApplyLoadedCommonAttribute(element, name, value, &consumedAsPresentationAttribute);

  // TODO: Detect the SVG namespace here and only parse elements in that namespace.
  // For now, we only parse attributes that are not in a namespace.
  if (name.namespacePrefix.empty()) {
    if (error.has_value()) {
      context.addSubparserWarning(std::move(error.value()), value);
    } else if (!consumedAsPresentationAttribute && context.disableUserAttributes) {
      if (context.warningsEnabled()) {
        ParseDiagnostic err;
        err.reason = "Unknown attribute '" + name.toString() + "' (disableUserAttributes: true)";
        if (auto maybeLocation = context.getAttributeLocation(element, name)) {
          err.range.start = maybeLocation->start;
        }
        context.addWarning(std::move(err));
      }
      RemoveLoadedCommonAttribute(element, name);
    }
  }
}

/**
 * Store a conditional-processing attribute (`requiredFeatures`, `requiredExtensions`,
 * `systemLanguage`) in the element's \ref components::ConditionalProcessingComponent.
 *
 * These attributes are valid on any element, so they are handled in the common attribute path.
 *
 * @param element The element to store the attribute on.
 * @param name The attribute name.
 * @param value The attribute value.
 * @return True if the attribute was a conditional-processing attribute.
 */
bool ParseConditionalProcessingAttribute(SVGElement& element, const XMLQualifiedNameRef& name,
                                         std::string_view value) {
  if (!components::IsConditionalProcessingAttribute(name)) {
    return false;
  }

  auto& conditional =
      element.entityHandle().get_or_emplace<components::ConditionalProcessingComponent>();
  return components::SetConditionalProcessingAttribute(conditional, name, value);
}

void ParseUnconditionalCommonAttribute(AttributeParseContext& context, SVGElement& element,
                                       const XMLQualifiedNameRef& name, std::string_view value) {
  // TODO: Support namespaces on presentation attributes.
  // For now, only parse attributes that are not in a namespace as presentation attributes.
  if (IsAlwaysGenericAttribute(name)) {
    (void)ApplyLoadedCommonAttribute(element, name, value);
  } else if (name.namespacePrefix.empty() &&
             ParseConditionalProcessingAttribute(element, name, value)) {
    // Conditional-processing attributes are stored on a component; keep the raw attribute so it
    // round-trips through the DOM.
    (void)ApplyLoadedCommonAttribute(element, name, value);
  } else {
    ParsePresentationAttribute(context, element, name, value);
  }
}

std::optional<ParseDiagnostic> ParseCommonAttribute(AttributeParseContext& context,
                                                    SVGElement& element,
                                                    const XMLQualifiedNameRef& name,
                                                    std::string_view value) {
  if (context.typedAttributesOnly) {
    context.noteCommonAttributeFallThrough();
    return std::nullopt;
  }

  ParseUnconditionalCommonAttribute(context, element, name, value);
  return std::nullopt;
}

std::optional<ParseDiagnostic> ParseCommonAttribute(AttributeParseContext& context,
                                                    SVGGeometryElement& element,
                                                    const XMLQualifiedNameRef& name,
                                                    std::string_view value) {
  // `pathLength` is specific to geometry elements, so a runtime edit re-derives it like the
  // attributes that each element type parses itself.
  if (name == XMLQualifiedNameRef("pathLength")) {
    // A value that is not a non-negative number leaves the path length unset, as if the attribute
    // were absent.
    std::optional<double> maybeNumber = ParseNumberNoSuffix(SkipSurroundingComments(value));
    if (!maybeNumber || *maybeNumber < 0.0) {
      ParseDiagnostic err;
      err.reason = "Invalid pathLength value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      maybeNumber.reset();
    }
    if (maybeNumber) {
      element.entityHandle().emplace_or_replace<components::PathLengthComponent>(*maybeNumber);
    } else {
      element.entityHandle().remove<components::PathLengthComponent>();
    }

    return std::nullopt;
  }

  return ParseCommonAttribute(context, static_cast<SVGElement&>(element), name, value);
}

/// SVG 2 sections 14.1.1 / 16.1.3: `href` takes precedence over `xlink:href` regardless of
/// attribute order.
bool IsSupersededXlinkHref(const SVGElement& element, const XMLQualifiedNameRef& name) {
  return name == XMLQualifiedNameRef("xlink", "href") &&
         element.getAttribute(XMLQualifiedNameRef("href")).has_value();
}

void ApplyGradientHref(SVGGradientElement& element, const XMLQualifiedNameRef& name,
                       std::string_view value) {
  if (!IsSupersededXlinkHref(element, name)) {
    element.entityHandle().get_or_emplace<components::GradientComponent>().href =
        value.empty() ? std::nullopt : std::optional<Reference>(RcString(value));
  }
}

std::optional<ParseDiagnostic> ParseGradientCommonAttribute(AttributeParseContext& context,
                                                            SVGGradientElement& element,
                                                            const XMLQualifiedNameRef& name,
                                                            std::string_view value) {
  if (name == XMLQualifiedNameRef("gradientUnits")) {
    if (IsKeyword(value, "userSpaceOnUse")) {
      element.entityHandle().get_or_emplace<components::GradientComponent>().gradientUnits =
          GradientUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      element.entityHandle().get_or_emplace<components::GradientComponent>().gradientUnits =
          GradientUnits::ObjectBoundingBox;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid gradientUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::GradientComponent>().gradientUnits =
          GradientUnits::Default;
    }
  } else if (name == XMLQualifiedNameRef("spreadMethod")) {
    if (IsKeyword(value, "pad")) {
      element.entityHandle().get_or_emplace<components::GradientComponent>().spreadMethod =
          GradientSpreadMethod::Pad;
    } else if (IsKeyword(value, "reflect")) {
      element.entityHandle().get_or_emplace<components::GradientComponent>().spreadMethod =
          GradientSpreadMethod::Reflect;
    } else if (IsKeyword(value, "repeat")) {
      element.entityHandle().get_or_emplace<components::GradientComponent>().spreadMethod =
          GradientSpreadMethod::Repeat;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid spreadMethod value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::GradientComponent>().spreadMethod =
          GradientSpreadMethod::Default;
    }
  } else if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    ApplyGradientHref(element, name, value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <typename T>
std::optional<ParseDiagnostic> ParseAttribute(AttributeParseContext& context, T element,
                                              const XMLQualifiedNameRef& name,
                                              std::string_view value) {
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGClipPathElement>(AttributeParseContext& context,
                                                                  SVGClipPathElement element,
                                                                  const XMLQualifiedNameRef& name,
                                                                  std::string_view value) {
  if (name == XMLQualifiedNameRef("clipPathUnits")) {
    if (IsKeyword(value, "userSpaceOnUse")) {
      element.entityHandle().get_or_emplace<components::ClipPathComponent>().clipPathUnits =
          ClipPathUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      element.entityHandle().get_or_emplace<components::ClipPathComponent>().clipPathUnits =
          ClipPathUnits::ObjectBoundingBox;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid clipPathUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::ClipPathComponent>().clipPathUnits =
          ClipPathUnits::Default;
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGMaskElement>(AttributeParseContext& context,
                                                              SVGMaskElement element,
                                                              const XMLQualifiedNameRef& name,
                                                              std::string_view value) {
  if (ParseMaskXYWidthHeight(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("maskUnits")) {
    if (IsKeyword(value, "userSpaceOnUse")) {
      element.entityHandle().get_or_emplace<components::MaskComponent>().maskUnits =
          MaskUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      element.entityHandle().get_or_emplace<components::MaskComponent>().maskUnits =
          MaskUnits::ObjectBoundingBox;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid maskUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::MaskComponent>().maskUnits =
          MaskUnits::Default;
    }
  } else if (name == XMLQualifiedNameRef("maskContentUnits")) {
    if (IsKeyword(value, "userSpaceOnUse")) {
      element.entityHandle().get_or_emplace<components::MaskComponent>().maskContentUnits =
          MaskContentUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      element.entityHandle().get_or_emplace<components::MaskComponent>().maskContentUnits =
          MaskContentUnits::ObjectBoundingBox;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid maskContentUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::MaskComponent>().maskContentUnits =
          MaskContentUnits::Default;
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFilterElement>(AttributeParseContext& context,
                                                                SVGFilterElement element,
                                                                const XMLQualifiedNameRef& name,
                                                                std::string_view value) {
  if (ParseFilterRegionAttribute(context, element.entityHandle().get<components::FilterComponent>(),
                                 name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("filterUnits")) {
    auto& filter = element.entityHandle().get<components::FilterComponent>();
    filter.filterUnits.reset();
    if (IsKeyword(value, "userSpaceOnUse")) {
      filter.filterUnits = FilterUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      filter.filterUnits = FilterUnits::ObjectBoundingBox;
    } else if (!value.empty()) {
      ParseDiagnostic err;
      err.reason = "Invalid filterUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
    }
  } else if (name == XMLQualifiedNameRef("primitiveUnits")) {
    auto& filter = element.entityHandle().get<components::FilterComponent>();
    filter.primitiveUnits.reset();
    if (IsKeyword(value, "userSpaceOnUse")) {
      filter.primitiveUnits = PrimitiveUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      filter.primitiveUnits = PrimitiveUnits::ObjectBoundingBox;
    } else if (!value.empty()) {
      ParseDiagnostic err;
      err.reason = "Invalid primitiveUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
    }
  } else if (name == XMLQualifiedNameRef("color-interpolation-filters")) {
    auto& filter = element.entityHandle().get<components::FilterComponent>();
    filter.colorInterpolationFilters.reset();
    if (IsKeyword(value, "sRGB")) {
      filter.colorInterpolationFilters = ColorInterpolationFilters::SRGB;
    } else if (IsKeyword(value, "linearRGB")) {
      filter.colorInterpolationFilters = ColorInterpolationFilters::LinearRGB;
    }
  } else if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    if (!IsOverriddenXLinkHref(element, name)) {
      auto& filter = element.entityHandle().get<components::FilterComponent>();
      filter.href =
          value.empty() ? std::nullopt : std::optional<Reference>(Reference(RcString(value)));
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEGaussianBlurElement>(
    AttributeParseContext& context, SVGFEGaussianBlurElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    // Handled by filter primitive standard attributes.
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("stdDeviation")) {
    const components::FEGaussianBlurComponent defaults;
    auto& feBlur = element.entityHandle().get_or_emplace<components::FEGaussianBlurComponent>();
    feBlur.stdDeviationX = defaults.stdDeviationX;
    feBlur.stdDeviationY = defaults.stdDeviationY;
    if (const std::optional<Vector2d> stdDeviation = components::ParseFilterNumberPair(value)) {
      feBlur.stdDeviationX = stdDeviation->x;
      feBlur.stdDeviationY = stdDeviation->y;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid stdDeviation value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
    }
  } else if (ParseFilterElementAttribute<components::FEGaussianBlurComponent>(element, name,
                                                                              value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEBlendElement>(AttributeParseContext& context,
                                                                 SVGFEBlendElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("mode")) {
    element.entityHandle().get<components::FEBlendComponent>().mode =
        components::FEBlendComponent::ModeFromAttribute(value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEComponentTransferElement>(
    AttributeParseContext& context, SVGFEComponentTransferElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEFuncRElement>(AttributeParseContext& context,
                                                                 SVGFEFuncRElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParseFilterElementAttribute<components::FEFuncComponent>(element, name, value)) {
    return std::nullopt;
  }
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEFuncGElement>(AttributeParseContext& context,
                                                                 SVGFEFuncGElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParseFilterElementAttribute<components::FEFuncComponent>(element, name, value)) {
    return std::nullopt;
  }
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEFuncBElement>(AttributeParseContext& context,
                                                                 SVGFEFuncBElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParseFilterElementAttribute<components::FEFuncComponent>(element, name, value)) {
    return std::nullopt;
  }
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEFuncAElement>(AttributeParseContext& context,
                                                                 SVGFEFuncAElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParseFilterElementAttribute<components::FEFuncComponent>(element, name, value)) {
    return std::nullopt;
  }
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEColorMatrixElement>(
    AttributeParseContext& context, SVGFEColorMatrixElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FEColorMatrixComponent>(element, name,
                                                                             value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFECompositeElement>(
    AttributeParseContext& context, SVGFECompositeElement element, const XMLQualifiedNameRef& name,
    std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("operator")) {
    element.entityHandle().get<components::FECompositeComponent>().op =
        components::FECompositeComponent::OperatorFromAttribute(value);
  } else if (name == XMLQualifiedNameRef("k1")) {
    element.entityHandle().get<components::FECompositeComponent>().k1 =
        components::ParseFilterNumber(value).value_or(components::FECompositeComponent().k1);
  } else if (name == XMLQualifiedNameRef("k2")) {
    element.entityHandle().get<components::FECompositeComponent>().k2 =
        components::ParseFilterNumber(value).value_or(components::FECompositeComponent().k2);
  } else if (name == XMLQualifiedNameRef("k3")) {
    element.entityHandle().get<components::FECompositeComponent>().k3 =
        components::ParseFilterNumber(value).value_or(components::FECompositeComponent().k3);
  } else if (name == XMLQualifiedNameRef("k4")) {
    element.entityHandle().get<components::FECompositeComponent>().k4 =
        components::ParseFilterNumber(value).value_or(components::FECompositeComponent().k4);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEDropShadowElement>(
    AttributeParseContext& context, SVGFEDropShadowElement element, const XMLQualifiedNameRef& name,
    std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FEDropShadowComponent>(element, name, value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEFloodElement>(AttributeParseContext& context,
                                                                 SVGFEFloodElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else {
    // flood-color and flood-opacity are presentation attributes handled by the CSS property system.
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEMorphologyElement>(
    AttributeParseContext& context, SVGFEMorphologyElement element, const XMLQualifiedNameRef& name,
    std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FEMorphologyComponent>(element, name, value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEDisplacementMapElement>(
    AttributeParseContext& context, SVGFEDisplacementMapElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FEDisplacementMapComponent>(element, name,
                                                                                 value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEImageElement>(AttributeParseContext& context,
                                                                 SVGFEImageElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    if (!IsOverriddenXLinkHref(element, name)) {
      auto& comp = element.entityHandle().get<components::FEImageComponent>();
      comp.href = RcString(value);
      // Also set on ImageComponent so ResourceManagerContext loads the image.
      if (value.empty()) {
        element.entityHandle().remove<components::ImageComponent>();
      } else {
        element.entityHandle().get_or_emplace<components::ImageComponent>().href = RcString(value);
      }
    }
  } else if (ParseFilterElementAttribute<components::FEImageComponent>(element, name, value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEDiffuseLightingElement>(
    AttributeParseContext& context, SVGFEDiffuseLightingElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FEDiffuseLightingComponent>(element, name,
                                                                                 value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFESpecularLightingElement>(
    AttributeParseContext& context, SVGFESpecularLightingElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FESpecularLightingComponent>(element, name,
                                                                                  value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEDistantLightElement>(
    AttributeParseContext& context, SVGFEDistantLightElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParseFilterElementAttribute<components::LightSourceComponent>(element, name, value)) {
    return std::nullopt;
  }
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEPointLightElement>(
    AttributeParseContext& context, SVGFEPointLightElement element, const XMLQualifiedNameRef& name,
    std::string_view value) {
  if (ParseFilterElementAttribute<components::LightSourceComponent>(element, name, value)) {
    return std::nullopt;
  }
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFESpotLightElement>(
    AttributeParseContext& context, SVGFESpotLightElement element, const XMLQualifiedNameRef& name,
    std::string_view value) {
  if (ParseFilterElementAttribute<components::LightSourceComponent>(element, name, value)) {
    return std::nullopt;
  }
  return ParseCommonAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEConvolveMatrixElement>(
    AttributeParseContext& context, SVGFEConvolveMatrixElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FEConvolveMatrixComponent>(element, name,
                                                                                value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFETurbulenceElement>(
    AttributeParseContext& context, SVGFETurbulenceElement element, const XMLQualifiedNameRef& name,
    std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterElementAttribute<components::FETurbulenceComponent>(element, name, value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFETileElement>(AttributeParseContext& context,
                                                                SVGFETileElement element,
                                                                const XMLQualifiedNameRef& name,
                                                                std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEOffsetElement>(AttributeParseContext& context,
                                                                  SVGFEOffsetElement element,
                                                                  const XMLQualifiedNameRef& name,
                                                                  std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("dx")) {
    const std::optional<double> dx = components::ParseFilterNumber(value);
    element.entityHandle().get_or_emplace<components::FEOffsetComponent>().dx =
        dx.value_or(components::FEOffsetComponent().dx);
  } else if (name == XMLQualifiedNameRef("dy")) {
    const std::optional<double> dy = components::ParseFilterNumber(value);
    element.entityHandle().get_or_emplace<components::FEOffsetComponent>().dy =
        dy.value_or(components::FEOffsetComponent().dy);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEMergeElement>(AttributeParseContext& context,
                                                                 SVGFEMergeElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (ParsePrimitiveSubregion(context, element, name, value)) {
    return std::nullopt;
  } else if (ParseFilterPrimitiveAttributes(element, name, value)) {
    return std::nullopt;
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGFEMergeNodeElement>(
    AttributeParseContext& context, SVGFEMergeNodeElement element, const XMLQualifiedNameRef& name,
    std::string_view value) {
  if (name == XMLQualifiedNameRef("in")) {
    element.entityHandle().get<components::FEMergeNodeComponent>().in =
        ParseOptionalFilterInput(value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGImageElement>(AttributeParseContext& context,
                                                               SVGImageElement element,
                                                               const XMLQualifiedNameRef& name,
                                                               std::string_view value) {
  if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    if (!IsOverriddenXLinkHref(element, name)) {
      element.entityHandle().get_or_emplace<components::ImageComponent>().href = RcString(value);
    }
  } else if (name == XMLQualifiedNameRef("preserveAspectRatio")) {
    auto maybeAspectRatio = PreserveAspectRatioParser::Parse(value);
    if (maybeAspectRatio.hasError()) {
      context.addSubparserWarning(std::move(maybeAspectRatio.error()), value);
      element.entityHandle()
          .get_or_emplace<components::PreserveAspectRatioComponent>()
          .preserveAspectRatio = PreserveAspectRatio();
    } else {
      element.entityHandle()
          .get_or_emplace<components::PreserveAspectRatioComponent>()
          .preserveAspectRatio = maybeAspectRatio.result();
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGLineElement>(AttributeParseContext& context,
                                                              SVGLineElement element,
                                                              const XMLQualifiedNameRef& name,
                                                              std::string_view value) {
  if (name == XMLQualifiedNameRef("x1")) {
    element.entityHandle().get_or_emplace<components::LineComponent>().x1 =
        ParseLengthAttribute(context, value).value_or(Lengthd());
  } else if (name == XMLQualifiedNameRef("y1")) {
    element.entityHandle().get_or_emplace<components::LineComponent>().y1 =
        ParseLengthAttribute(context, value).value_or(Lengthd());
  } else if (name == XMLQualifiedNameRef("x2")) {
    element.entityHandle().get_or_emplace<components::LineComponent>().x2 =
        ParseLengthAttribute(context, value).value_or(Lengthd());
  } else if (name == XMLQualifiedNameRef("y2")) {
    element.entityHandle().get_or_emplace<components::LineComponent>().y2 =
        ParseLengthAttribute(context, value).value_or(Lengthd());
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGLinearGradientElement>(
    AttributeParseContext& context, SVGLinearGradientElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (name == XMLQualifiedNameRef("x1")) {
    element.entityHandle().get_or_emplace<components::LinearGradientComponent>().x1 =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("y1")) {
    element.entityHandle().get_or_emplace<components::LinearGradientComponent>().y1 =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("x2")) {
    element.entityHandle().get_or_emplace<components::LinearGradientComponent>().x2 =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("y2")) {
    element.entityHandle().get_or_emplace<components::LinearGradientComponent>().y2 =
        ParseLengthAttribute(context, value);
  } else {
    return ParseGradientCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGPatternElement>(AttributeParseContext& context,
                                                                 SVGPatternElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  auto& patternSize =
      element.entityHandle().get_or_emplace<components::PatternComponent>().sizeProperties;
  if (ParseSizedXYWidthHeight(context, patternSize, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (ParseViewBoxPreserveAspectRatio(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("patternUnits")) {
    if (IsKeyword(value, "userSpaceOnUse")) {
      element.entityHandle().get_or_emplace<components::PatternComponent>().patternUnits =
          PatternUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      element.entityHandle().get_or_emplace<components::PatternComponent>().patternUnits =
          PatternUnits::ObjectBoundingBox;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid patternUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::PatternComponent>().patternUnits =
          PatternUnits::Default;
    }
  } else if (name == XMLQualifiedNameRef("patternContentUnits")) {
    if (IsKeyword(value, "userSpaceOnUse")) {
      element.entityHandle().get_or_emplace<components::PatternComponent>().patternContentUnits =
          PatternContentUnits::UserSpaceOnUse;
    } else if (IsKeyword(value, "objectBoundingBox")) {
      element.entityHandle().get_or_emplace<components::PatternComponent>().patternContentUnits =
          PatternContentUnits::ObjectBoundingBox;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid patternContentUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::PatternComponent>().patternContentUnits =
          PatternContentUnits::Default;
    }
  } else if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    if (IsSupersededXlinkHref(element, name)) {
      return std::nullopt;
    }
    if (value.empty()) {
      element.entityHandle().get_or_emplace<components::PatternComponent>().href = std::nullopt;
    } else {
      element.entityHandle().get_or_emplace<components::PatternComponent>().href = RcString(value);
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGPolygonElement>(AttributeParseContext& context,
                                                                 SVGPolygonElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  if (name == XMLQualifiedNameRef("points")) {
    element.entityHandle()
        .emplace_or_replace<components::PolyComponent>(components::PolyComponent::Type::Polygon)
        .points = ParsePoints(context, value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGPolylineElement>(AttributeParseContext& context,
                                                                  SVGPolylineElement element,
                                                                  const XMLQualifiedNameRef& name,
                                                                  std::string_view value) {
  if (name == XMLQualifiedNameRef("points")) {
    element.entityHandle()
        .emplace_or_replace<components::PolyComponent>(components::PolyComponent::Type::Polyline)
        .points = ParsePoints(context, value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGRadialGradientElement>(
    AttributeParseContext& context, SVGRadialGradientElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  if (name == XMLQualifiedNameRef("cx")) {
    element.entityHandle().get_or_emplace<components::RadialGradientComponent>().cx =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("cy")) {
    element.entityHandle().get_or_emplace<components::RadialGradientComponent>().cy =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("r")) {
    element.entityHandle().get_or_emplace<components::RadialGradientComponent>().r =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("fx")) {
    element.entityHandle().get_or_emplace<components::RadialGradientComponent>().fx =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("fy")) {
    element.entityHandle().get_or_emplace<components::RadialGradientComponent>().fy =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("fr")) {
    element.entityHandle().get_or_emplace<components::RadialGradientComponent>().fr =
        ParseLengthAttribute(context, value);
  } else {
    return ParseGradientCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGSVGElement>(AttributeParseContext& context,
                                                             SVGSVGElement element,
                                                             const XMLQualifiedNameRef& name,
                                                             std::string_view value) {
  if (ParseViewBoxPreserveAspectRatio(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (name.namespacePrefix == "xmlns" || name == XMLQualifiedNameRef("xmlns")) {
    // This was already parsed by @ref ParseXmlNsAttribute.
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGStopElement>(AttributeParseContext& context,
                                                              SVGStopElement element,
                                                              const XMLQualifiedNameRef& name,
                                                              std::string_view value) {
  if (name == XMLQualifiedNameRef("offset")) {
    element.entityHandle().get_or_emplace<components::StopComponent>().properties.offset =
        ParseStopOffset(context, value).value_or(0.0f);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

namespace {
std::optional<ParseDiagnostic> ParseAnimationElementAttribute(AttributeParseContext& context,
                                                              SVGElement element,
                                                              const XMLQualifiedNameRef& name,
                                                              std::string_view value) {
  // Animation state is rebuilt from the stored attributes whenever they change, see
  // RefreshAnimationAttributes, so a runtime edit has no typed state to re-derive here.
  if (context.typedAttributesOnly) {
    context.noteCommonAttributeFallThrough();
    return std::nullopt;
  }
  auto parsed = ParseAnimationAttribute(element.entityHandle(), name, value);
  if (parsed.hasError()) {
    context.addSubparserWarning(std::move(parsed.error()), value);
    return std::nullopt;
  }
  return parsed.result() ? std::nullopt : ParseCommonAttribute(context, element, name, value);
}
}  // namespace

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGAnimateElement>(AttributeParseContext& context,
                                                                 SVGAnimateElement element,
                                                                 const XMLQualifiedNameRef& name,
                                                                 std::string_view value) {
  return ParseAnimationElementAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGAnimateTransformElement>(
    AttributeParseContext& context, SVGAnimateTransformElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  return ParseAnimationElementAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGAnimateMotionElement>(
    AttributeParseContext& context, SVGAnimateMotionElement element,
    const XMLQualifiedNameRef& name, std::string_view value) {
  return ParseAnimationElementAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGMPathElement>(AttributeParseContext& context,
                                                               SVGMPathElement element,
                                                               const XMLQualifiedNameRef& name,
                                                               std::string_view value) {
  return ParseAnimationElementAttribute(context, element, name, value);
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGSetElement>(AttributeParseContext& context,
                                                             SVGSetElement element,
                                                             const XMLQualifiedNameRef& name,
                                                             std::string_view value) {
  return ParseAnimationElementAttribute(context, element, name, value);
}

namespace {

ParseDiagnostic StylePayloadBudgetDiagnostic(AttributeParseContext& context,
                                             SVGStyleElement element,
                                             const XMLQualifiedNameRef& name) {
  return ParseDiagnostic::Error(
      "Stylesheet exceeds the document parsed-payload budget",
      context.getAttributeLocation(element, name)
          .value_or(SourceRange{FileOffset::Offset(0), FileOffset::Offset(0)}));
}

bool PreflightEnabledStylesheet(components::ParsedPayloadResourceBudget* budget, Entity entity,
                                std::size_t rawBytes, std::optional<std::size_t>& outSourceBytes) {
  outSourceBytes =
      components::ParsedPayloadResourceBudget::estimateProjectedContentBytes(rawBytes, 1);
  if (budget == nullptr) {
    return outSourceBytes.has_value();
  }
  const std::optional<std::size_t> preflightBytes =
      outSourceBytes.has_value()
          ? components::ParsedPayloadResourceBudget::estimateStylesheetPreflightBytes(
                rawBytes, *outSourceBytes)
          : std::nullopt;
  if (!preflightBytes.has_value() ||
      !budget->canReserve(entity, *preflightBytes,
                          components::ParsedPayloadResourceBudget::Category::Stylesheet)) {
    budget->recordRejection();
    return false;
  }
  return true;
}

bool ReserveEnabledStylesheet(components::ParsedPayloadResourceBudget* budget, Entity entity,
                              std::size_t sourceBytes,
                              const components::StylesheetComponent& projected) {
  if (budget == nullptr) {
    return true;
  }
  const auto& stats = projected.stylesheet.securityStats();
  const std::optional<std::size_t> retainedBytes =
      components::ParsedPayloadResourceBudget::estimateStylesheetBytes(
          sourceBytes, stats.componentValues, stats.declarations, stats.rules,
          projected.selectorCacheBytes());
  if (!retainedBytes.has_value()) {
    budget->recordRejection();
    return false;
  }
  return budget->reserve(entity, *retainedBytes,
                         components::ParsedPayloadResourceBudget::Category::Stylesheet);
}

std::optional<ParseDiagnostic> EnableCssStylesheetWithBudget(
    AttributeParseContext& context, SVGStyleElement element, const XMLQualifiedNameRef& name,
    components::StylesheetComponent& stylesheet) {
  const RcString retainedText = stylesheet.text;
  const components::StylesheetSourceMap sourceMap = std::move(stylesheet.sourceMap);
  const bool wasDisabled = stylesheet.disabled;
  stylesheet = stylesheet.withoutContents();
  stylesheet.disabled = wasDisabled;
  if (retainedText.empty()) {
    return std::nullopt;
  }

  const EntityHandle handle = element.entityHandle();
  auto* budget = handle.registry()->ctx().find<components::ParsedPayloadResourceBudget>();
  std::optional<std::size_t> projectedSourceBytes;
  if (!PreflightEnabledStylesheet(budget, handle.entity(), retainedText.size(),
                                  projectedSourceBytes)) {
    stylesheet.text = retainedText;
    stylesheet.sourceMap = sourceMap;
    return StylePayloadBudgetDiagnostic(context, element, name);
  }

  components::StylesheetComponent projected = stylesheet.withoutContents();
  projected.disabled = wasDisabled;
  ParseWarningSink warnings;
  projected.parseStylesheet(std::string_view(retainedText), sourceMap, warnings);
  if (!ReserveEnabledStylesheet(budget, handle.entity(), *projectedSourceBytes, projected)) {
    stylesheet.text = retainedText;
    stylesheet.sourceMap = sourceMap;
    return StylePayloadBudgetDiagnostic(context, element, name);
  }
  stylesheet = std::move(projected);
  return std::nullopt;
}

}  // namespace

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGStyleElement>(AttributeParseContext& context,
                                                               SVGStyleElement element,
                                                               const XMLQualifiedNameRef& name,
                                                               std::string_view value) {
  if (name == XMLQualifiedNameRef("type")) {
    if (value.empty() ||
        StringUtils::Equals<StringComparison::IgnoreCase>(value, std::string_view("text/css"))) {
      // The value is valid.
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid <style> element type '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
    }

    auto& stylesheet = components::GetOrCreateStylesheet(element.entityHandle());
    const bool wasCss = stylesheet.isCssType();
    stylesheet.type = RcString(value);
    if (context.typedAttributesOnly && !wasCss && stylesheet.isCssType()) {
      return EnableCssStylesheetWithBudget(context, element, name, stylesheet);
    }
  } else if (name == XMLQualifiedNameRef("media")) {
    if (context.warningsEnabled() &&
        css::parser::EvaluateMediaQueryList(value, css::MediaEnvironment{}).hasUnknownPart) {
      ParseDiagnostic err;
      err.reason = "CSS media query has an invalid or unsupported part, which never matches";
      if (auto maybeLocation = context.getAttributeLocation(element, name)) {
        err.range = *maybeLocation;
      }
      context.addWarning(std::move(err));
    }
    // Storing the attribute also applies it.
    if (!context.typedAttributesOnly) {
      return ApplyLoadedCommonAttribute(element, name, value);
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGUseElement>(AttributeParseContext& context,
                                                             SVGUseElement element,
                                                             const XMLQualifiedNameRef& name,
                                                             std::string_view value) {
  if (IsVariableSizeAttribute(name, value)) {
    return ParseCommonAttribute(context, element, name, value);
  } else if (ParseUseWidthHeight(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    // The shared attribute write resolves `href` over `xlink:href` regardless of attribute order,
    // as DOM mutations and incremental reparses do. That write is the generic attribute a runtime
    // edit already stored, so re-deriving typed state skips it.
    if (context.typedAttributesOnly) {
      context.noteCommonAttributeFallThrough();
      return std::nullopt;
    }
    return ApplyLoadedCommonAttribute(element, name, value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

/// SVG2 allows `<marker>`/`<symbol>` `refX`/`refY` to be a keyword that resolves
/// to a percentage of the reference viewport: `refX` accepts `left`/`center`/
/// `right` (→ 0%/50%/100% of the width) and `refY` accepts `top`/`center`/
/// `bottom` (→ 0%/50%/100% of the height). Percentages already resolve against
/// the viewport extent at render time, so the keyword just maps to a percentage
/// `Lengthd`. Returns `std::nullopt` when @p value is not one of these keywords
/// (the caller then falls back to the normal length/number grammar).
std::optional<Lengthd> ParseRefKeyword(std::string_view value, bool isX) {
  if (IsKeyword(value, "center")) {
    return Lengthd(50.0, Lengthd::Unit::Percent);
  }
  if (isX) {
    if (IsKeyword(value, "left")) {
      return Lengthd(0.0, Lengthd::Unit::Percent);
    }
    if (IsKeyword(value, "right")) {
      return Lengthd(100.0, Lengthd::Unit::Percent);
    }
  } else {
    if (IsKeyword(value, "top")) {
      return Lengthd(0.0, Lengthd::Unit::Percent);
    }
    if (IsKeyword(value, "bottom")) {
      return Lengthd(100.0, Lengthd::Unit::Percent);
    }
  }
  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGMarkerElement>(AttributeParseContext& context,
                                                                SVGMarkerElement element,
                                                                const XMLQualifiedNameRef& name,
                                                                std::string_view value) {
  if (ParseViewBoxPreserveAspectRatio(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("markerWidth")) {
    element.entityHandle().get_or_emplace<components::MarkerComponent>().markerWidth =
        ParseLengthAttribute(context, value).value_or(components::MarkerComponent().markerWidth);
    // Warning already added by ParseLengthAttribute on error.
  } else if (name == XMLQualifiedNameRef("markerHeight")) {
    element.entityHandle().get_or_emplace<components::MarkerComponent>().markerHeight =
        ParseLengthAttribute(context, value).value_or(components::MarkerComponent().markerHeight);
  } else if (name == XMLQualifiedNameRef("refX")) {
    if (auto keyword = ParseRefKeyword(value, /*isX=*/true)) {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().refX = *keyword;
    } else {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().refX =
          ParseLengthAttribute(context, value).value_or(Lengthd());
    }
  } else if (name == XMLQualifiedNameRef("refY")) {
    if (auto keyword = ParseRefKeyword(value, /*isX=*/false)) {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().refY = *keyword;
    } else {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().refY =
          ParseLengthAttribute(context, value).value_or(Lengthd());
    }
  } else if (name == XMLQualifiedNameRef("orient")) {
    if (IsKeyword(value, "auto")) {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().orient =
          MarkerOrient::Auto();
    } else if (IsKeyword(value, "auto-start-reverse")) {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().orient =
          MarkerOrient::AutoStartReverse();
    } else {
      auto maybeAngleRadians = ParseAngleAttribute(context, value);
      // An invalid angle, already reported by ParseAngleAttribute, takes the initial orientation.
      element.entityHandle().get_or_emplace<components::MarkerComponent>().orient =
          maybeAngleRadians ? MarkerOrient::AngleRadians(maybeAngleRadians.value())
                            : MarkerOrient();
    }
  } else if (name == XMLQualifiedNameRef("markerUnits")) {
    if (IsKeyword(value, "strokeWidth")) {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().markerUnits =
          MarkerUnits::StrokeWidth;
    } else if (IsKeyword(value, "userSpaceOnUse")) {
      element.entityHandle().get_or_emplace<components::MarkerComponent>().markerUnits =
          MarkerUnits::UserSpaceOnUse;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid markerUnits value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::MarkerComponent>().markerUnits =
          MarkerUnits::Default;
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGSymbolElement>(AttributeParseContext& context,
                                                                SVGSymbolElement element,
                                                                const XMLQualifiedNameRef& name,
                                                                std::string_view value) {
  if (IsVariableSizeAttribute(name, value)) {
    return ParseCommonAttribute(context, element, name, value);
  } else if (ParseSizedXYWidthHeight(context,
                                     element.entityHandle()
                                         .get_or_emplace<components::SizedElementComponent>()
                                         .properties,
                                     name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (ParseViewBoxPreserveAspectRatio(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  } else if (name == XMLQualifiedNameRef("refX")) {
    element.entityHandle().get_or_emplace<components::SymbolComponent>().refX =
        ParseSymbolRefAttribute(context, value, /*isX=*/true).value_or(Lengthd());
    // Warning already added by ParseSymbolRefAttribute on error.
  } else if (name == XMLQualifiedNameRef("refY")) {
    element.entityHandle().get_or_emplace<components::SymbolComponent>().refY =
        ParseSymbolRefAttribute(context, value, /*isX=*/false).value_or(Lengthd());
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGViewElement>(AttributeParseContext& context,
                                                              SVGViewElement element,
                                                              const XMLQualifiedNameRef& name,
                                                              std::string_view value) {
  if (ParseViewBoxPreserveAspectRatio(context, element, name, value)) {
    // Warning already added if there was an error.
    return std::nullopt;
  }

  return ParseCommonAttribute(context, element, name, value);
}

/**
 * Parses attributes for \ref xml_text elements.
 *
 * @tparam SVGTextElement The type of the element to parse.
 * @param context The parser context.
 * @param element The element to parse.
 * @param name The name of the attribute to parse.
 * @param value The value of the attribute to parse.
 */
template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGTextElement>(AttributeParseContext& context,
                                                              SVGTextElement element,
                                                              const XMLQualifiedNameRef& name,
                                                              std::string_view value) {
  if (name == XMLQualifiedNameRef("textLength")) {
    element.entityHandle().get_or_emplace<components::TextComponent>().textLength =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("lengthAdjust")) {
    if (IsKeyword(value, "spacing")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Spacing;
    } else if (IsKeyword(value, "spacingAndGlyphs")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::SpacingAndGlyphs;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid lengthAdjust value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Default;
    }
  } else if (name == XMLQualifiedNameRef("x")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().x =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("y")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().y =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dx")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dx =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dy")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dy =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("rotate")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().rotateDegrees =
        ParseRotateListAttribute(context, value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

/**
 * Parses attributes for \ref xml_a elements.
 *
 * `<a>` is a transparent grouping/text-content element. It carries the hyperlink target
 * (`href` / `xlink:href`) and, as a text-content group, the per-glyph positioning attributes
 * (`x`, `y`, `dx`, `dy`, `rotate`) plus `textLength` / `lengthAdjust`, mirroring \ref xml_tspan.
 *
 * @param context The parser context.
 * @param element The element to parse.
 * @param name The name of the attribute to parse.
 * @param value The value of the attribute to parse.
 */
template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGAElement>(AttributeParseContext& context,
                                                           SVGAElement element,
                                                           const XMLQualifiedNameRef& name,
                                                           std::string_view value) {
  if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    if (!IsOverriddenXLinkHref(element, name)) {
      element.entityHandle().get_or_emplace<components::HyperlinkComponent>().href =
          RcString(value);
    }
  } else if (name == XMLQualifiedNameRef("x")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().x =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("y")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().y =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dx")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dx =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dy")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dy =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("rotate")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().rotateDegrees =
        ParseRotateListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("textLength")) {
    element.entityHandle().get_or_emplace<components::TextComponent>().textLength =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("lengthAdjust")) {
    if (IsKeyword(value, "spacing")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Spacing;
    } else if (IsKeyword(value, "spacingAndGlyphs")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::SpacingAndGlyphs;
    } else {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Default;
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

/**
 * Parses attributes for \ref xml_tspan elements.
 *
 * @tparam SVGTSpanElement The type of the element to parse.
 * @param context The parser context.
 * @param element The element to parse.
 * @param name The name of the attribute to parse.
 * @param value The value of the attribute to parse.
 */
template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGTSpanElement>(AttributeParseContext& context,
                                                               SVGTSpanElement element,
                                                               const XMLQualifiedNameRef& name,
                                                               std::string_view value) {
  if (name == XMLQualifiedNameRef("x")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().x =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("y")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().y =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dx")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dx =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dy")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dy =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("rotate")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().rotateDegrees =
        ParseRotateListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("textLength")) {
    element.entityHandle().get_or_emplace<components::TextComponent>().textLength =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("lengthAdjust")) {
    if (IsKeyword(value, "spacing")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Spacing;
    } else if (IsKeyword(value, "spacingAndGlyphs")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::SpacingAndGlyphs;
    } else {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Default;
    }
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

/**
 * Parses attributes for \ref xml_textPath elements.
 */
template <>
std::optional<ParseDiagnostic> ParseAttribute<SVGTextPathElement>(AttributeParseContext& context,
                                                                  SVGTextPathElement element,
                                                                  const XMLQualifiedNameRef& name,
                                                                  std::string_view value) {
  if (name == XMLQualifiedNameRef("href") || name == XMLQualifiedNameRef("xlink", "href")) {
    if (!IsOverriddenXLinkHref(element, name)) {
      element.entityHandle().get_or_emplace<components::TextPathComponent>().href = RcString(value);
    }
  } else if (name == XMLQualifiedNameRef("path")) {
    // A `path` that yields no geometry is ignored so that `href` still applies, per SVG 2
    // textPath: the referenced path is the fallback when `path` is absent or in error.
    ParseResult<Path> maybePath = PathParser::Parse(value);
    std::optional<Path> inlinePath;
    if (maybePath.hasResult() && !maybePath.result().empty()) {
      inlinePath = std::move(maybePath.result());
    }
    if (maybePath.hasError()) {
      context.addSubparserWarning(std::move(maybePath.error()), value);
    }
    element.entityHandle().get_or_emplace<components::TextPathComponent>().inlinePath =
        std::move(inlinePath);
  } else if (name == XMLQualifiedNameRef("startOffset")) {
    element.entityHandle().get_or_emplace<components::TextPathComponent>().startOffset =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("textLength")) {
    element.entityHandle().get_or_emplace<components::TextComponent>().textLength =
        ParseLengthAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("lengthAdjust")) {
    if (IsKeyword(value, "spacing")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Spacing;
    } else if (IsKeyword(value, "spacingAndGlyphs")) {
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::SpacingAndGlyphs;
    } else {
      ParseDiagnostic err;
      err.reason = "Invalid lengthAdjust value '" + std::string(value) + "'";
      context.addSubparserWarning(std::move(err), value);
      element.entityHandle().get_or_emplace<components::TextComponent>().lengthAdjust =
          LengthAdjust::Default;
    }
  } else if (name == XMLQualifiedNameRef("method")) {
    element.entityHandle().get_or_emplace<components::TextPathComponent>().method =
        components::TextPathComponent::MethodFromAttribute(value);
  } else if (name == XMLQualifiedNameRef("side")) {
    element.entityHandle().get_or_emplace<components::TextPathComponent>().side =
        components::TextPathComponent::SideFromAttribute(value);
  } else if (name == XMLQualifiedNameRef("spacing")) {
    element.entityHandle().get_or_emplace<components::TextPathComponent>().spacing =
        components::TextPathComponent::SpacingFromAttribute(value);
  } else if (name == XMLQualifiedNameRef("x")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().x =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("y")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().y =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dx")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dx =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("dy")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().dy =
        ParseLengthListAttribute(context, value);
  } else if (name == XMLQualifiedNameRef("rotate")) {
    element.entityHandle().get_or_emplace<components::TextPositioningComponent>().rotateDegrees =
        ParseRotateListAttribute(context, value);
  } else {
    return ParseCommonAttribute(context, element, name, value);
  }

  return std::nullopt;
}

/// Signature of the per-element-type attribute handler stored in \ref kParseAttributeTable.
using ParseAttributeFn = std::optional<ParseDiagnostic> (*)(AttributeParseContext&, SVGElement&,
                                                            const XMLQualifiedNameRef&,
                                                            std::string_view);

/// Downcasts to \p ElementT and runs that type's attribute handler.
template <typename ElementT>
std::optional<ParseDiagnostic> ParseAttributeAs(AttributeParseContext& context, SVGElement& element,
                                                const XMLQualifiedNameRef& name,
                                                std::string_view value) {
  ElementT elementDerived = element.cast<ElementT>();
  return ParseAttribute(context, elementDerived, name, value);
}

/// Runs the handler shared by every element type, used when no element type claims the runtime
/// type (for example \ref ElementType::Unknown).
std::optional<ParseDiagnostic> ParseAttributeGeneric(AttributeParseContext& context,
                                                     SVGElement& element,
                                                     const XMLQualifiedNameRef& name,
                                                     std::string_view value) {
  return ParseAttribute(context, element, name, value);
}

/// Returns true when every element type in \p Types indexes inside a \ref kElementTypeCount-sized
/// table. Guards the assumption \ref kElementTypeCount encodes, that \ref ElementType::View is the
/// last enumerator: an enumerator added after it that a real element type uses would otherwise
/// index past the end of the dispatch table.
template <typename... Types>
constexpr bool AllElementTypesIndexInsideTable(entt::type_list<Types...>) {
  return ((static_cast<size_t>(Types::Type) < kElementTypeCount) && ...);
}

static_assert(AllElementTypesIndexInsideTable(AllSVGElements()),
              "An SVG element type's ElementType is outside the range kElementTypeCount covers. "
              "Update kElementTypeCount in ElementType.h to match the last enumerator.");

/**
 * Build the \ref ElementType-indexed table of attribute handlers.
 *
 * Entries are filled in type-list order and an already-occupied slot is left alone, so a type
 * appearing earlier in \ref AllSVGElements wins - the same element a linear "first type whose
 * `Type` matches" scan would have selected. Types are left null when nothing claims them (\ref
 * ElementType::Unknown, and any enumerator no element type in the list uses), and the caller falls
 * back to the shared handler for those.
 */
template <typename... Types>
constexpr std::array<ParseAttributeFn, kElementTypeCount> BuildParseAttributeTable(
    entt::type_list<Types...>) {
  std::array<ParseAttributeFn, kElementTypeCount> table = {};
  (
      [&table]<typename ElementT>() {
        ParseAttributeFn& slot = table[static_cast<size_t>(ElementT::Type)];
        if (slot == nullptr) {
          slot = &ParseAttributeAs<ElementT>;
        }
      }.template operator()<Types>(),
      ...);
  return table;
}

/// Attribute handler for each element type, replacing a linear walk of the element type list that
/// re-read the element's runtime type at every step.
constexpr std::array<ParseAttributeFn, kElementTypeCount> kParseAttributeTable =
    BuildParseAttributeTable(AllSVGElements());

}  // namespace

std::optional<ParseDiagnostic> ApplyLoadedElementAttribute(AttributeParseContext& context,
                                                           SVGElement& element,
                                                           const XMLQualifiedNameRef& name,
                                                           std::string_view value) noexcept {
  const size_t typeIndex = static_cast<size_t>(element.type());
  const ParseAttributeFn parseFn =
      typeIndex < kParseAttributeTable.size() ? kParseAttributeTable[typeIndex] : nullptr;
  return parseFn != nullptr ? parseFn(context, element, name, value)
                            : ParseAttributeGeneric(context, element, name, value);
}

}  // namespace donner::svg
