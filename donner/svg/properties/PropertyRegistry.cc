#include "donner/svg/properties/PropertyRegistry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <limits>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/CompileTimeMap.h"
#include "donner/base/MathUtils.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Utils.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/css/parser/CssMathParser.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/components/filter/FilterEffect.h"
#include "donner/svg/components/layout/TransformComponent.h"
#include "donner/svg/core/Stroke.h"
#include "donner/svg/core/TransformOrigin.h"
#include "donner/svg/parser/CssTransformParser.h"
#include "donner/svg/parser/LengthPercentageParser.h"
#include "donner/svg/parser/TransformParser.h"
#include "donner/svg/properties/PaintAttributeFastParse.h"
#include "donner/svg/properties/PropertyParsing.h"

#if defined(__clang__) && defined(__APPLE__) && defined(__OPTIMIZE__)
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && \
    !__has_feature(undefined_behavior_sanitizer)
#define DONNER_APPLE_PROPERTY_MINSIZE 1
#endif
#endif

// Keep the property parsers and variable bookkeeping compact in Apple native builds.
#if defined(DONNER_APPLE_PROPERTY_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

namespace donner::svg {

namespace {

void SaturatingAdd(std::size_t& destination, std::size_t value) {
  destination = value > std::numeric_limits<std::size_t>::max() - destination
                    ? std::numeric_limits<std::size_t>::max()
                    : destination + value;
}

void SaturatingAddArrayBytes(std::size_t& destination, std::size_t capacity,
                             std::size_t elementSize) {
  if (elementSize != 0 && capacity > std::numeric_limits<std::size_t>::max() / elementSize) {
    destination = std::numeric_limits<std::size_t>::max();
    return;
  }
  SaturatingAdd(destination, capacity * elementSize);
}

void AddComponentValueBytes(std::size_t& destination, const css::ComponentValue& component);

void AddComponentValuesBytes(std::size_t& destination,
                             const std::vector<css::ComponentValue>& values) {
  SaturatingAddArrayBytes(destination, values.capacity(), sizeof(css::ComponentValue));
  for (const css::ComponentValue& value : values) {
    AddComponentValueBytes(destination, value);
  }
}

void AddComponentValueBytes(std::size_t& destination, const css::ComponentValue& component) {
  if (component.is<css::Function>()) {
    AddComponentValuesBytes(destination, component.get<css::Function>().values);
  } else if (component.is<css::SimpleBlock>()) {
    AddComponentValuesBytes(destination, component.get<css::SimpleBlock>().values);
  }
}

template <typename T>
bool TrySkipToken(std::span<const css::ComponentValue>& components) {
  if (!components.empty() && components.front().isToken<T>()) {
    components = components.subspan(1);
    return true;
  }
  return false;
}

/// Returns true if whitespace tokens were skipped.
bool SkipWhitespace(std::span<const css::ComponentValue>& components) {
  bool foundWhitespace = false;

  while (!components.empty() && components.front().isToken<css::Token::Whitespace>()) {
    components = components.subspan(1);
    foundWhitespace = true;
  }

  return foundWhitespace;
}

ParseResult<Lengthd> ParseStrokeWidth(std::span<const css::ComponentValue> components,
                                      bool allowUserUnits) {
  auto result = parser::ParseLengthPercentage(components, allowUserUnits, /*allowPercentage=*/true,
                                              /*minClamp=*/0.0);
  if (!result.hasError() && !result.result().hasMathExpr() &&
      (!std::isfinite(result.result().value) || result.result().value < 0.0)) {
    ParseDiagnostic err;
    err.reason = "Invalid stroke-width";
    err.range.start =
        !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
    return err;
  }
  return result;
}

ParseResult<std::optional<double>> ParsePathLengthNumber(const css::ComponentValue& component) {
  if (css::parser::IsMathFunction(component)) {
    auto parsed = css::parser::ParseMathNumber(component, /*minClamp=*/0.0);
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    if (parsed.result().isConstant() && std::isfinite(parsed.result().constantValue)) {
      return std::optional<double>(parsed.result().constantValue);
    }
  } else if (const auto* number = component.tryGetToken<css::Token::Number>()) {
    if (std::isfinite(number->value) && number->value >= 0.0) {
      return std::optional<double>(number->value);
    }
  }

  ParseDiagnostic err;
  err.reason = "Invalid path-length";
  err.range.start = component.sourceOffset();
  return err;
}

ParseResult<std::optional<double>> ParsePathLength(
    std::span<const css::ComponentValue> components) {
  if (const auto ident = parser::TryGetSingleIdent(components);
      ident && ident->equalsLowercase("none")) {
    return std::optional<double>(std::nullopt);
  }
  if (components.size() == 1) {
    return ParsePathLengthNumber(components.front());
  }

  ParseDiagnostic err;
  err.reason = "Invalid path-length";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

ParseResult<double> ParseStrokeMiterlimit(std::span<const css::ComponentValue> components) {
  if (components.size() == 1) {
    const css::ComponentValue& component = components.front();
    if (css::parser::IsMathFunction(component)) {
      auto parsed = css::parser::ParseMathNumber(component, /*minClamp=*/0.0);
      if (parsed.hasError()) {
        return std::move(parsed.error());
      }
      if (parsed.result().isConstant()) {
        return parsed.result().constantValue;
      }
    } else if (const auto* number = component.tryGetToken<css::Token::Number>()) {
      if (std::isfinite(number->value) && number->value >= 0.0) {
        return number->value;
      }
      ParseDiagnostic err;
      err.reason = "Invalid stroke-miterlimit";
      err.range.start = component.sourceOffset();
      return err;
    }
  }

  ParseDiagnostic err;
  err.reason = "Invalid number";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

template <typename Value, std::size_t N>
std::optional<Value> LookupKeyword(const RcString& identifier,
                                   const std::pair<std::string_view, Value> (&keywords)[N]) {
  for (const auto& [keyword, value] : keywords) {
    if (identifier.equalsLowercase(keyword)) {
      return value;
    }
  }
  return std::nullopt;
}

template <typename Value, std::size_t N>
std::optional<Value> ParseKeyword(std::span<const css::ComponentValue> components,
                                  const std::pair<std::string_view, Value> (&keywords)[N]) {
  if (components.size() == 1) {
    if (const auto* ident = components.front().tryGetToken<css::Token::Ident>()) {
      return LookupKeyword(ident->value, keywords);
    }
  }
  return std::nullopt;
}

template <const auto& Keywords>
constexpr auto KeywordNames = [] {
  std::array<std::string_view, std::size(Keywords)> names{};
  for (std::size_t i = 0; i < names.size(); ++i) {
    names[i] = Keywords[i].first;
  }
  return names;
}();

constexpr std::pair<std::string_view, Display> kDisplayKeywords[] = {
    {"inline", Display::Inline},
    {"block", Display::Block},
    {"list-item", Display::ListItem},
    {"inline-block", Display::InlineBlock},
    {"table", Display::Table},
    {"inline-table", Display::InlineTable},
    {"table-row-group", Display::TableRowGroup},
    {"table-header-group", Display::TableHeaderGroup},
    {"table-footer-group", Display::TableFooterGroup},
    {"table-row", Display::TableRow},
    {"table-column-group", Display::TableColumnGroup},
    {"table-column", Display::TableColumn},
    {"table-cell", Display::TableCell},
    {"table-caption", Display::TableCaption},
    {"none", Display::None},
};

ParseResult<Display> ParseDisplay(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kDisplayKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid display value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, Direction> kDirectionKeywords[] = {
    {"ltr", Direction::Ltr},
    {"rtl", Direction::Rtl},
};

ParseResult<Direction> ParseDirection(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kDirectionKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid direction value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, UnicodeBidi> kUnicodeBidiKeywords[] = {
    {"normal", UnicodeBidi::Normal},
    {"embed", UnicodeBidi::Embed},
    {"isolate", UnicodeBidi::Isolate},
    {"bidi-override", UnicodeBidi::BidiOverride},
    {"isolate-override", UnicodeBidi::IsolateOverride},
    {"plaintext", UnicodeBidi::Plaintext},
};

ParseResult<UnicodeBidi> ParseUnicodeBidi(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kUnicodeBidiKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid unicode-bidi value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, TextAnchor> kTextAnchorKeywords[] = {
    {"start", TextAnchor::Start},
    {"middle", TextAnchor::Middle},
    {"end", TextAnchor::End},
};

ParseResult<TextAnchor> ParseTextAnchor(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kTextAnchorKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid text-anchor value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

/// Parse CSS isolation property: auto | isolate.
constexpr std::pair<std::string_view, Isolation> kIsolationKeywords[] = {
    {"auto", Isolation::Auto},
    {"isolate", Isolation::Isolate},
};

ParseResult<Isolation> ParseIsolation(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kIsolationKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid isolation value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

/// Parse CSS image-rendering property, including the deprecated SVG aliases. CSS keyword matching
/// is case-insensitive per
/// https://www.w3.org/TR/css-values-4/#keywords (though the SVG 1.1 spec spelling is
/// camelCase); minifiers routinely lowercase the ident. See
/// https://drafts.csswg.org/css-images/#the-image-rendering.
constexpr std::pair<std::string_view, ImageRendering> kImageRenderingKeywords[] = {
    {"auto", ImageRendering::Auto},
    {"smooth", ImageRendering::Smooth},
    {"crisp-edges", ImageRendering::CrispEdges},
    {"pixelated", ImageRendering::Pixelated},
    {"high-quality", ImageRendering::HighQuality},
    {"optimizespeed", ImageRendering::OptimizeSpeed},
    {"optimizequality", ImageRendering::OptimizeQuality},
};

ParseResult<ImageRendering> ParseImageRendering(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kImageRenderingKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid image-rendering value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

/// Parse CSS `paint-order` property: `normal | [ fill || stroke || markers ]`.
/// Listed keywords come first in the given order; any unlisted paint type is
/// appended in the canonical order (fill, stroke, markers). Duplicate keywords
/// and trailing tokens are an error per the grammar.
/// @see https://www.w3.org/TR/SVG2/painting.html#PaintOrder
ParseResult<PaintOrder> ParsePaintOrder(std::span<const css::ComponentValue> components) {
  ParseDiagnostic err;
  err.reason = "Invalid paint-order value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);

  // Collect non-whitespace idents; whitespace separates keywords in the attribute form.
  std::vector<const RcString*> idents;
  for (const auto& component : components) {
    if (component.tryGetToken<css::Token::Whitespace>()) {
      continue;
    }
    const auto* ident = component.tryGetToken<css::Token::Ident>();
    if (!ident) {
      return err;
    }
    idents.push_back(&ident->value);
  }

  // `normal` is the single-keyword reset to the canonical order.
  if (idents.size() == 1 && idents.front()->equalsLowercase("normal")) {
    return PaintOrder{};
  }

  std::array<PaintComponent, 3> listed;
  size_t count = 0;
  bool seenFill = false;
  bool seenStroke = false;
  bool seenMarkers = false;

  for (const RcString* ident : idents) {
    if (count >= 3) {
      return err;
    }

    if (ident->equalsLowercase("fill")) {
      if (seenFill) {
        return err;
      }
      seenFill = true;
      listed[count++] = PaintComponent::Fill;
    } else if (ident->equalsLowercase("stroke")) {
      if (seenStroke) {
        return err;
      }
      seenStroke = true;
      listed[count++] = PaintComponent::Stroke;
    } else if (ident->equalsLowercase("markers")) {
      if (seenMarkers) {
        return err;
      }
      seenMarkers = true;
      listed[count++] = PaintComponent::Markers;
    } else {
      return err;
    }
  }

  if (count == 0) {
    return err;
  }

  // Append any paint types not explicitly listed, in canonical order.
  PaintOrder result;
  result.order = listed;
  size_t idx = count;
  if (!seenFill) {
    result.order[idx++] = PaintComponent::Fill;
  }
  if (!seenStroke) {
    result.order[idx++] = PaintComponent::Stroke;
  }
  if (!seenMarkers) {
    result.order[idx++] = PaintComponent::Markers;
  }

  return result;
}

bool RequiresCssLengthUnits(std::string_view name) {
  return name == "filter" || name == "clip-path" || name == "text-decoration" ||
         name == "text-decoration-thickness";
}

ParseDiagnostic InvalidDecoration() {
  ParseDiagnostic error;
  error.reason = "Invalid text-decoration value";
  return error;
}

bool IsSupportedDecorationLength(const Lengthd& length) {
  if (length.usesViewportUnit()) {
    return false;
  }
  switch (length.unit) {
    case Lengthd::Unit::Ex:
    case Lengthd::Unit::Ch: return false;
    default: return true;
  }
}

ParseResult<TextDecorationThickness> ParseDecorationThickness(
    std::span<const css::ComponentValue> values, bool allowUserUnits) {
  if (values.size() != 1) {
    return InvalidDecoration();
  }
  if (const auto* ident = values.front().tryGetToken<css::Token::Ident>()) {
    if (ident->value.equalsLowercase("auto")) {
      return TextDecorationThickness{};
    }
    if (ident->value.equalsLowercase("from-font")) {
      return TextDecorationThickness{TextDecorationThickness::Kind::FromFont, {}};
    }
  }
  const auto length = parser::ParseLengthPercentage(values.front(), allowUserUnits);
  if (length.hasError() ||
      (!length.result().hasMathExpr() && !std::isfinite(length.result().value))) {
    return InvalidDecoration();
  }
  if (!IsSupportedDecorationLength(length.result())) {
    return InvalidDecoration();
  }
  return TextDecorationThickness{TextDecorationThickness::Kind::Length, length.result()};
}

struct ParsedDecoration {
  TextDecoration lines = TextDecoration::None;
  TextDecorationStyle style = TextDecorationStyle::Solid;
  std::optional<css::Color> color;
  TextDecorationThickness thickness;
  bool lineSpecified = false;
  bool thicknessSpecified = false;
  bool styleSpecified = false;
  bool colorSpecified = false;
};

bool ParseDecorationIdent(const RcString& value, ParsedDecoration& parsed) {
  TextDecoration line = TextDecoration::None;
  if (value.equalsLowercase("underline")) {
    line = TextDecoration::Underline;
  } else if (value.equalsLowercase("overline")) {
    line = TextDecoration::Overline;
  } else if (value.equalsLowercase("line-through")) {
    line = TextDecoration::LineThrough;
  } else if (value.equalsLowercase("none")) {
    if (parsed.lineSpecified) {
      return false;
    }
    parsed.lineSpecified = true;
    return true;
  } else {
    return false;
  }
  if ((parsed.lineSpecified && parsed.lines == TextDecoration::None) ||
      hasFlag(parsed.lines, line)) {
    return false;
  }
  parsed.lines |= line;
  parsed.lineSpecified = true;
  return true;
}

std::optional<TextDecorationStyle> ParseDecorationStyleKeyword(const RcString& value) {
  if (value.equalsLowercase("solid")) {
    return TextDecorationStyle::Solid;
  }
  if (value.equalsLowercase("double")) {
    return TextDecorationStyle::Double;
  }
  if (value.equalsLowercase("dotted")) {
    return TextDecorationStyle::Dotted;
  }
  if (value.equalsLowercase("dashed")) {
    return TextDecorationStyle::Dashed;
  }
  if (value.equalsLowercase("wavy")) {
    return TextDecorationStyle::Wavy;
  }
  return std::nullopt;
}

bool ParseDecorationComponent(const css::ComponentValue& component, ParsedDecoration& parsed,
                              bool allowUserUnits) {
  if (const auto* ident = component.tryGetToken<css::Token::Ident>()) {
    if (ParseDecorationIdent(ident->value, parsed)) {
      return true;
    }
    if (const auto style = ParseDecorationStyleKeyword(ident->value)) {
      if (std::exchange(parsed.styleSpecified, true)) {
        return false;
      }
      parsed.style = *style;
      return true;
    }
  }
  const auto single = std::span(&component, 1);
  const auto thickness = ParseDecorationThickness(single, allowUserUnits);
  if (thickness.hasResult()) {
    if (std::exchange(parsed.thicknessSpecified, true)) {
      return false;
    }
    parsed.thickness = thickness.result();
    return true;
  }
  const auto color = css::parser::ColorParser::Parse(single);
  if (!color.hasResult() || std::exchange(parsed.colorSpecified, true)) {
    return false;
  }
  parsed.color = color.result();
  return true;
}

ParseResult<ParsedDecoration> ParseTextDecoration(std::span<const css::ComponentValue> components,
                                                  bool allowUserUnits) {
  ParsedDecoration parsed;
  bool any = false;
  for (const auto& component : components) {
    if (component.isToken<css::Token::Whitespace>()) {
      continue;
    }
    if (!ParseDecorationComponent(component, parsed, allowUserUnits)) {
      return InvalidDecoration();
    }
    any = true;
  }
  // Every component of the shorthand is optional, but at least one must be present.
  return any ? ParseResult<ParsedDecoration>(parsed)
             : ParseResult<ParsedDecoration>(InvalidDecoration());
}

/// Parse `text-decoration-line`: `none | [ underline || overline || line-through ]`.
ParseResult<TextDecoration> ParseDecorationLine(std::span<const css::ComponentValue> components) {
  ParsedDecoration parsed;
  bool any = false;
  for (const auto& component : components) {
    if (component.isToken<css::Token::Whitespace>()) {
      continue;
    }
    const auto* ident = component.tryGetToken<css::Token::Ident>();
    if (!ident || !ParseDecorationIdent(ident->value, parsed)) {
      return InvalidDecoration();
    }
    any = true;
  }
  return any ? ParseResult<TextDecoration>(parsed.lines)
             : ParseResult<TextDecoration>(InvalidDecoration());
}

/// Parse `text-decoration-style`: `solid | double | dotted | dashed | wavy`.
ParseResult<TextDecorationStyle> ParseDecorationStyle(
    std::span<const css::ComponentValue> components) {
  std::optional<TextDecorationStyle> result;
  for (const auto& component : components) {
    if (component.isToken<css::Token::Whitespace>()) {
      continue;
    }
    const auto* ident = component.tryGetToken<css::Token::Ident>();
    if (result || !ident || !(result = ParseDecorationStyleKeyword(ident->value))) {
      return InvalidDecoration();
    }
  }
  return result ? ParseResult<TextDecorationStyle>(*result)
                : ParseResult<TextDecorationStyle>(InvalidDecoration());
}

/// Set one longhand of a shorthand when the declaration wins the cascade.
template <typename T, PropertyCascade kCascade>
void ApplyShorthandLonghand(Property<T, kCascade>& property,
                            const parser::PropertyParseFnParams& params, std::optional<T> value) {
  if (property.isSpecified() && params.specificity < property.specificity) {
    return;
  }
  if (params.explicitState != PropertyState::NotSet) {
    property.set(params.explicitState, params.specificity);
  } else {
    property.set(std::move(value), params.specificity);
  }
}

std::optional<ParseDiagnostic> ApplyTextDecoration(PropertyRegistry& registry,
                                                   const parser::PropertyParseFnParams& params) {
  // The shorthand sets every longhand; omitted components reset to their initial values.
  ParsedDecoration values;
  if (params.explicitState == PropertyState::NotSet) {
    auto parsed = ParseTextDecoration(params.components(), params.allowUserUnits());
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    values = parsed.result();
  }
  ApplyShorthandLonghand(registry.textDecoration, params, std::optional(values.lines));
  ApplyShorthandLonghand(registry.textDecorationStyle, params, std::optional(values.style));
  ApplyShorthandLonghand(registry.textDecorationColor, params, values.color);
  ApplyShorthandLonghand(registry.textDecorationThickness, params, std::optional(values.thickness));
  return std::nullopt;
}

constexpr std::pair<std::string_view, DominantBaseline> kDominantBaselineKeywords[] = {
    // The SVG 1.1 text-before-edge and text-after-edge names alias CSS baselines.
    {"auto", DominantBaseline::Auto},
    {"text-bottom", DominantBaseline::TextBottom},
    {"text-after-edge", DominantBaseline::TextBottom},
    {"alphabetic", DominantBaseline::Alphabetic},
    {"ideographic", DominantBaseline::Ideographic},
    {"middle", DominantBaseline::Middle},
    {"central", DominantBaseline::Central},
    {"mathematical", DominantBaseline::Mathematical},
    {"hanging", DominantBaseline::Hanging},
    {"text-top", DominantBaseline::TextTop},
    {"text-before-edge", DominantBaseline::TextTop},
    {"use-script", DominantBaseline::UseScript},
    {"no-change", DominantBaseline::NoChange},
    {"reset-size", DominantBaseline::ResetSize},
};

ParseResult<DominantBaseline> ParseDominantBaseline(
    std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kDominantBaselineKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid dominant-baseline value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

/**
 * Parse the `alignment-baseline` keyword set. Reuses \ref DominantBaseline for the result:
 * `baseline` maps to \ref DominantBaseline::Auto (both mean "align to the parent's dominant
 * baseline"), and the SVG 1.1 `before-edge` / `after-edge` keywords map to the same baselines as
 * `text-before-edge` / `text-after-edge`, matching resvg and Chrome.
 */
constexpr std::pair<std::string_view, DominantBaseline> kAlignmentBaselineKeywords[] = {
    // Preserve the SVG 1.1 aliases alongside the CSS baseline names.
    {"auto", DominantBaseline::Auto},
    {"baseline", DominantBaseline::Auto},
    {"text-bottom", DominantBaseline::TextBottom},
    {"text-after-edge", DominantBaseline::TextBottom},
    {"after-edge", DominantBaseline::TextBottom},
    {"alphabetic", DominantBaseline::Alphabetic},
    {"ideographic", DominantBaseline::Ideographic},
    {"middle", DominantBaseline::Middle},
    {"central", DominantBaseline::Central},
    {"mathematical", DominantBaseline::Mathematical},
    {"hanging", DominantBaseline::Hanging},
    {"text-top", DominantBaseline::TextTop},
    {"text-before-edge", DominantBaseline::TextTop},
    {"before-edge", DominantBaseline::TextTop},
};

ParseResult<DominantBaseline> ParseAlignmentBaseline(
    std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kAlignmentBaselineKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid alignment-baseline value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

/// Parse mix-blend-mode CSS keyword values.
constexpr std::pair<std::string_view, MixBlendMode> kMixBlendModeKeywords[] = {
    {"normal", MixBlendMode::Normal},
    {"multiply", MixBlendMode::Multiply},
    {"screen", MixBlendMode::Screen},
    {"overlay", MixBlendMode::Overlay},
    {"darken", MixBlendMode::Darken},
    {"lighten", MixBlendMode::Lighten},
    {"color-dodge", MixBlendMode::ColorDodge},
    {"color-burn", MixBlendMode::ColorBurn},
    {"hard-light", MixBlendMode::HardLight},
    {"soft-light", MixBlendMode::SoftLight},
    {"difference", MixBlendMode::Difference},
    {"exclusion", MixBlendMode::Exclusion},
    {"hue", MixBlendMode::Hue},
    {"saturation", MixBlendMode::Saturation},
    {"color", MixBlendMode::Color},
    {"luminosity", MixBlendMode::Luminosity},
    {"plus-lighter", MixBlendMode::PlusLighter},
};

ParseResult<MixBlendMode> ParseMixBlendMode(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kMixBlendModeKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid mix-blend-mode value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

/// Parse writing-mode: SVG1 values (lr-tb, lr, rl-tb, rl, tb-rl, tb, tb-lr) and
/// CSS3 values (horizontal-tb, vertical-rl, vertical-lr).
constexpr std::pair<std::string_view, WritingMode> kWritingModeKeywords[] = {
    // CSS Writing Modes values followed by supported SVG 1.1 aliases.
    {"horizontal-tb", WritingMode::HorizontalTb},
    {"vertical-rl", WritingMode::VerticalRl},
    {"vertical-lr", WritingMode::VerticalLr},
    {"lr-tb", WritingMode::HorizontalTb},
    {"lr", WritingMode::HorizontalTb},
    {"rl-tb", WritingMode::HorizontalTb},
    {"rl", WritingMode::HorizontalTb},
    {"tb-rl", WritingMode::VerticalRl},
    {"tb", WritingMode::VerticalRl},
    {"tb-lr", WritingMode::VerticalLr},
};

ParseResult<WritingMode> ParseWritingMode(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kWritingModeKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid writing-mode value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, TextOrientation> kTextOrientationKeywords[] = {
    {"mixed", TextOrientation::Mixed},
    {"upright", TextOrientation::Upright},
    {"sideways", TextOrientation::Sideways},
};

ParseResult<TextOrientation> ParseTextOrientation(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kTextOrientationKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid text-orientation value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

std::optional<TextOrientation> GlyphOrientationForDegrees(double value) {
  if (value == 0.0) {
    return TextOrientation::Upright;
  }
  if (value == 90.0) {
    return TextOrientation::Sideways;
  }
  return std::nullopt;
}

ParseResult<TextOrientation> ParseGlyphOrientationVertical(
    std::span<const css::ComponentValue> components) {
  if (components.size() == 1) {
    const auto& component = components.front();
    if (const auto* ident = component.tryGetToken<css::Token::Ident>();
        ident && ident->value.equalsLowercase("auto")) {
      return TextOrientation::Mixed;
    }
    if (const auto* number = component.tryGetToken<css::Token::Number>()) {
      if (const auto orientation = GlyphOrientationForDegrees(number->value)) {
        return *orientation;
      }
    }
    if (const auto* dimension = component.tryGetToken<css::Token::Dimension>();
        dimension && dimension->suffixString.equalsLowercase("deg")) {
      if (const auto orientation = GlyphOrientationForDegrees(dimension->value)) {
        return *orientation;
      }
    }
  }

  ParseDiagnostic err;
  err.reason = "Invalid glyph-orientation-vertical value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

/// Parse "baseline | sub | super | <length> | <percentage>" for baseline-shift.
/// "sub" and "super" are converted to em-relative values matching typical browser rendering.
/// Percentages are relative to font-size per SVG spec, converted to em units.
/// Positive values shift the baseline up (per CSS convention).
ParseResult<Lengthd> ParseBaselineShift(std::span<const css::ComponentValue> components,
                                        bool allowUserUnits) {
  if (components.size() == 1) {
    if (const auto* ident = components.front().tryGetToken<css::Token::Ident>()) {
      if (ident->value.equalsLowercase("baseline")) {
        return Lengthd(0, Lengthd::Unit::None);
      }
      if (ident->value.equalsLowercase("sub")) {
        // Subscript: shift down (~33% of font-size). Negative = down per CSS convention.
        return Lengthd(-0.33, Lengthd::Unit::Em);
      }
      if (ident->value.equalsLowercase("super")) {
        // Superscript: shift up (~40% of font-size). Positive = up per CSS convention.
        return Lengthd(0.4, Lengthd::Unit::Em);
      }
    }
    // Check for percentage: convert to em (percentage of font-size per SVG spec).
    if (const auto* pct = components.front().tryGetToken<css::Token::Percentage>()) {
      return Lengthd(pct->value / 100.0, Lengthd::Unit::Em);
    }
  }
  return parser::ParseLengthPercentage(components, allowUserUnits);
}

/// Parse "normal | <length>" for letter-spacing and word-spacing.
/// "normal" is treated as Lengthd(0).
ParseResult<Lengthd> ParseSpacingValue(std::span<const css::ComponentValue> components,
                                       bool allowUserUnits) {
  if (components.size() == 1) {
    if (const auto* ident = components.front().tryGetToken<css::Token::Ident>()) {
      if (ident->value.equalsLowercase("normal")) {
        return Lengthd(0, Lengthd::Unit::None);
      }
    }
  }
  return parser::ParseLengthPercentage(components, allowUserUnits);
}

/// Parse the SVG2 `inline-size` value: a `<length-percentage>`. The `auto` keyword is treated as
/// `0` (no wrapping area), matching the property's initial value. Negative lengths are clamped to
/// `0` per the spec's non-negative requirement.
ParseResult<Lengthd> ParseInlineSize(std::span<const css::ComponentValue> components,
                                     bool allowUserUnits) {
  if (components.size() == 1) {
    if (const auto* ident = components.front().tryGetToken<css::Token::Ident>()) {
      if (ident->value.equalsLowercase("auto")) {
        return Lengthd(0, Lengthd::Unit::None);
      }
    }
  }

  auto result = parser::ParseLengthPercentage(components, allowUserUnits);
  if (result.hasResult() && result.result().value < 0.0) {
    return Lengthd(0, result.result().unit);
  }
  return result;
}

/// Parse text-indent `<length-percentage>` (including CSS Values 4 units and math expressions).
ParseResult<Lengthd> ParseTextIndent(std::span<const css::ComponentValue> components) {
  auto result = parser::ParseLengthPercentage(components, false);
  if (result.hasError()) {
    return result;
  }
  const auto& length = result.result();
  if (!length.hasMathExpr() && !std::isfinite(length.value)) {
    ParseDiagnostic error;
    error.reason = "Unsupported text-indent length";
    return error;
  }
  return result;
}

constexpr std::pair<std::string_view, Visibility> kVisibilityKeywords[] = {
    {"visible", Visibility::Visible},
    {"hidden", Visibility::Hidden},
    {"collapse", Visibility::Collapse},
};

ParseResult<Visibility> ParseVisibility(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kVisibilityKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid visibility value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, Overflow> kOverflowKeywords[] = {
    {"visible", Overflow::Visible},
    {"hidden", Overflow::Hidden},
    {"scroll", Overflow::Scroll},
    {"auto", Overflow::Auto},
};

ParseResult<Overflow> ParseOverflow(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kOverflowKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid overflow value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, TransformBox> kTransformBoxKeywords[] = {
    {"content-box", TransformBox::ContentBox}, {"border-box", TransformBox::BorderBox},
    {"fill-box", TransformBox::FillBox},       {"stroke-box", TransformBox::StrokeBox},
    {"view-box", TransformBox::ViewBox},
};

ParseResult<TransformBox> ParseTransformBox(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kTransformBoxKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid transform-box value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

std::optional<RcString> ParseUrlComponent(const css::ComponentValue& component) {
  if (const auto* token = component.is<css::Token>() ? &component.get<css::Token>() : nullptr) {
    if (token->is<css::Token::Url>()) {
      return token->get<css::Token::Url>().value;
    }
  }

  if (const auto* function =
          component.is<css::Function>() ? &component.get<css::Function>() : nullptr;
      function && function->name.equalsLowercase("url")) {
    std::span<const css::ComponentValue> values = function->values;
    SkipWhitespace(values);
    if (values.empty()) {
      return std::nullopt;
    }
    const auto* string = values.front().tryGetToken<css::Token::String>();
    if (!string) {
      return std::nullopt;
    }
    values = values.subspan(1);
    SkipWhitespace(values);
    if (values.empty()) {
      return string->value;
    }
  }
  return std::nullopt;
}

ParseResult<PaintServer> ParsePaintReference(const RcString& url,
                                             std::span<const css::ComponentValue> fallback) {
  SkipWhitespace(fallback);
  if (fallback.empty()) {
    return PaintServer(PaintServer::ElementReference(url));
  }

  if (const auto* ident = fallback.front().tryGetToken<css::Token::Ident>();
      ident && ident->value.equalsLowercase("none")) {
    std::span<const css::ComponentValue> remaining = fallback.subspan(1);
    SkipWhitespace(remaining);
    if (remaining.empty()) {
      return PaintServer(PaintServer::ElementReference(url));
    }
  }

  auto color = css::parser::ColorParser::Parse(fallback);
  if (color.hasResult()) {
    return PaintServer(PaintServer::ElementReference(url, color.result()));
  }
  return ParseDiagnostic::Error("Invalid paint server url, failed to parse fallback",
                                fallback.front().sourceOffset());
}

enum class PaintKeyword { None, ContextFill, ContextStroke };

constexpr std::pair<std::string_view, PaintKeyword> kPaintKeywords[] = {
    {"none", PaintKeyword::None},
    {"context-fill", PaintKeyword::ContextFill},
    {"context-stroke", PaintKeyword::ContextStroke},
};

PaintServer PaintForKeyword(PaintKeyword keyword) {
  switch (keyword) {
    case PaintKeyword::None: return PaintServer(PaintServer::None());
    case PaintKeyword::ContextFill: return PaintServer(PaintServer::ContextFill());
    case PaintKeyword::ContextStroke: return PaintServer(PaintServer::ContextStroke());
  }
  UTILS_UNREACHABLE();
}

PaintServer PaintFromFastParsed(const parser::FastParsedPaintServer& fast) {
  switch (fast.kind) {
    case parser::FastPaintServerKind::None: return PaintServer(PaintServer::None());
    case parser::FastPaintServerKind::ContextFill: return PaintServer(PaintServer::ContextFill());
    case parser::FastPaintServerKind::ContextStroke:
      return PaintServer(PaintServer::ContextStroke());
    case parser::FastPaintServerKind::Solid: return PaintServer(PaintServer::Solid(fast.color));
    case parser::FastPaintServerKind::ElementReference:
      return PaintServer(
          PaintServer::ElementReference(RcString(fast.referenceHref), fast.fallback));
  }
  UTILS_UNREACHABLE();
}

ParseResult<PaintServer> ParsePaintServer(std::span<const css::ComponentValue> components) {
  if (components.empty()) {
    ParseDiagnostic err;
    err.reason = "Invalid paint server value";
    return err;
  }

  const css::ComponentValue& firstComponent = components.front();
  if (firstComponent.is<css::Token>()) {
    const auto& token = firstComponent.get<css::Token>();
    if (token.is<css::Token::Ident>()) {
      const RcString& name = token.get<css::Token::Ident>().value;

      if (const auto keyword = LookupKeyword(name, kPaintKeywords)) {
        if (components.size() > 1) {
          ParseDiagnostic err;
          err.reason = "Unexpected tokens after paint server value";
          err.range.start = token.offset();
          err.range.start.offset.value() += name.size();
          return err;
        }

        return PaintForKeyword(*keyword);
      }
    }
  }

  if (const std::optional<RcString> url = ParseUrlComponent(firstComponent)) {
    return ParsePaintReference(*url, components.subspan(1));
  }

  // If we couldn't parse yet, try parsing as a color.
  auto colorResult = css::parser::ColorParser::Parse(components);
  if (colorResult.hasResult()) {
    return PaintServer(PaintServer::Solid(colorResult.result()));
  }

  ParseDiagnostic err;
  err.reason = "Invalid paint server";
  err.range.start = firstComponent.sourceOffset();
  return err;
}

ParseResult<PaintServer> ParsePaintServer(const parser::PropertyParseFnParams& params) {
  if (const std::string_view* str = std::get_if<std::string_view>(&params.valueOrComponents)) {
    const std::string_view attributeValue = *str;
    if (const std::optional<parser::FastParsedPaintServer> paint =
            parser::TryParsePaintServerFast(attributeValue)) {
      return PaintFromFastParsed(*paint);
    }
  }
  return ParsePaintServer(params.components());
}

constexpr std::pair<std::string_view, FillRule> kFillRuleKeywords[] = {
    {"nonzero", FillRule::NonZero},
    {"evenodd", FillRule::EvenOdd},
};

ParseResult<FillRule> ParseFillRule(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kFillRuleKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid fill rule";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, ColorInterpolation> kColorInterpolationKeywords[] = {
    {"srgb", ColorInterpolation::SRGB},
    {"linearrgb", ColorInterpolation::LinearRGB},
    {"auto", ColorInterpolation::Auto},
};

ParseResult<ColorInterpolation> ParseColorInterpolation(
    std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kColorInterpolationKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid color-interpolation value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, ColorInterpolationFilters>
    kColorInterpolationFiltersKeywords[] = {
        {"srgb", ColorInterpolationFilters::SRGB},
        {"linearrgb", ColorInterpolationFilters::LinearRGB},
        {"auto", ColorInterpolationFilters::LinearRGB},
};

ParseResult<ColorInterpolationFilters> ParseColorInterpolationFilters(
    std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kColorInterpolationFiltersKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid color-interpolation-filters value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, ClipRule> kClipRuleKeywords[] = {
    {"nonzero", ClipRule::NonZero},
    {"evenodd", ClipRule::EvenOdd},
};

ParseResult<ClipRule> ParseClipRule(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kClipRuleKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid clip-rule value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, MaskType> kMaskTypeKeywords[] = {
    {"luminance", MaskType::Luminance},
    {"alpha", MaskType::Alpha},
};

ParseResult<MaskType> ParseMaskType(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kMaskTypeKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid mask-type value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, StrokeLinecap> kStrokeLinecapKeywords[] = {
    {"butt", StrokeLinecap::Butt},
    {"round", StrokeLinecap::Round},
    {"square", StrokeLinecap::Square},
};

ParseResult<StrokeLinecap> ParseStrokeLinecap(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kStrokeLinecapKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid linecap";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr std::pair<std::string_view, StrokeLinejoin> kStrokeLinejoinKeywords[] = {
    {"miter", StrokeLinejoin::Miter},
    {"round", StrokeLinejoin::Round},
    {"bevel", StrokeLinejoin::Bevel},
};

ParseResult<StrokeLinejoin> ParseStrokeLinejoin(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kStrokeLinejoinKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid linejoin";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

std::optional<ParseDiagnostic> SkipDasharraySeparator(
    std::span<const css::ComponentValue>& components) {
  if (TrySkipToken<css::Token::Whitespace>(components) ||
      TrySkipToken<css::Token::Comma>(components) || components.empty()) {
    TrySkipToken<css::Token::Whitespace>(components);
    return std::nullopt;
  }
  ParseDiagnostic err;
  err.reason = "Unexpected tokens after dasharray value";
  err.range.start =
      !components.empty() ? components.front().sourceOffset() : FileOffset::EndOfString();
  return err;
}

ParseResult<Lengthd> ValidateDasharrayLength(ParseResult<Lengthd> parsed, FileOffset offset) {
  if (!parsed.hasError() && !parsed.result().hasMathExpr() &&
      (!std::isfinite(parsed.result().value) || parsed.result().value < 0.0)) {
    ParseDiagnostic err;
    err.reason = "Invalid stroke-dasharray";
    err.range.start = offset;
    return err;
  }
  return parsed;
}

ParseResult<Lengthd> ParseDasharrayValue(const css::ComponentValue& component) {
  if (css::parser::IsMathFunction(component)) {
    return ValidateDasharrayLength(
        parser::ParseLengthPercentage(component, /*allowUserUnits=*/true,
                                      /*allowPercentage=*/true, /*minClamp=*/0.0),
        component.sourceOffset());
  }
  if (const auto* dimension = component.tryGetToken<css::Token::Dimension>()) {
    if (!dimension->suffixUnit) {
      ParseDiagnostic err;
      err.reason = "Invalid unit on length";
      err.range.start = component.sourceOffset();
      return err;
    }
    return ValidateDasharrayLength(Lengthd(dimension->value, dimension->suffixUnit.value()),
                                   component.sourceOffset());
  }
  if (const auto* percentage = component.tryGetToken<css::Token::Percentage>()) {
    return ValidateDasharrayLength(Lengthd(percentage->value, Lengthd::Unit::Percent),
                                   component.sourceOffset());
  }
  if (const auto* number = component.tryGetToken<css::Token::Number>()) {
    return ValidateDasharrayLength(Lengthd(number->value, Lengthd::Unit::None),
                                   component.sourceOffset());
  }
  ParseDiagnostic err;
  err.reason = "Unexpected token in dasharray";
  err.range.start = component.sourceOffset();
  return err;
}

ParseResult<StrokeDasharray> ParseStrokeDasharray(std::span<const css::ComponentValue> components) {
  // https://www.w3.org/TR/css-values-4/#mult-comma
  StrokeDasharray result;
  if (const auto ident = parser::TryGetSingleIdent(components);
      ident && ident->equalsLowercase("none")) {
    return result;
  }
  while (!components.empty()) {
    if (!result.empty()) {
      if (auto error = SkipDasharraySeparator(components)) {
        return std::move(*error);
      }
    }
    if (components.empty()) {
      break;
    }
    auto value = ParseDasharrayValue(components.front());
    if (value.hasError()) {
      return std::move(value.error());
    }
    result.emplace_back(value.result());
    components = components.subspan(1);
  }
  return result;
}

ParseResult<TransformOrigin> ParseTransformOrigin(std::span<const css::ComponentValue> components) {
  SkipWhitespace(components);

  auto parseCoord = [](const css::ComponentValue& component, bool isY) -> ParseResult<Lengthd> {
    if (const auto* ident = component.tryGetToken<css::Token::Ident>()) {
      const RcString& value = ident->value;
      if (!isY) {
        if (value.equalsLowercase("left")) {
          return Lengthd(0, Lengthd::Unit::Percent);
        } else if (value.equalsLowercase("right")) {
          return Lengthd(100, Lengthd::Unit::Percent);
        } else if (value.equalsLowercase("center")) {
          return Lengthd(50, Lengthd::Unit::Percent);
        }
      } else {
        if (value.equalsLowercase("top")) {
          return Lengthd(0, Lengthd::Unit::Percent);
        } else if (value.equalsLowercase("bottom")) {
          return Lengthd(100, Lengthd::Unit::Percent);
        } else if (value.equalsLowercase("center")) {
          return Lengthd(50, Lengthd::Unit::Percent);
        }
      }
    }

    return parser::ParseLengthPercentage(component, true);
  };

  // Helper to detect if the first token is a Y-axis keyword (top/bottom).
  auto isYKeyword = [](const css::ComponentValue& component) -> bool {
    if (const auto* ident = component.tryGetToken<css::Token::Ident>()) {
      return ident->value.equalsLowercase("top") || ident->value.equalsLowercase("bottom");
    }
    return false;
  };

  TransformOrigin result{Lengthd(50, Lengthd::Unit::Percent), Lengthd(50, Lengthd::Unit::Percent)};

  if (!components.empty()) {
    // Check if the first keyword is a Y-axis keyword before parsing.
    const bool firstIsYKeyword = isYKeyword(components.front());

    // Parse the first coordinate. If it's a Y keyword, parse with isY=true so
    // that "top" and "bottom" are recognized.
    auto first = parseCoord(components.front(), firstIsYKeyword);
    if (first.hasError()) {
      return std::move(first.error());
    }
    auto firstCoord = first.result();
    components = components.subspan(1);

    // If no whitespace follows (single-value syntax), default the other axis to 50%.
    if (!SkipWhitespace(components)) {
      if (firstIsYKeyword) {
        // e.g. "top" or "bottom" -> x defaults to 50%, firstCoord is the y value.
        return TransformOrigin{Lengthd(50, Lengthd::Unit::Percent), firstCoord};
      } else {
        // e.g. "center", "left", "right", or a length -> y defaults to 50%.
        return TransformOrigin{firstCoord, Lengthd(50, Lengthd::Unit::Percent)};
      }
    }

    if (firstIsYKeyword) {
      // Two-value syntax where first was a Y keyword: assign to y, parse second as x.
      result.y = firstCoord;
    } else {
      result.x = firstCoord;
    }

    if (!components.empty()) {
      auto second = parseCoord(components.front(), !firstIsYKeyword);
      if (second.hasError()) {
        return std::move(second.error());
      }
      if (firstIsYKeyword) {
        result.x = second.result();
      } else {
        result.y = second.result();
      }
      components = components.subspan(1);
    }

    SkipWhitespace(components);

    if (!components.empty()) {
      ParseDiagnostic err;
      err.reason = "Unexpected token in transform-origin";
      err.range.start = components.front().sourceOffset();
      return err;
    }
  }

  return result;
}

ParseResult<Reference> ParseReference(std::string_view tag,
                                      std::span<const css::ComponentValue> components) {
  if (components.empty()) {
    ParseDiagnostic err;
    err.reason = std::string("Empty ") + std::string(tag) + " value";
    return err;
  }

  const css::ComponentValue& firstComponent = components.front();
  if (firstComponent.is<css::Token>()) {
    const auto& token = firstComponent.get<css::Token>();
    if (token.is<css::Token::Url>()) {
      const auto& url = token.get<css::Token::Url>();
      return Reference{url.value};
    }
  }

  ParseDiagnostic err;
  err.reason = "Invalid url reference";
  err.range.start = firstComponent.sourceOffset();
  return err;
}

/**
 * Parses a `none | <url>` value, the grammar of `marker-start`, `marker-mid`, `marker-end` and
 * the `marker` shorthand (SVG 2, 13.7.2 and 13.7.3), and the single-reference subset of `mask`
 * that Donner supports (the SVG 1.1 grammar; CSS Masking 1 `<mask-layer>#` is not). `none` gives no
 * reference, which still sets the property and so cancels an inherited marker. A `<url>` may be
 * written `url(#m)` or with a quoted string, `url("#m")` (CSS Values 4, 4.5 Resource Locators). A
 * token after the value fails the grammar, so the declaration is ignored (CSS 2.1, 4.2 Rules for
 * handling parsing errors).
 *
 * @param tag Property name, for diagnostics.
 * @param components Trimmed component values of the declaration.
 * @return The reference, `std::nullopt` for `none`, or a parse error.
 */
ParseResult<std::optional<Reference>> ParseReferenceOrNone(
    std::string_view tag, std::span<const css::ComponentValue> components) {
  if (const auto ident = parser::TryGetSingleIdent(components);
      ident && ident->equalsLowercase("none")) {
    return std::optional<Reference>();
  }
  if (components.empty()) {
    ParseDiagnostic err;
    err.reason = std::string("Empty ") + std::string(tag) + " value";
    return err;
  }
  if (const std::optional<RcString> url = ParseUrlComponent(components.front())) {
    if (components.size() == 1) {
      return std::optional<Reference>(Reference(*url));
    }
    ParseDiagnostic err;
    err.reason = std::string("Unexpected tokens after ") + std::string(tag) + " reference";
    err.range.start = components[1].sourceOffset();
    return err;
  }

  ParseDiagnostic err;
  err.reason = "Invalid url reference";
  err.range.start = components.front().sourceOffset();
  return err;
}

std::optional<ParseDiagnostic> ApplyMaskShorthand(PropertyRegistry& registry,
                                                  const parser::PropertyParseFnParams& params) {
  std::optional<std::vector<MaskImageSource>> images;
  std::optional<std::vector<MaskMode>> modes;
  std::optional<std::vector<MaskRepeat>> repeats;
  std::optional<std::vector<MaskPosition>> positions;
  std::optional<std::vector<MaskGeometryBox>> clips;
  std::optional<std::vector<MaskGeometryBox>> origins;
  std::optional<std::vector<MaskSize>> sizes;
  std::optional<std::vector<MaskComposite>> composites;
  if (params.explicitState == PropertyState::NotSet) {
    auto parsed = ParseMaskShorthand(params.components());
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    auto& value = parsed.result();
    images = std::move(value.images);
    modes = std::move(value.modes);
    repeats = std::move(value.repeats);
    positions = std::move(value.positions);
    clips = std::move(value.clips);
    origins = std::move(value.origins);
    sizes = std::move(value.sizes);
    composites = std::move(value.composites);
  }
  ApplyShorthandLonghand(registry.maskImage, params, std::move(images));
  ApplyShorthandLonghand(registry.maskMode, params, std::move(modes));
  ApplyShorthandLonghand(registry.maskRepeat, params, std::move(repeats));
  ApplyShorthandLonghand(registry.maskPosition, params, std::move(positions));
  ApplyShorthandLonghand(registry.maskClip, params, std::move(clips));
  ApplyShorthandLonghand(registry.maskOrigin, params, std::move(origins));
  ApplyShorthandLonghand(registry.maskSize, params, std::move(sizes));
  ApplyShorthandLonghand(registry.maskComposite, params, std::move(composites));
  return std::nullopt;
}

std::optional<ParseDiagnostic> ApplyMarkerShorthand(PropertyRegistry& registry,
                                                    const parser::PropertyParseFnParams& params) {
  std::optional<Reference> marker;
  if (params.explicitState == PropertyState::NotSet) {
    auto parsed = ParseReferenceOrNone("marker", params.components());
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    marker = std::move(parsed.result());
  }
  ApplyShorthandLonghand(registry.markerStart, params, marker);
  ApplyShorthandLonghand(registry.markerMid, params, marker);
  ApplyShorthandLonghand(registry.markerEnd, params, std::move(marker));
  return std::nullopt;
}

ParseResult<std::optional<ClipPath>> ParseClipPathValue(
    const parser::PropertyParseFnParams& params) {
  using Result = std::optional<ClipPath>;
  const auto components = params.components();
  if (const auto ident = parser::TryGetSingleIdent(components);
      ident && ident->equalsLowercase("none")) {
    return Result();
  }
  if (components.empty()) {
    return ParseReference("clip-path", components).map<Result>([](Reference reference) {
      return ClipPath(std::move(reference));
    });
  }
  if (const auto url = ParseUrlComponent(components.front())) {
    if (components.size() == 1) {
      return Result(ClipPath(Reference(*url)));
    }
    ParseDiagnostic error;
    error.reason = "Unexpected tokens after clip-path reference";
    return error;
  }
  return ParseBasicShapeClipPath(components, params.allowUserUnits())
      .map<Result>([](ClipPath clip) { return Result(std::move(clip)); });
}

/// Clamps non-finite or >= 2^53-turn angles in degrees to 0deg per CSS Values 4 section 5.
double ClampPeriodicAngleDegrees(double degrees) {
  constexpr double kMaxPeriodicAngleDegrees = 360.0 * 9007199254740992.0;
  if (!std::isfinite(degrees) || std::abs(degrees) >= kMaxPeriodicAngleDegrees) {
    return 0.0;
  }
  return degrees;
}

/// Clamps infinities to the finite `double` range and censors NaN to 0 per CSS Values 4.
double ClampToFiniteDouble(double value) {
  if (std::isnan(value)) {
    return 0.0;
  }
  return std::clamp(value, std::numeric_limits<double>::lowest(),
                    std::numeric_limits<double>::max());
}

/// Parse a CSS angle value from a Dimension token, converting to degrees.
std::optional<double> ParseAngleDegrees(const css::Token::Dimension& dimension) {
  const RcString& suffix = dimension.suffixString;
  if (suffix.equalsLowercase("deg")) {
    return ClampPeriodicAngleDegrees(dimension.value);
  } else if (suffix.equalsLowercase("grad")) {
    return ClampPeriodicAngleDegrees(dimension.value / 400.0 * 360.0);
  } else if (suffix.equalsLowercase("rad")) {
    return ClampPeriodicAngleDegrees(dimension.value * MathConstants<double>::kRadToDeg);
  } else if (suffix.equalsLowercase("turn")) {
    return ClampPeriodicAngleDegrees(dimension.value * 360.0);
  }
  return std::nullopt;
}

/// Reject extra operands in a filter function that accepts at most one argument.
std::optional<ParseDiagnostic> ValidateSingleFilterOperand(
    std::span<const css::ComponentValue> values) {
  SkipWhitespace(values);
  if (values.empty()) {
    return std::nullopt;
  }
  values = values.subspan(1);
  SkipWhitespace(values);
  if (!values.empty()) {
    ParseDiagnostic err;
    err.reason = "Unexpected extra values in filter function";
    err.range.start = values.front().sourceOffset();
    return err;
  }
  return std::nullopt;
}

/// Parse a number-or-percentage argument from a filter function's values.
/// Returns the amount as a decimal (e.g. 50% → 0.5, 2 → 2.0).
/// If values are empty, returns the default value.
ParseResult<double> ParseNumberPercentage(std::span<const css::ComponentValue> values,
                                          double defaultValue) {
  if (auto error = ValidateSingleFilterOperand(values)) {
    return std::move(*error);
  }

  if (values.empty()) {
    return defaultValue;
  }

  std::span<const css::ComponentValue> remaining = values;
  SkipWhitespace(remaining);

  if (remaining.empty()) {
    return defaultValue;
  }

  const auto& arg = remaining.front();
  if (css::parser::IsMathFunction(arg)) {
    auto parsed = css::parser::ParseMathNumberOrPercentage(arg, /*scalePercentZeroToOne=*/true);
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    if (parsed.result().isConstant()) {
      return ClampToFiniteDouble(parsed.result().constantValue);
    }
  } else if (const auto* number = arg.tryGetToken<css::Token::Number>()) {
    return ClampToFiniteDouble(number->value);
  } else if (const auto* percentage = arg.tryGetToken<css::Token::Percentage>()) {
    return ClampToFiniteDouble(percentage->value / 100.0);
  }

  ParseDiagnostic err;
  err.reason = "Expected number or percentage";
  err.range.start = arg.sourceOffset();
  return err;
}

/// Parse a nonnegative number-or-percentage amount, with an omitted amount defaulting to one.
ParseResult<double> ParseFilterAmount(const css::Function& function, std::string_view name) {
  auto result = ParseNumberPercentage(function.values, 1.0);
  if (result.hasError()) {
    return std::move(result.error());
  }
  if (result.result() < 0.0) {
    ParseDiagnostic err;
    err.reason = "Negative value not allowed for " + std::string(name) + "()";
    err.range.start = function.sourceOffset;
    return err;
  }
  return result.result();
}

/// Parse hue rotation while preserving zero and omitted-angle defaults.
ParseResult<FilterEffect> ParseHueRotate(const css::Function& function) {
  if (auto error = ValidateSingleFilterOperand(function.values)) {
    return std::move(*error);
  }
  if (function.values.empty()) {
    return FilterEffect(FilterEffect::HueRotate{0.0});
  }
  std::span<const css::ComponentValue> remaining = function.values;
  SkipWhitespace(remaining);
  if (remaining.empty()) {
    return FilterEffect(FilterEffect::HueRotate{0.0});
  }
  const auto& arg = remaining.front();
  if (css::parser::IsMathFunction(arg)) {
    auto parsed = css::parser::ParseMathAngleDegrees(arg);
    if (!parsed.hasError() && parsed.result().isConstant()) {
      return FilterEffect(
          FilterEffect::HueRotate{ClampPeriodicAngleDegrees(parsed.result().constantValue)});
    }
  } else if (const auto* dimension = arg.tryGetToken<css::Token::Dimension>()) {
    if (auto degrees = ParseAngleDegrees(*dimension)) {
      return FilterEffect(FilterEffect::HueRotate{*degrees});
    }
    ParseDiagnostic err;
    err.reason = "Invalid angle unit for hue-rotate";
    err.range.start = arg.sourceOffset();
    return err;
  }
  // Accept bare 0 as 0deg.
  if (const auto* number = arg.tryGetToken<css::Token::Number>()) {
    if (number->value == 0.0) {
      return FilterEffect(FilterEffect::HueRotate{0.0});
    }
  }
  ParseDiagnostic err;
  err.reason = "Invalid hue-rotate value";
  err.range.start = arg.sourceOffset();
  return err;
}

/// Consume one drop-shadow length, permitting nonzero unitless values only in SVG attributes.
std::optional<Lengthd> ParseDropShadowLength(
    std::span<const css::ComponentValue>& remaining, bool allowUserUnits,
    double minClamp = -std::numeric_limits<double>::infinity()) {
  if (remaining.empty()) {
    return std::nullopt;
  }
  const auto& arg = remaining.front();
  if (css::parser::IsMathFunction(arg)) {
    auto parsed =
        parser::ParseLengthPercentage(arg, allowUserUnits, /*allowPercentage=*/false, minClamp);
    if (!parsed.hasError()) {
      remaining = remaining.subspan(1);
      return parsed.result();
    }
    return std::nullopt;
  }
  if (const auto* dimension = arg.tryGetToken<css::Token::Dimension>()) {
    if (dimension->suffixUnit && *dimension->suffixUnit != Lengthd::Unit::Percent) {
      remaining = remaining.subspan(1);
      return Lengthd(dimension->value, *dimension->suffixUnit);
    }
  } else if (const auto* number = arg.tryGetToken<css::Token::Number>();
             number && (allowUserUnits || number->value == 0.0)) {
    remaining = remaining.subspan(1);
    return Lengthd(number->value, Lengthd::Unit::None);
  }
  return std::nullopt;
}

ParseResult<FilterEffect> ParseBlurFilterArg(const css::ComponentValue& arg, bool allowUserUnits) {
  if (css::parser::IsMathFunction(arg)) {
    auto parsed = parser::ParseLengthPercentage(arg, allowUserUnits, /*allowPercentage=*/false,
                                                /*minClamp=*/0.0);
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    return FilterEffect(FilterEffect::Blur{parsed.result(), parsed.result()});
  }
  if (const auto* dimension = arg.tryGetToken<css::Token::Dimension>()) {
    if (!dimension->suffixUnit || dimension->suffixUnit == Lengthd::Unit::Percent) {
      return ParseDiagnostic::Error("Invalid unit on blur length", arg.sourceOffset());
    }
    if (dimension->value < 0.0) {
      return ParseDiagnostic::Error("Negative value not allowed for blur()", arg.sourceOffset());
    }
    const Lengthd stdDeviation(dimension->value, dimension->suffixUnit.value());
    return FilterEffect(FilterEffect::Blur{stdDeviation, stdDeviation});
  }
  if (const auto* number = arg.tryGetToken<css::Token::Number>()) {
    if (number->value < 0.0) {
      return ParseDiagnostic::Error("Negative value not allowed for blur()", arg.sourceOffset());
    }
    if (number->value == 0.0) {
      return FilterEffect(
          FilterEffect::Blur{Lengthd(0.0, Lengthd::Unit::Px), Lengthd(0.0, Lengthd::Unit::Px)});
    }
    if (allowUserUnits) {
      const Lengthd stdDeviation(number->value, Lengthd::Unit::None);
      return FilterEffect(FilterEffect::Blur{stdDeviation, stdDeviation});
    }
  }
  return ParseDiagnostic::Error("Invalid blur value", arg.sourceOffset());
}

ParseResult<FilterEffect> ParseBlurFilter(const css::Function& function, bool allowUserUnits) {
  std::span<const css::ComponentValue> remaining = function.values;
  SkipWhitespace(remaining);
  if (remaining.empty()) {
    return FilterEffect(
        FilterEffect::Blur{Lengthd(0.0, Lengthd::Unit::Px), Lengthd(0.0, Lengthd::Unit::Px)});
  }
  const auto& arg = remaining.front();
  remaining = remaining.subspan(1);
  SkipWhitespace(remaining);
  if (!remaining.empty()) {
    return ParseDiagnostic::Error("Unexpected extra values in blur()",
                                  remaining.front().sourceOffset());
  }
  return ParseBlurFilterArg(arg, allowUserUnits);
}

template <typename EffectT>
ParseResult<FilterEffect> ParseAmountFilterEffect(const css::Function& function,
                                                  std::string_view name, bool clampToUnit) {
  auto result = ParseFilterAmount(function, name);
  if (result.hasError()) {
    return std::move(result.error());
  }
  const double amount = clampToUnit ? std::clamp(result.result(), 0.0, 1.0) : result.result();
  return FilterEffect(EffectT{amount});
}

bool TryConsumeDropShadowColor(std::span<const css::ComponentValue>& remaining, css::Color& color) {
  if (remaining.empty()) {
    return false;
  }
  auto colorResult = css::parser::ColorParser::Parse(remaining.subspan(0, 1));
  if (colorResult.hasError()) {
    return false;
  }
  color = colorResult.result();
  remaining = remaining.subspan(1);
  SkipWhitespace(remaining);
  return true;
}

ParseResult<FilterEffect> ParseDropShadowFilter(const css::Function& function,
                                                bool allowUserUnits) {
  std::span<const css::ComponentValue> remaining = function.values;
  SkipWhitespace(remaining);

  css::Color color{css::Color::CurrentColor{}};
  const bool foundColor = TryConsumeDropShadowColor(remaining, color);

  auto offsetX = ParseDropShadowLength(remaining, allowUserUnits);
  if (!offsetX) {
    return ParseDiagnostic::Error(
        "Expected offset-x for drop-shadow",
        !remaining.empty() ? remaining.front().sourceOffset() : FileOffset::Offset(0));
  }
  SkipWhitespace(remaining);

  auto offsetY = ParseDropShadowLength(remaining, allowUserUnits);
  if (!offsetY) {
    return ParseDiagnostic::Error(
        "Expected offset-y for drop-shadow",
        !remaining.empty() ? remaining.front().sourceOffset() : FileOffset::Offset(0));
  }
  SkipWhitespace(remaining);

  Lengthd stdDeviation(0.0, Lengthd::Unit::Px);
  if (auto blur = ParseDropShadowLength(remaining, allowUserUnits, /*minClamp=*/0.0)) {
    stdDeviation = *blur;
    SkipWhitespace(remaining);
  }
  if (!stdDeviation.hasMathExpr() && stdDeviation.value < 0.0) {
    return ParseDiagnostic::Error("Negative standard deviation is not allowed for drop-shadow()",
                                  function.sourceOffset);
  }
  if (!foundColor) {
    std::ignore = TryConsumeDropShadowColor(remaining, color);
  }
  if (!remaining.empty()) {
    return ParseDiagnostic::Error("Unexpected extra values in drop-shadow()",
                                  remaining.front().sourceOffset());
  }
  return FilterEffect(FilterEffect::DropShadow{*offsetX, *offsetY, stdDeviation, color});
}

std::optional<ParseResult<FilterEffect>> TryParseAmountFilterFunction(
    const css::Function& function) {
  if (function.name.equalsLowercase("brightness")) {
    return ParseAmountFilterEffect<FilterEffect::Brightness>(function, "brightness", false);
  }
  if (function.name.equalsLowercase("contrast")) {
    return ParseAmountFilterEffect<FilterEffect::Contrast>(function, "contrast", false);
  }
  if (function.name.equalsLowercase("grayscale")) {
    return ParseAmountFilterEffect<FilterEffect::Grayscale>(function, "grayscale", true);
  }
  if (function.name.equalsLowercase("invert")) {
    return ParseAmountFilterEffect<FilterEffect::Invert>(function, "invert", true);
  }
  if (function.name.equalsLowercase("opacity")) {
    return ParseAmountFilterEffect<FilterEffect::FilterOpacity>(function, "opacity", true);
  }
  if (function.name.equalsLowercase("saturate")) {
    return ParseAmountFilterEffect<FilterEffect::Saturate>(function, "saturate", false);
  }
  if (function.name.equalsLowercase("sepia")) {
    return ParseAmountFilterEffect<FilterEffect::Sepia>(function, "sepia", true);
  }
  return std::nullopt;
}

/// Parse a single CSS filter function and return the corresponding FilterEffect.
ParseResult<FilterEffect> ParseFilterFunction(const css::Function& function, bool allowUserUnits) {
  if (function.name.equalsLowercase("blur")) {
    return ParseBlurFilter(function, allowUserUnits);
  }
  if (function.name.equalsLowercase("hue-rotate")) {
    return ParseHueRotate(function);
  }
  if (auto amountFilter = TryParseAmountFilterFunction(function)) {
    return std::move(*amountFilter);
  }
  if (function.name.equalsLowercase("drop-shadow")) {
    return ParseDropShadowFilter(function, allowUserUnits);
  }

  ParseDiagnostic err;
  err.reason = "Unknown filter function '" + std::string(function.name) + "'";
  err.range.start = function.sourceOffset;
  return err;
}

ParseResult<std::vector<FilterEffect>> ParseFilter(std::span<const css::ComponentValue> components,
                                                   bool allowUserUnits) {
  if (components.empty()) {
    ParseDiagnostic err;
    err.reason = "Invalid filter value";
    return err;
  }

  std::span<const css::ComponentValue> remaining = components;
  SkipWhitespace(remaining);

  // Check for "none" keyword.
  if (remaining.size() == 1 || (remaining.size() >= 1 && remaining.front().is<css::Token>())) {
    const auto& first = remaining.front();
    if (const auto* ident = first.tryGetToken<css::Token::Ident>()) {
      if (ident->value.equalsLowercase("none")) {
        return std::vector<FilterEffect>();
      }
    }
  }

  // Parse list of filter functions and/or url() references.
  std::vector<FilterEffect> effects;
  while (!remaining.empty()) {
    SkipWhitespace(remaining);
    if (remaining.empty()) {
      break;
    }

    const css::ComponentValue& component = remaining.front();

    if (component.is<css::Token>()) {
      const auto& token = component.get<css::Token>();
      if (token.is<css::Token::Url>()) {
        const auto& url = token.get<css::Token::Url>();
        effects.emplace_back(FilterEffect::ElementReference(url.value));
        remaining = remaining.subspan(1);
        continue;
      }
      // url("...") with quotes is parsed as a function token.
    }

    if (component.is<css::Function>()) {
      const auto& function = component.get<css::Function>();
      // Handle url("...") with quoted argument.
      if (function.name.equalsLowercase("url")) {
        if (!function.values.empty()) {
          std::span<const css::ComponentValue> funcValues = function.values;
          SkipWhitespace(funcValues);
          if (!funcValues.empty()) {
            if (const auto* str = funcValues.front().tryGetToken<css::Token::String>()) {
              effects.emplace_back(FilterEffect::ElementReference(str->value));
              remaining = remaining.subspan(1);
              continue;
            }
          }
        }
      }

      auto result = ParseFilterFunction(function, allowUserUnits);
      if (result.hasError()) {
        return std::move(result.error());
      }
      effects.push_back(std::move(result.result()));
      remaining = remaining.subspan(1);
      continue;
    }

    // Skip comma separators if present.
    if (component.isToken<css::Token::Comma>()) {
      remaining = remaining.subspan(1);
      continue;
    }

    ParseDiagnostic err;
    err.reason = "Invalid filter value";
    err.range.start = component.sourceOffset();
    return err;
  }

  if (effects.empty()) {
    ParseDiagnostic err;
    err.reason = "Invalid filter value";
    return err;
  }

  return effects;
}

constexpr std::pair<std::string_view, PointerEvents> kPointerEventsKeywords[] = {
    {"auto", PointerEvents::Auto},
    {"none", PointerEvents::None},
    {"bounding-box", PointerEvents::BoundingBox},
    {"visiblefill", PointerEvents::VisibleFill},
    {"visiblepainted", PointerEvents::VisiblePainted},
    {"visiblestroke", PointerEvents::VisibleStroke},
    {"visible", PointerEvents::Visible},
    {"painted", PointerEvents::Painted},
    {"fill", PointerEvents::Fill},
    {"stroke", PointerEvents::Stroke},
    {"all", PointerEvents::All},
};

ParseResult<PointerEvents> ParsePointerEvents(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kPointerEventsKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid pointer-events";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

// Keyword table for the `cursor` property, in specification order. A table
// plus one comparison loop stays readable as the list grows, where a chain of
// nearly forty branches did not. CSS keywords are case-insensitive, so entries
// are matched with `equalsLowercase` rather than looked up in a case-sensitive
// map.
constexpr std::pair<std::string_view, CursorType> kCursorKeywords[] = {
    {"auto", CursorType::Auto},
    {"default", CursorType::Default},
    {"none", CursorType::None},
    {"context-menu", CursorType::ContextMenu},
    {"help", CursorType::Help},
    {"pointer", CursorType::Pointer},
    {"progress", CursorType::Progress},
    {"wait", CursorType::Wait},
    {"cell", CursorType::Cell},
    {"crosshair", CursorType::Crosshair},
    {"text", CursorType::Text},
    {"vertical-text", CursorType::VerticalText},
    {"alias", CursorType::Alias},
    {"copy", CursorType::Copy},
    {"move", CursorType::Move},
    {"no-drop", CursorType::NoDrop},
    {"not-allowed", CursorType::NotAllowed},
    {"grab", CursorType::Grab},
    {"grabbing", CursorType::Grabbing},
    {"e-resize", CursorType::EResize},
    {"n-resize", CursorType::NResize},
    {"ne-resize", CursorType::NEResize},
    {"nw-resize", CursorType::NWResize},
    {"s-resize", CursorType::SResize},
    {"se-resize", CursorType::SEResize},
    {"sw-resize", CursorType::SWResize},
    {"w-resize", CursorType::WResize},
    {"ew-resize", CursorType::EWResize},
    {"ns-resize", CursorType::NSResize},
    {"nesw-resize", CursorType::NESWResize},
    {"nwse-resize", CursorType::NWSEResize},
    {"col-resize", CursorType::ColResize},
    {"row-resize", CursorType::RowResize},
    {"all-scroll", CursorType::AllScroll},
    {"zoom-in", CursorType::ZoomIn},
    {"zoom-out", CursorType::ZoomOut},
};

ParseResult<CursorType> ParseCursorType(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kCursorKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid cursor value";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

ParseResult<Cursor> ParseCursor(std::span<const css::ComponentValue> components) {
  Cursor cursor;
  std::span<const css::ComponentValue> remaining = components;
  SkipWhitespace(remaining);

  while (!remaining.empty()) {
    const std::optional<RcString> url = ParseUrlComponent(remaining.front());
    if (!url) {
      break;
    }
    remaining = remaining.subspan(1);
    SkipWhitespace(remaining);

    std::optional<Vector2d> hotspot;
    if (!remaining.empty()) {
      if (const auto* x = remaining.front().tryGetToken<css::Token::Number>()) {
        remaining = remaining.subspan(1);
        SkipWhitespace(remaining);
        if (remaining.empty()) {
          ParseDiagnostic err;
          err.reason = "Cursor hotspot requires two numbers";
          return err;
        }
        const auto* y = remaining.front().tryGetToken<css::Token::Number>();
        if (!y) {
          ParseDiagnostic err;
          err.reason = "Cursor hotspot requires two numbers";
          err.range.start = remaining.front().sourceOffset();
          return err;
        }
        hotspot = Vector2d(x->value, y->value);
        remaining = remaining.subspan(1);
        SkipWhitespace(remaining);
      }
    }

    if (remaining.empty() || !remaining.front().isToken<css::Token::Comma>()) {
      ParseDiagnostic err;
      err.reason = "Cursor image must be followed by a comma and fallback keyword";
      err.range.start =
          remaining.empty() ? components.back().sourceOffset() : remaining.front().sourceOffset();
      return err;
    }
    remaining = remaining.subspan(1);
    cursor.images.push_back(CursorImage{*url, hotspot});
    SkipWhitespace(remaining);
  }

  while (!remaining.empty() && remaining.back().isToken<css::Token::Whitespace>()) {
    remaining = remaining.first(remaining.size() - 1);
  }
  ParseResult<CursorType> fallback = ParseCursorType(remaining);
  if (fallback.hasError()) {
    return std::move(fallback.error());
  }
  cursor.fallback = fallback.result();
  return cursor;
}

constexpr std::pair<std::string_view, VectorEffect> kVectorEffectKeywords[] = {
    {"none", VectorEffect::None},
    {"non-scaling-stroke", VectorEffect::NonScalingStroke},
    {"non-scaling-size", VectorEffect::NonScalingSize},
    {"non-rotation", VectorEffect::NonRotation},
    {"fixed-position", VectorEffect::FixedPosition},
};

ParseResult<VectorEffect> ParseVectorEffect(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kVectorEffectKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid vector-effect";
  err.range.start = !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
  return err;
}

constexpr double kMediumFontSize = 12.0;
struct FontSizeKeyword {
  double value;
  Lengthd::Unit unit;
};

constexpr std::pair<std::string_view, FontSizeKeyword> kFontSizeKeywords[] = {
    {"larger", {120, Lengthd::Unit::Percent}},
    {"smaller", {100.0 / 1.2, Lengthd::Unit::Percent}},
    {"xx-small", {kMediumFontSize * 3.0 / 5.0, Lengthd::Unit::Px}},
    {"x-small", {kMediumFontSize * 3.0 / 4.0, Lengthd::Unit::Px}},
    {"small", {kMediumFontSize * 8.0 / 9.0, Lengthd::Unit::Px}},
    {"medium", {kMediumFontSize, Lengthd::Unit::Px}},
    {"large", {kMediumFontSize * 6.0 / 5.0, Lengthd::Unit::Px}},
    {"x-large", {kMediumFontSize * 3.0 / 2.0, Lengthd::Unit::Px}},
    {"xx-large", {kMediumFontSize * 2.0, Lengthd::Unit::Px}},
};

ParseResult<Lengthd> ParseFontSizeValue(std::span<const css::ComponentValue> components,
                                        bool allowUserUnits) {
  if (const auto keyword = ParseKeyword(components, kFontSizeKeywords)) {
    return Lengthd(keyword->value, keyword->unit);
  }
  auto result = parser::ParseLengthPercentage(components, allowUserUnits, /*allowPercentage=*/true,
                                              /*minClamp=*/0.0);
  if (!result.hasError() && !result.result().hasMathExpr() &&
      (!std::isfinite(result.result().value) || result.result().value < 0)) {
    ParseDiagnostic error;
    error.reason = "Invalid font size";
    return error;
  }
  return result;
}

constexpr std::pair<std::string_view, LineHeight::Kind> kLineHeightKeywords[] = {
    {"normal", LineHeight::Kind::Normal},
};

ParseResult<LineHeight> ParseLineHeightMath(const css::ComponentValue& component) {
  auto asLength = css::parser::ParseMathLength(component, /*allowPercentage=*/true,
                                               /*allowNumber=*/false, /*minClamp=*/0.0);
  if (!asLength.hasError()) {
    return LineHeight::Length(std::move(asLength.result()));
  }
  auto asNumber = css::parser::ParseMathNumber(component, /*minClamp=*/0.0);
  if (!asNumber.hasError()) {
    return LineHeight::Number(std::move(asNumber.result()));
  }
  return std::move(asLength.error());
}

ParseResult<LineHeight> ParseLineHeightComponent(const css::ComponentValue& component) {
  if (const auto* ident = component.tryGetToken<css::Token::Ident>()) {
    if (ident->value.equalsLowercase("normal")) {
      return LineHeight::Normal();
    }
    return ParseDiagnostic::Error("Invalid line-height keyword", component.sourceOffset());
  }
  if (css::parser::IsMathFunction(component)) {
    return ParseLineHeightMath(component);
  }
  if (const auto* number = component.tryGetToken<css::Token::Number>()) {
    if (std::isfinite(number->value) && number->value >= 0.0) {
      return LineHeight::Number(number->value);
    }
    return ParseDiagnostic::Error("Negative line-height not allowed", component.sourceOffset());
  }
  // Never allow bare user units in line-height: bare numbers are always multipliers above.
  auto length = parser::ParseLengthPercentage(component, /*allowUserUnits=*/false,
                                              /*allowPercentage=*/true, /*minClamp=*/0.0);
  if (!length.hasError() &&
      (length.result().hasMathExpr() ||
       (std::isfinite(length.result().value) && length.result().value >= 0.0))) {
    return LineHeight::Length(std::move(length.result()));
  }
  return ParseDiagnostic::Error("Invalid line-height value", component.sourceOffset());
}

ParseResult<LineHeight> ParseLineHeight(std::span<const css::ComponentValue> components) {
  if (components.size() != 1) {
    ParseDiagnostic err;
    err.reason = "Invalid line-height value";
    err.range.start =
        !components.empty() ? components.front().sourceOffset() : FileOffset::Offset(0);
    return err;
  }
  return ParseLineHeightComponent(components.front());
}

// Relative weights use sentinels that the cascade resolves against the inherited value.
constexpr std::pair<std::string_view, int> kFontWeightKeywords[] = {
    {"normal", 400},
    {"bold", 700},
    {"bolder", PropertyRegistry::kFontWeightBolder},
    {"lighter", PropertyRegistry::kFontWeightLighter},
};

ParseResult<int> ParseFontWeight(std::span<const css::ComponentValue> components) {
  if (const auto keyword = ParseKeyword(components, kFontWeightKeywords)) {
    return *keyword;
  }
  if (components.size() == 1) {
    if (css::parser::IsMathFunction(components.front())) {
      auto parsed = css::parser::ParseMathNumber(components.front(), /*minClamp=*/1.0,
                                                 /*maxClamp=*/1000.0);
      if (!parsed.hasError() && parsed.result().isConstant()) {
        return static_cast<int>(std::round(parsed.result().constantValue));
      }
    } else if (const auto* num = components.front().tryGetToken<css::Token::Number>()) {
      if (num->value >= 1 && num->value <= 1000) {
        return static_cast<int>(num->value);
      }
    }
  }
  ParseDiagnostic err;
  err.reason = "Invalid font-weight value";
  return err;
}

constexpr std::pair<std::string_view, FontStyle> kFontStyleKeywords[] = {
    {"normal", FontStyle::Normal},
    {"italic", FontStyle::Italic},
    {"oblique", FontStyle::Oblique},
};

ParseResult<FontStyle> ParseFontStyle(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kFontStyleKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid font-style value";
  return err;
}

constexpr std::pair<std::string_view, int> kFontStretchKeywords[] = {
    // Relative SVG 1.1 keywords retain sentinel values until inheritance resolves them.
    {"normal", static_cast<int>(FontStretch::Normal)},
    {"ultra-condensed", static_cast<int>(FontStretch::UltraCondensed)},
    {"extra-condensed", static_cast<int>(FontStretch::ExtraCondensed)},
    {"condensed", static_cast<int>(FontStretch::Condensed)},
    {"semi-condensed", static_cast<int>(FontStretch::SemiCondensed)},
    {"semi-expanded", static_cast<int>(FontStretch::SemiExpanded)},
    {"expanded", static_cast<int>(FontStretch::Expanded)},
    {"extra-expanded", static_cast<int>(FontStretch::ExtraExpanded)},
    {"ultra-expanded", static_cast<int>(FontStretch::UltraExpanded)},
    {"narrower", PropertyRegistry::kFontStretchNarrower},
    {"wider", PropertyRegistry::kFontStretchWider},
};

ParseResult<int> ParseFontStretch(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kFontStretchKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid font-stretch value";
  return err;
}

ParseDiagnostic FontParseError(std::span<const css::ComponentValue> components,
                               std::string_view reason);

std::optional<uint32_t> ParseVariationTag(const css::ComponentValue& component) {
  const auto* string = component.tryGetToken<css::Token::String>();
  if (!string || string->value.size() != 4) {
    return std::nullopt;
  }
  uint32_t tag = 0;
  for (const unsigned char byte : std::string_view(string->value)) {
    if (byte < 0x20 || byte > 0x7e) {
      return std::nullopt;
    }
    tag = (tag << 8) | byte;
  }
  return tag;
}

std::optional<double> ParseVariationValue(const css::ComponentValue& component) {
  if (const auto* number = component.tryGetToken<css::Token::Number>()) {
    return std::isfinite(number->value) ? std::optional(number->value) : std::nullopt;
  }
  if (css::parser::IsMathFunction(component)) {
    auto parsed = css::parser::ParseMathNumber(component);
    if (!parsed.hasError() && parsed.result().isConstant()) {
      const double value = parsed.result().constantValue;
      // CSS Values 4 turns a top-level NaN into zero and clamps an infinity to the largest
      // supported number. The font's axis range clamps it again.
      constexpr double kLargest = std::numeric_limits<float>::max();
      return std::isnan(value) ? 0.0 : std::clamp(value, -kLargest, kLargest);
    }
  }
  return std::nullopt;
}

ParseResult<FontVariationAxis> ConsumeVariationAxis(
    std::span<const css::ComponentValue>& components) {
  SkipWhitespace(components);
  if (components.empty()) {
    return FontParseError(components, "Missing font variation axis");
  }
  const auto tag = ParseVariationTag(components.front());
  components = components.subspan(1);
  // A string token ends at its closing quote, so the number needs no whitespace before it.
  SkipWhitespace(components);
  if (!tag || components.empty()) {
    return FontParseError(components, "Invalid font variation axis");
  }
  const auto value = ParseVariationValue(components.front());
  components = components.subspan(1);
  if (!value) {
    return FontParseError(components, "Invalid font variation value");
  }
  return FontVariationAxis{*tag, *value};
}

bool SetExplicitVariation(FontVariationSettings& settings, const FontVariationAxis& axis) {
  if (!settings.value(axis.tag) && settings.size() >= FontVariationSettings::kMaximumExplicitAxes) {
    return false;
  }
  return settings.set(axis.tag, axis.value);
}

ParseResult<FontVariationSettings> ParseFontVariationSettings(
    std::span<const css::ComponentValue> components) {
  if (const auto ident = parser::TryGetSingleIdent(components);
      ident && ident->equalsLowercase("normal")) {
    return FontVariationSettings{};
  }

  FontVariationSettings result;
  while (true) {
    auto axis = ConsumeVariationAxis(components);
    if (axis.hasError()) {
      return std::move(axis.error());
    }
    if (!SetExplicitVariation(result, axis.result())) {
      return FontParseError(components, "Invalid or excessive font variation settings");
    }
    SkipWhitespace(components);
    if (components.empty()) {
      return result;
    }
    if (!TrySkipToken<css::Token::Comma>(components)) {
      return FontParseError(components, "Expected comma after font variation axis");
    }
  }
}

constexpr std::pair<std::string_view, FontVariant> kFontVariantKeywords[] = {
    {"normal", FontVariant::Normal},
    {"small-caps", FontVariant::SmallCaps},
};

ParseResult<FontVariant> ParseFontVariant(std::span<const css::ComponentValue> components) {
  if (const auto value = ParseKeyword(components, kFontVariantKeywords)) {
    return *value;
  }

  ParseDiagnostic err;
  err.reason = "Invalid font-variant value";
  return err;
}

/// Reports malformed font values without changing any destination property.
ParseDiagnostic FontParseError(std::span<const css::ComponentValue> components,
                               std::string_view reason) {
  ParseDiagnostic error;
  error.reason = reason;
  error.range.start =
      components.empty() ? FileOffset::EndOfString() : components.front().sourceOffset();
  return error;
}

/// CSS-wide and reserved identifiers cannot name an unquoted font family.
bool IsReservedFontFamilyIdentifier(const RcString& value) {
  for (std::string_view keyword :
       {"inherit", "initial", "unset", "revert", "revert-layer", "default"}) {
    if (value.equalsLowercase(keyword)) {
      return true;
    }
  }
  return false;
}

/// Joins the identifier words in one unquoted family name.
ParseResult<RcString> ParseUnquotedFontFamily(std::span<const css::ComponentValue>& components) {
  std::string name;
  while (!components.empty() && components.front().isToken<css::Token::Ident>()) {
    const auto& ident = components.front().get<css::Token>().get<css::Token::Ident>().value;
    if (IsReservedFontFamilyIdentifier(ident)) {
      return FontParseError(components, "Invalid font-family identifier");
    }
    if (!name.empty()) {
      name.push_back(' ');
    }
    name.append(ident);
    components = components.subspan(1);
    SkipWhitespace(components);
  }
  if (name.empty()) {
    return FontParseError(components, "Missing font family");
  }
  return RcString(name);
}

/// Consumes one quoted, generic-function, or unquoted family name.
ParseResult<RcString> ParseFontFamilyName(std::span<const css::ComponentValue>& components) {
  RcString name;
  if (const auto* quoted = components.front().tryGetToken<css::Token::String>()) {
    name = quoted->value;
  } else if (components.front().is<css::Function>()) {
    const auto& function = components.front().get<css::Function>();
    if (!function.name.equalsLowercase("generic")) {
      return FontParseError(components, "Invalid font-family function");
    }
    auto inner = std::span(function.values);
    SkipWhitespace(inner);
    if (inner.size() != 1 || !inner.front().isToken<css::Token::Ident>()) {
      return FontParseError(components, "Invalid generic-family");
    }
    name = inner.front().get<css::Token>().get<css::Token::Ident>().value;
  } else {
    return ParseUnquotedFontFamily(components);
  }
  components = components.subspan(1);
  SkipWhitespace(components);
  return name;
}

/// Parses the common comma-separated family grammar used by longhand and shorthand.
ParseResult<SmallVector<RcString, 1>> ParseFontFamily(
    std::span<const css::ComponentValue> components) {
  SmallVector<RcString, 1> families;
  while (true) {
    SkipWhitespace(components);
    if (components.empty()) {
      return FontParseError(components, "Missing font family");
    }
    auto name = ParseFontFamilyName(components);
    if (name.hasError()) {
      return name.error();
    }
    families.emplace_back(std::move(name.result()));
    if (components.empty()) {
      return families;
    }
    if (!TrySkipToken<css::Token::Comma>(components)) {
      return FontParseError(components, "Expected comma after font family");
    }
  }
}

/// Visits all supported font shorthand subproperties, including reset-only values.
template <typename Fn>
void ForEachFontProperty(PropertyRegistry& registry, Fn&& fn) {
  fn(registry.fontFamily);
  fn(registry.fontSize);
  fn(registry.lineHeight);
  fn(registry.fontWeight);
  fn(registry.fontStyle);
  fn(registry.fontStretch);
  fn(registry.fontOpticalSizing);
  fn(registry.fontVariationSettings);
  fn(registry.fontVariant);
  fn(registry.fontKerning);
  fn(registry.fontSizeAdjust);
}

/// Parsed values are held separately until the complete shorthand is valid.
struct FontShorthandValues {
  FontStyle style = FontStyle::Normal;
  FontVariant variant = FontVariant::Normal;
  int weight = 400;
  int stretch = static_cast<int>(FontStretch::Normal);
  Lengthd size;
  LineHeight lineHeight = LineHeight::Normal();
  SmallVector<RcString, 1> families;
};

/// Parses the mandatory size/family suffix, sharing the longhand value parsers.
ParseResult<FontShorthandValues> ParseFontShorthandSuffix(
    std::span<const css::ComponentValue> components, const FontShorthandValues& prefix,
    bool allowUserUnits) {
  if (components.empty()) {
    return FontParseError(components, "Missing font size");
  }
  auto size = ParseFontSizeValue(components.first(1), allowUserUnits);
  if (size.hasError()) {
    return size.error();
  }
  components = components.subspan(1);
  SkipWhitespace(components);
  LineHeight lineHeight = LineHeight::Normal();
  if (!components.empty() && components.front().isToken<css::Token::Delim>() &&
      components.front().get<css::Token>().get<css::Token::Delim>().value == '/') {
    components = components.subspan(1);
    SkipWhitespace(components);
    if (components.empty()) {
      return FontParseError(components, "Invalid line-height in font shorthand");
    }
    auto parsedLineHeight = ParseLineHeightComponent(components.front());
    if (parsedLineHeight.hasError()) {
      return FontParseError(components, "Invalid line-height in font shorthand");
    }
    lineHeight = std::move(parsedLineHeight.result());
    components = components.subspan(1);
    SkipWhitespace(components);
  }
  auto families = ParseFontFamily(components);
  if (families.hasError()) {
    return families.error();
  }
  FontShorthandValues result = prefix;
  result.size = size.result();
  result.lineHeight = std::move(lineHeight);
  result.families = std::move(families.result());
  return result;
}

/// Accepts a prefix component only once, preserving the longhand parser's value.
template <typename T>
bool TryFontPrefixValue(const ParseResult<T>& parsed, bool& seen, T& destination) {
  if (parsed.hasError() || seen) {
    return false;
  }
  destination = parsed.result();
  seen = true;
  return true;
}

/// Relative stretch keywords remain longhand-only.
bool IsAbsoluteFontStretch(const ParseResult<int>& stretch) {
  return !stretch.hasError() && stretch.result() >= static_cast<int>(FontStretch::UltraCondensed) &&
         stretch.result() <= static_cast<int>(FontStretch::UltraExpanded);
}

/// Tracks assigned optional components while candidate suffixes remain transactional.
struct FontShorthandPrefix {
  FontShorthandValues values;
  bool sawStyle = false;
  bool sawVariant = false;
  bool sawWeight = false;
  bool sawStretch = false;

  bool consume(std::span<const css::ComponentValue> current) {
    const auto* ident = current.front().tryGetToken<css::Token::Ident>();
    if (ident && ident->value.equalsLowercase("normal")) {
      return true;
    }
    const auto style = ParseFontStyle(current);
    const auto variant = ParseFontVariant(current);
    const auto weight = ParseFontWeight(current);
    const auto stretch = ParseFontStretch(current);
    return TryFontPrefixValue(style, sawStyle, values.style) ||
           TryFontPrefixValue(variant, sawVariant, values.variant) ||
           TryFontPrefixValue(weight, sawWeight, values.weight) ||
           (IsAbsoluteFontStretch(stretch) &&
            TryFontPrefixValue(stretch, sawStretch, values.stretch));
  }
};

/// Tries at most five suffix positions, preferring a complete optional-prefix parse over an
/// ambiguous bare-number size. Both CSS declarations and presentation attributes allow user units.
ParseResult<FontShorthandValues> ParseFontShorthandValues(
    std::span<const css::ComponentValue> components, bool allowUserUnits) {
  FontShorthandPrefix prefix;
  std::optional<FontShorthandValues> candidate;
  size_t optionalCount = 0;
  SkipWhitespace(components);
  while (!components.empty()) {
    auto suffix = ParseFontShorthandSuffix(components, prefix.values, allowUserUnits);
    if (!suffix.hasError()) {
      candidate = std::move(suffix.result());
    }
    if (optionalCount++ == 4) {
      break;
    }
    if (!prefix.consume(components.first(1))) {
      break;
    }
    components = components.subspan(1);
    SkipWhitespace(components);
  }
  if (candidate) {
    return std::move(*candidate);
  }
  return FontParseError(components, "Invalid or incomplete font shorthand");
}

/// Expands a valid font shorthand while respecting each longhand's cascade priority.
std::optional<ParseDiagnostic> ParseFontShorthand(PropertyRegistry& registry,
                                                  const parser::PropertyParseFnParams& params) {
  PropertyRegistry parsed;
  if (params.explicitState != PropertyState::NotSet) {
    ForEachFontProperty(
        parsed, [&](auto& property) { property.set(params.explicitState, params.specificity); });
  } else {
    auto result = ParseFontShorthandValues(params.components(), params.allowUserUnits());
    if (result.hasError()) {
      return result.error();
    }
    auto& values = result.result();
    ForEachFontProperty(parsed, [&](auto& property) {
      property.set(PropertyState::ExplicitInitial, params.specificity);
    });
    parsed.fontStyle.set(values.style, params.specificity);
    parsed.fontVariant.set(values.variant, params.specificity);
    parsed.fontWeight.set(values.weight, params.specificity);
    parsed.fontStretch.set(values.stretch, params.specificity);
    parsed.fontSize.set(values.size, params.specificity);
    parsed.lineHeight.set(std::move(values.lineHeight), params.specificity);
    parsed.fontFamily.set(std::move(values.families), params.specificity);
  }
  const auto apply = [&](auto& destination, const auto& source) {
    if (!destination.isSpecified() || params.specificity >= destination.specificity) {
      destination = source;
    }
  };
  apply(registry.fontStyle, parsed.fontStyle);
  apply(registry.fontVariant, parsed.fontVariant);
  apply(registry.fontWeight, parsed.fontWeight);
  apply(registry.fontStretch, parsed.fontStretch);
  apply(registry.fontOpticalSizing, parsed.fontOpticalSizing);
  apply(registry.fontVariationSettings, parsed.fontVariationSettings);
  apply(registry.fontSize, parsed.fontSize);
  apply(registry.lineHeight, parsed.lineHeight);
  apply(registry.fontFamily, parsed.fontFamily);
  apply(registry.fontKerning, parsed.fontKerning);
  apply(registry.fontSizeAdjust, parsed.fontSizeAdjust);
  return std::nullopt;
}

// List of valid presentation attributes from
// https://www.w3.org/TR/SVG2/styling.html#PresentationAttributes
constexpr std::pair<std::string_view, bool> kValidPresentationAttributeEntries[] = {
    {"cx", true},
    {"cy", true},
    {"height", true},
    {"width", true},
    {"x", true},
    {"y", true},
    {"r", true},
    {"rx", true},
    {"ry", true},
    {"d", true},
    {"fill", true},
    {"transform", true},
    {"transform-box", true},
    {"transform-origin", true},
    {"alignment-baseline", true},
    {"baseline-shift", true},
    {"clip-path", true},
    {"clip-rule", true},
    {"color", true},
    {"color-interpolation", true},
    {"color-interpolation-filters", true},
    {"color-rendering", true},
    {"cursor", true},
    {"direction", true},
    {"display", true},
    {"dominant-baseline", true},
    {"fill-opacity", true},
    {"fill-rule", true},
    {"filter", true},
    {"flood-color", true},
    {"flood-opacity", true},
    {"font-family", true},
    {"font-size", true},
    {"font-size-adjust", true},
    {"font-stretch", true},
    {"font-style", true},
    {"font-variant", true},
    {"font-weight", true},
    {"glyph-orientation-horizontal", true},
    {"glyph-orientation-vertical", true},
    {"image-rendering", true},
    {"inline-size", true},
    {"letter-spacing", true},
    {"lighting-color", true},
    {"marker-end", true},
    {"marker-mid", true},
    {"marker-start", true},
    {"mask", true},
    {"mask-type", true},
    {"opacity", true},
    {"overflow", true},
    {"paint-order", true},
    {"pointer-events", true},
    {"shape-rendering", true},
    {"stop-color", true},
    {"stop-opacity", true},
    {"stroke", true},
    {"stroke-dasharray", true},
    {"stroke-dashoffset", true},
    {"stroke-linecap", true},
    {"stroke-linejoin", true},
    {"stroke-miterlimit", true},
    {"stroke-opacity", true},
    {"stroke-width", true},
    {"text-anchor", true},
    {"text-decoration", true},
    {"text-orientation", true},
    {"text-overflow", true},
    {"text-rendering", true},
    {"unicode-bidi", true},
    {"vector-effect", true},  // Parsed into registry.vectorEffect; non-scaling-stroke is honored
                              // in stroke rendering (see toStrokeParams in RendererDriver.cc).
    {"visibility", true},
    {"white-space", true},
    {"word-spacing", true},
    {"writing-mode", true},
};

DONNER_CONSTEXPR_MAP auto kValidPresentationAttributes =
    makeCompileTimeMap(std::to_array(kValidPresentationAttributeEntries));

constexpr std::pair<std::string_view, FontSynthesisSmallCaps> kFontSynthesisSmallCapsKeywords[] = {
    {"auto", FontSynthesisSmallCaps::Auto},
    {"none", FontSynthesisSmallCaps::None},
};

constexpr std::pair<std::string_view, FontSynthesisStyle> kFontSynthesisStyleKeywords[] = {
    {"auto", FontSynthesisStyle::Auto},
    {"oblique-only", FontSynthesisStyle::ObliqueOnly},
    {"none", FontSynthesisStyle::None},
};

constexpr std::pair<std::string_view, FontKerning> kFontKerningKeywords[] = {
    {"auto", FontKerning::Auto},
    {"normal", FontKerning::Normal},
    {"none", FontKerning::None},
};

constexpr std::pair<std::string_view, bool> kFontVariationKeywords[] = {
    {"normal", true},
};

constexpr std::pair<std::string_view, bool> kFontOpticalSizingKeywords[] = {
    {"auto", true},
    {"none", false},
};

ParseResult<bool> ParseFontOpticalSizing(const parser::PropertyParseFnParams& params) {
  const auto components = params.components();
  if (const auto value = ParseKeyword(components, kFontOpticalSizingKeywords)) {
    return *value;
  }
  ParseDiagnostic error;
  error.reason = "Expected auto or none for font-optical-sizing";
  error.range.start =
      components.empty() ? FileOffset::Offset(0) : components.front().sourceOffset();
  return error;
}

constexpr std::pair<std::string_view, TextTransform> kTextTransformKeywords[] = {
    {"none", TextTransform::None},
    {"full-width", TextTransform::FullWidth},
};

constexpr std::pair<std::string_view, WhiteSpace> kWhiteSpaceKeywords[] = {
    {"normal", WhiteSpace::Normal},
    {"pre", WhiteSpace::Pre},
    {"nowrap", WhiteSpace::Nowrap},
    {"pre-wrap", WhiteSpace::PreWrap},
    {"break-spaces", WhiteSpace::BreakSpaces},
    {"pre-line", WhiteSpace::PreLine},
};

constexpr std::pair<std::string_view, OverflowWrap> kOverflowWrapKeywords[] = {
    {"normal", OverflowWrap::Normal},
    {"break-word", OverflowWrap::BreakWord},
    {"anywhere", OverflowWrap::Anywhere},
};

std::optional<ParseDiagnostic> ParseOverflowWrap(PropertyRegistry& registry,
                                                 const parser::PropertyParseFnParams& params) {
  return Parse(
      params,
      [](const parser::PropertyParseFnParams& value) -> ParseResult<OverflowWrap> {
        if (const auto keyword = ParseKeyword(value.components(), kOverflowWrapKeywords)) {
          return *keyword;
        }
        ParseDiagnostic error;
        error.reason = "Invalid overflow-wrap value";
        return error;
      },
      &registry.overflowWrap);
}

using PropertyParseFn = std::optional<ParseDiagnostic> (*)(
    PropertyRegistry& registry, const parser::PropertyParseFnParams& params);

DONNER_CONSTEXPR_MAP auto kProperties =
    makeCompileTimeMap(
        std::to_array<std::pair<std::string_view, PropertyParseFn>>(
            {
                {"color",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   auto maybeError = Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return css::parser::ColorParser::Parse(params.components());
                       },
                       &registry.color);
                   if (maybeError.has_value()) {
                     return maybeError;
                   }

                   // From https://www.w3.org/TR/css-color-3/#currentcolor:
                   // If the 'currentColor' keyword is set on the 'color' property itself, it is
                   // treated as `color: inherit`.
                   if (registry.color.isSpecified() &&
                       registry.color.get().value().isCurrentColor()) {
                     registry.color.set(PropertyState::Inherit, registry.color.specificity);
                   }

                   return maybeError;
                 }},  //
                {"background-color",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value) {
                         return css::parser::ColorParser::Parse(value.components());
                       },
                       &registry.backgroundColor);
                 }},  //
                {"font-family",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFontFamily(params.components());
                       },
                       &registry.fontFamily);
                 }},                           //
                {"font", ParseFontShorthand},  //
                {"font-size",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFontSizeValue(params.components(), params.allowUserUnits());
                       },
                       &registry.fontSize);
                 }},  //
                {"line-height",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseLineHeight(params.components());
                       },
                       &registry.lineHeight);
                 }},  //
                {"font-weight",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFontWeight(params.components());
                       },
                       &registry.fontWeight);
                 }},
                {"font-style",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFontStyle(params.components());
                       },
                       &registry.fontStyle);
                 }},
                {"font-stretch",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFontStretch(params.components());
                       },
                       &registry.fontStretch);
                 }},
                {"font-variation-settings",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFontVariationSettings(params.components());
                       },
                       &registry.fontVariationSettings);
                 }},
                {"font-optical-sizing",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(params, ParseFontOpticalSizing, &registry.fontOpticalSizing);
                 }},
                {"font-variant",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFontVariant(params.components());
                       },
                       &registry.fontVariant);
                 }},
                {"font-synthesis-small-caps",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value)
                           -> ParseResult<FontSynthesisSmallCaps> {
                         if (const auto keyword = ParseKeyword(value.components(),
                                                               kFontSynthesisSmallCapsKeywords)) {
                           return *keyword;
                         }
                         ParseDiagnostic error;
                         error.reason = "Invalid font-synthesis-small-caps value";
                         return error;
                       },
                       &registry.fontSynthesisSmallCaps);
                 }},
                {"font-synthesis-style",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value)
                           -> ParseResult<FontSynthesisStyle> {
                         if (const auto keyword =
                                 ParseKeyword(value.components(), kFontSynthesisStyleKeywords)) {
                           return *keyword;
                         }
                         ParseDiagnostic error;
                         error.reason = "Invalid font-synthesis-style value";
                         return error;
                       },
                       &registry.fontSynthesisStyle);
                 }},
                {"font-kerning",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) -> ParseResult<FontKerning> {
                         if (const auto keyword =
                                 ParseKeyword(params.components(), kFontKerningKeywords)) {
                           return *keyword;
                         }
                         ParseDiagnostic error;
                         error.reason = "Invalid font-kerning value";
                         return error;
                       },
                       &registry.fontKerning);
                 }},  //
                {"font-size-adjust",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params)
                           -> ParseResult<std::optional<double>> {
                         const auto& components = params.components();
                         if (components.size() == 1) {
                           if (const auto* ident =
                                   components.front().tryGetToken<css::Token::Ident>();
                               ident && ident->value.equalsLowercase("none")) {
                             return std::optional<double>();
                           }
                           if (css::parser::IsMathFunction(components.front())) {
                             auto parsed =
                                 css::parser::ParseMathNumber(components.front(), /*minClamp=*/0.0);
                             if (!parsed.hasError() && parsed.result().isConstant()) {
                               return std::optional<double>(parsed.result().constantValue);
                             }
                           } else if (const auto* number =
                                          components.front().tryGetToken<css::Token::Number>();
                                      number && std::isfinite(number->value) &&
                                      number->value >= 0.0) {
                             return std::optional<double>(number->value);
                           }
                         }
                         ParseDiagnostic error;
                         error.reason = "Invalid font-size-adjust value";
                         return error;
                       },
                       &registry.fontSizeAdjust);
                 }},  //
                {"overflow-wrap", ParseOverflowWrap},
                {"word-wrap", ParseOverflowWrap},
                {"text-transform",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value)
                           -> ParseResult<TextTransform> {
                         if (const auto keyword =
                                 ParseKeyword(value.components(), kTextTransformKeywords)) {
                           return *keyword;
                         }
                         ParseDiagnostic error;
                         error.reason =
                             "Unsupported text-transform; supported values: none, full-width";
                         return error;
                       },
                       &registry.textTransform);
                 }},
                {"white-space",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value) -> ParseResult<WhiteSpace> {
                         if (const auto keyword =
                                 ParseKeyword(value.components(), kWhiteSpaceKeywords)) {
                           return *keyword;
                         }
                         ParseDiagnostic error;
                         error.reason = "Invalid white-space value";
                         return error;
                       },
                       &registry.whiteSpace);
                 }},
                {"direction",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseDirection(params.components());
                       },
                       &registry.direction);
                 }},  //
                {"unicode-bidi",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseUnicodeBidi(params.components());
                       },
                       &registry.unicodeBidi);
                 }},  //
                {"text-anchor",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseTextAnchor(params.components());
                       },
                       &registry.textAnchor);
                 }},  //
                {"text-decoration", ApplyTextDecoration},
                {"text-decoration-line",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value) {
                         return ParseDecorationLine(value.components());
                       },
                       &registry.textDecoration);
                 }},
                {"text-decoration-style",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value) {
                         return ParseDecorationStyle(value.components());
                       },
                       &registry.textDecorationStyle);
                 }},
                {"text-decoration-color",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value) {
                         return css::parser::ColorParser::Parse(value.components());
                       },
                       &registry.textDecorationColor);
                 }},
                {"text-decoration-thickness",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value) {
                         return ParseDecorationThickness(value.components(),
                                                         value.allowUserUnits());
                       },
                       &registry.textDecorationThickness);
                 }},
                {"dominant-baseline",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseDominantBaseline(params.components());
                       },
                       &registry.dominantBaseline);
                 }},  //
                {"letter-spacing",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseSpacingValue(params.components(), params.allowUserUnits());
                       },
                       &registry.letterSpacing);
                 }},  //
                {"word-spacing",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseSpacingValue(params.components(), params.allowUserUnits());
                       },
                       &registry.wordSpacing);
                 }},  //
                {"baseline-shift",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseBaselineShift(params.components(), params.allowUserUnits());
                       },
                       &registry.baselineShift);
                 }},  //
                {"alignment-baseline",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseAlignmentBaseline(params.components());
                       },
                       &registry.alignmentBaseline);
                 }},  //
                {"writing-mode",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseWritingMode(params.components());
                       },
                       &registry.writingMode);
                 }},  //
                {"text-orientation",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseTextOrientation(params.components());
                       },
                       &registry.textOrientation);
                 }},  //
                {"glyph-orientation-vertical",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseGlyphOrientationVertical(params.components());
                       },
                       &registry.textOrientation);
                 }},  //
                {"inline-size",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseInlineSize(params.components(), params.allowUserUnits());
                       },
                       &registry.inlineSize);
                 }},  //
                {"text-indent",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& value) {
                         return ParseTextIndent(value.components());
                       },
                       &registry.textIndent);
                 }},  //
                {"isolation",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseIsolation(params.components());
                       },
                       &registry.isolation);
                 }},  //
                {"mix-blend-mode",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMixBlendMode(params.components());
                       },
                       &registry.mixBlendMode);
                 }},  //
                {"image-rendering",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseImageRendering(params.components());
                       },
                       &registry.imageRendering);
                 }},  //
                {"paint-order",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParsePaintOrder(params.components());
                       },
                       &registry.paintOrder);
                 }},  //
                {"display",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseDisplay(params.components());
                       },
                       &registry.display);
                 }},  //
                {"opacity",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return parser::ParseAlphaValue(params.components());
                       },
                       &registry.opacity);
                 }},  //
                {"visibility",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseVisibility(params.components());
                       },
                       &registry.visibility);
                 }},  //
                {"overflow",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseOverflow(params.components());
                       },
                       &registry.overflow);
                 }},  //
                {"transform-box",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseTransformBox(params.components());
                       },
                       &registry.transformBox);
                 }},  //
                {"transform-origin",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseTransformOrigin(params.components());
                       },
                       &registry.transformOrigin);
                 }},  //
                {"fill",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParsePaintServer(params);
                       },
                       &registry.fill);
                 }},  //
                {"fill-rule",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFillRule(params.components());
                       },
                       &registry.fillRule);
                 }},  //
                {"fill-opacity",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return parser::ParseAlphaValue(params.components());
                       },
                       &registry.fillOpacity);
                 }},  //
                {"stroke",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParsePaintServer(params);
                       },
                       &registry.stroke);
                 }},  //
                {"stroke-opacity",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return parser::ParseAlphaValue(params.components());
                       },
                       &registry.strokeOpacity);
                 }},  //
                {"stroke-width",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseStrokeWidth(params.components(), params.allowUserUnits());
                       },
                       &registry.strokeWidth);
                 }},  //
                {"stroke-linecap",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseStrokeLinecap(params.components());
                       },
                       &registry.strokeLinecap);
                 }},  //
                {"stroke-linejoin",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseStrokeLinejoin(params.components());
                       },
                       &registry.strokeLinejoin);
                 }},  //
                {"stroke-miterlimit",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseStrokeMiterlimit(params.components());
                       },
                       &registry.strokeMiterlimit);
                 }},  //
                {"stroke-dasharray",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseStrokeDasharray(params.components());
                       },
                       &registry.strokeDasharray);
                 }},  //
                {"stroke-dashoffset",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return parser::ParseLengthPercentage(params.components(),
                                                              params.allowUserUnits());
                       },
                       &registry.strokeDashoffset);
                 }},  //
                {"path-length",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParsePathLength(params.components());
                       },
                       &registry.pathLength);
                 }},  //
                {"vector-effect",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseVectorEffect(params.components());
                       },
                       &registry.vectorEffect);
                 }},  //
                {"clip-path",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseClipPathValue(params);
                       },
                       &registry.clipPath);
                 }},  //
                {"clip-rule",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseClipRule(params.components());
                       },
                       &registry.clipRule);
                 }},  //
                {"mask",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return ApplyMaskShorthand(registry, params);
                 }},  //
                {"mask-image",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskImageList(params.components());
                       },
                       &registry.maskImage);
                 }},  //
                {"mask-mode",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskModeList(params.components());
                       },
                       &registry.maskMode);
                 }},  //
                {"mask-repeat",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskRepeatList(params.components());
                       },
                       &registry.maskRepeat);
                 }},  //
                {"mask-position",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskPositionList(params.components());
                       },
                       &registry.maskPosition);
                 }},  //
                {"mask-clip",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskClipList(params.components());
                       },
                       &registry.maskClip);
                 }},  //
                {"mask-origin",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskOriginList(params.components());
                       },
                       &registry.maskOrigin);
                 }},  //
                {"mask-size",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskSizeList(params.components());
                       },
                       &registry.maskSize);
                 }},  //
                {"mask-composite",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskCompositeList(params.components());
                       },
                       &registry.maskComposite);
                 }},  //
                {"mask-type",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseMaskType(params.components());
                       },
                       &registry.maskType);
                 }},  //
                {"color-interpolation",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseColorInterpolation(params.components());
                       },
                       &registry.colorInterpolation);
                 }},
                {"color-interpolation-filters",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseColorInterpolationFilters(params.components());
                       },
                       &registry.colorInterpolationFilters);
                 }},  //
                {"filter",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseFilter(params.components(), params.allowUserUnits());
                       },
                       &registry.filter);
                 }},  //
                {"pointer-events",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParsePointerEvents(params.components());
                       },
                       &registry.pointerEvents);
                 }},  //
                {"cursor",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseCursor(params.components());
                       },
                       &registry.cursor);
                 }},  //
                {"marker-start",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseReferenceOrNone("marker-start", params.components());
                       },
                       &registry.markerStart);
                 }},  //
                {"marker-mid",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseReferenceOrNone("marker-mid", params.components());
                       },
                       &registry.markerMid);
                 }},  //
                {"marker-end",
                 [](PropertyRegistry& registry, const parser::PropertyParseFnParams& params) {
                   return Parse(
                       params,
                       [](const parser::PropertyParseFnParams& params) {
                         return ParseReferenceOrNone("marker-end", params.components());
                       },
                       &registry.markerEnd);
                 }},                               //
                {"marker", ApplyMarkerShorthand},  //
            }));

bool NeedsDeferredLayoutResolution(const Lengthd& length) {
  if (length.hasMathExpr()) {
    return length.usesPercentage() || length.usesViewportUnit() ||
           length.mathExpr->usesFontMetricUnit();
  }
  return length.unit == Lengthd::Unit::Percent || IsViewportLengthUnit(length.unit) ||
         IsFontMetricLengthUnit(length.unit);
}

bool ResolveInsetLengthArray(std::array<Lengthd, 4>& values, const FontMetrics& metrics) {
  for (Lengthd& length : values) {
    if (length.hasMathExpr()) {
      if (NeedsDeferredLayoutResolution(length)) {
        length = Lengthd::FromMathExpr(
            length.mathExpr->bindDeclaringLengths(metrics.fontSize, metrics.rootFontSize));
        continue;
      }
      const double pixels = length.toPixels(Box2d(), metrics);
      if (!std::isfinite(pixels)) {
        return false;
      }
      length = Lengthd(pixels, Lengthd::Unit::Px);
    } else if (!NeedsDeferredLayoutResolution(length)) {
      const double pixels = length.toPixels(Box2d(), metrics);
      if (!std::isfinite(pixels)) {
        return false;
      }
      length = Lengthd(pixels, Lengthd::Unit::Px);
    }
  }
  return true;
}

}  // namespace

namespace details {

namespace {

/// Copies and moves of a whole registry on this thread.
thread_local std::uint64_t gPropertyRegistryCopies = 0;

}  // namespace

std::uint64_t PropertyRegistryCopyCount() {
  return gPropertyRegistryCopies;
}

PropertyRegistryCopyCounter::PropertyRegistryCopyCounter(
    const PropertyRegistryCopyCounter&) noexcept {
  ++gPropertyRegistryCopies;
}

PropertyRegistryCopyCounter::PropertyRegistryCopyCounter(PropertyRegistryCopyCounter&&) noexcept {
  ++gPropertyRegistryCopies;
}

PropertyRegistryCopyCounter& PropertyRegistryCopyCounter::operator=(
    const PropertyRegistryCopyCounter&) noexcept {
  ++gPropertyRegistryCopies;
  return *this;
}

PropertyRegistryCopyCounter& PropertyRegistryCopyCounter::operator=(
    PropertyRegistryCopyCounter&&) noexcept {
  ++gPropertyRegistryCopies;
  return *this;
}

}  // namespace details

PropertyRegistry::PropertyRegistry() = default;

PropertyRegistry::~PropertyRegistry() = default;

PropertyRegistry::PropertyRegistry(const PropertyRegistry&) = default;
PropertyRegistry::PropertyRegistry(PropertyRegistry&&) noexcept = default;
PropertyRegistry& PropertyRegistry::operator=(const PropertyRegistry&) = default;
PropertyRegistry& PropertyRegistry::operator=(PropertyRegistry&&) noexcept = default;

namespace {

template <typename T>
bool SamePropertyValue(const T& lhs, const T& rhs) {
  // TransformOrigin and the list-valued properties declare no equality operator of their own.
  if constexpr (std::is_same_v<T, TransformOrigin>) {
    return lhs.x == rhs.x && lhs.y == rhs.y;
  } else if constexpr (std::equality_comparable<T>) {
    return lhs == rhs;
  } else {
    return std::ranges::equal(lhs, rhs);
  }
}

template <typename T, PropertyCascade kCascade>
bool SameProperty(const Property<T, kCascade>& lhs, const Property<T, kCascade>& rhs) {
  if (lhs.state != rhs.state || lhs.specificity != rhs.specificity ||
      lhs.value.has_value() != rhs.value.has_value()) {
    return false;
  }
  return !lhs.value.has_value() || SamePropertyValue(*lhs.value, *rhs.value);
}

}  // namespace

bool PropertyRegistry::operator==(const PropertyRegistry& other) const {
  const auto lhsProperties = allProperties();
  const auto rhsProperties = other.allProperties();
  bool same = true;
  forEachProperty<0, numProperties()>([&](auto i) {
    same = same && SameProperty(std::get<i.value>(lhsProperties), std::get<i.value>(rhsProperties));
  });
  if (!same || unparsedProperties.size() != other.unparsedProperties.size()) {
    return false;
  }
  for (auto lhs = unparsedProperties.begin(), rhs = other.unparsedProperties.begin();
       lhs != unparsedProperties.end(); ++lhs, ++rhs) {
    if (lhs->first != rhs->first || lhs->second.specificity != rhs->second.specificity ||
        !(lhs->second.declaration == rhs->second.declaration)) {
      return false;
    }
  }
  for (std::size_t i = 0; i < kResourceColorCount; ++i) {
    const auto& lhs = inlineResourceColors_[i];
    const auto& rhs = other.inlineResourceColors_[i];
    if (lhs.has_value() != rhs.has_value() ||
        (lhs && (!SameProperty(lhs->base, rhs->base) || !SameProperty(lhs->value, rhs->value)))) {
      return false;
    }
  }
  const bool lhsEmpty = !inlineDeferredDiagnostics_ || inlineDeferredDiagnostics_->empty();
  const bool rhsEmpty =
      !other.inlineDeferredDiagnostics_ || other.inlineDeferredDiagnostics_->empty();
  if (lhsEmpty != rhsEmpty ||
      (!lhsEmpty && *inlineDeferredDiagnostics_ != *other.inlineDeferredDiagnostics_)) {
    return false;
  }
  return true;
}

std::span<const std::string_view> PropertyRegistry::propertyNames() {
  static const std::array<std::string_view, kProperties.kSize + 3> names = [] {
    std::array<std::string_view, kProperties.kSize + 3> result;
    result[0] = kProperties.keys()[0];
    result[1] = "flood-color";
    result[2] = "stop-color";
    result[3] = "lighting-color";
    std::copy(kProperties.keys().begin() + 1, kProperties.keys().end(), result.begin() + 4);
    return result;
  }();
  return names;
}

std::span<const std::string_view> PropertyRegistry::keywordValues(std::string_view name) {
  using Keywords = std::span<const std::string_view>;
  static constexpr auto kKeywords =
      makeCompileTimeMap(std::to_array<std::pair<std::string_view, Keywords>>({
          {"alignment-baseline", KeywordNames<kAlignmentBaselineKeywords>},
          {"clip-rule", KeywordNames<kClipRuleKeywords>},
          {"color-interpolation", KeywordNames<kColorInterpolationKeywords>},
          {"color-interpolation-filters", KeywordNames<kColorInterpolationFiltersKeywords>},
          {"cursor", KeywordNames<kCursorKeywords>},
          {"direction", KeywordNames<kDirectionKeywords>},
          {"display", KeywordNames<kDisplayKeywords>},
          {"dominant-baseline", KeywordNames<kDominantBaselineKeywords>},
          {"fill", KeywordNames<kPaintKeywords>},
          {"fill-rule", KeywordNames<kFillRuleKeywords>},
          {"font-kerning", KeywordNames<kFontKerningKeywords>},
          {"font-size", KeywordNames<kFontSizeKeywords>},
          {"font-optical-sizing", KeywordNames<kFontOpticalSizingKeywords>},
          {"font-stretch", KeywordNames<kFontStretchKeywords>},
          {"font-style", KeywordNames<kFontStyleKeywords>},
          {"font-variation-settings", KeywordNames<kFontVariationKeywords>},
          {"font-synthesis-small-caps", KeywordNames<kFontSynthesisSmallCapsKeywords>},
          {"font-synthesis-style", KeywordNames<kFontSynthesisStyleKeywords>},
          {"font-variant", KeywordNames<kFontVariantKeywords>},
          {"font-weight", KeywordNames<kFontWeightKeywords>},
          {"image-rendering", KeywordNames<kImageRenderingKeywords>},
          {"isolation", KeywordNames<kIsolationKeywords>},
          {"line-height", KeywordNames<kLineHeightKeywords>},
          {"mask-type", KeywordNames<kMaskTypeKeywords>},
          {"mix-blend-mode", KeywordNames<kMixBlendModeKeywords>},
          {"overflow", KeywordNames<kOverflowKeywords>},
          {"overflow-wrap", KeywordNames<kOverflowWrapKeywords>},
          {"pointer-events", KeywordNames<kPointerEventsKeywords>},
          {"stroke", KeywordNames<kPaintKeywords>},
          {"stroke-linecap", KeywordNames<kStrokeLinecapKeywords>},
          {"stroke-linejoin", KeywordNames<kStrokeLinejoinKeywords>},
          {"text-anchor", KeywordNames<kTextAnchorKeywords>},
          {"text-orientation", KeywordNames<kTextOrientationKeywords>},
          {"text-transform", KeywordNames<kTextTransformKeywords>},
          {"unicode-bidi", KeywordNames<kUnicodeBidiKeywords>},
          {"vector-effect", KeywordNames<kVectorEffectKeywords>},
          {"visibility", KeywordNames<kVisibilityKeywords>},
          {"white-space", KeywordNames<kWhiteSpaceKeywords>},
          {"word-wrap", KeywordNames<kOverflowWrapKeywords>},
          {"writing-mode", KeywordNames<kWritingModeKeywords>},
      }));
  if (const auto* values = kKeywords.find(name)) {
    return *values;
  }
  return {};
}

bool PropertyRegistry::isPresentationAttributeName(std::string_view name) {
  return kValidPresentationAttributes.contains(name);
}

bool PropertyRegistry::retainsDeclarationSource(std::string_view name) {
  return kValidPresentationAttributes.contains(name) && !kProperties.find(name);
}

size_t PropertyRegistry::numPropertiesSet() const {
  const auto selfProperties = allProperties();

  size_t result = 0;
  forEachProperty<0, numProperties()>([&selfProperties, &result](auto i) {
    if (std::get<i.value>(selfProperties).isSpecified()) {
      ++result;
    }
  });

  return result;
}

[[nodiscard]] PropertyRegistry PropertyRegistry::inheritFrom(const PropertyRegistry& parent,
                                                             PropertyInheritOptions options) const {
  PropertyRegistry result = *this;
  result.inherit(parent, options);
  return result;
}

namespace {

template <typename PropType>
bool InheritsSpecifiedProperty(const PropType& self, const PropType& parent) {
  return parent.isSpecified() &&
         (self.state == PropertyState::NotSet || self.state == PropertyState::Inherit ||
          self.state == PropertyState::ExplicitUnset);
}

uint16_t IncrementAncestorHops(uint16_t parentHops) {
  return parentHops < std::numeric_limits<uint16_t>::max() ? static_cast<uint16_t>(parentHops + 1)
                                                           : std::numeric_limits<uint16_t>::max();
}

}  // namespace

void PropertyRegistry::inherit(const PropertyRegistry& parent, PropertyInheritOptions options) {
  const bool inheritsClipPath = clipPath.state == PropertyState::Inherit;
  const bool inheritsLineHeight = InheritsSpecifiedProperty(lineHeight, parent.lineHeight);
  const bool inheritsTextIndent = InheritsSpecifiedProperty(textIndent, parent.textIndent);
  // Unparsed properties are not inherited and stay as they are.
  auto selfProperties = allPropertiesMutable();
  const auto parentProperties = parent.allProperties();
  forEachProperty<0, numProperties()>([&selfProperties, &parentProperties, options](auto i) {
    std::get<i.value>(selfProperties).inherit(std::get<i.value>(parentProperties), options);
  });
  if (inheritsLineHeight && lineHeight.value.has_value() &&
      (lineHeight.value->isLength() ||
       (lineHeight.value->isNumber() && !lineHeight.value->number.isConstant()))) {
    lineHeight.value->ancestorHops = IncrementAncestorHops(lineHeight.value->ancestorHops);
  }
  textIndentAncestorHops =
      inheritsTextIndent ? IncrementAncestorHops(parent.textIndentAncestorHops) : 0;
  clipPathAncestorHops = inheritsClipPath ? IncrementAncestorHops(parent.clipPathAncestorHops) : 0;
  // Inline resource-color origins only select a value before inheritance; the result has none.
  inlineResourceColors_.fill(std::nullopt);
}

namespace {

std::size_t PendingDeclarationBytes(const std::map<RcString, parser::UnparsedProperty>& entries) {
  SmallVector<const css::Declaration*, 4> charged;
  std::size_t bytes = 0;
  for (const auto& [_, entry] : entries) {
    for (const auto* source : {entry.variableSource.get(), entry.presentationVariable.get()}) {
      if (source && std::ranges::find(charged, source) == charged.end()) {
        charged.push_back(source);
        SaturatingAdd(bytes, sizeof(css::Declaration));
        AddComponentValuesBytes(bytes, source->values);
      }
    }
  }
  return bytes;
}

void AddLengthMathBytes(std::size_t& result, const Lengthd& len) {
  if (len.mathExpr) {
    SaturatingAdd(result, len.mathExpr->allocatedBytes());
  }
}

template <typename PropT>
void InspectPropertyMathBytes(std::size_t& result, const PropT& p) {
  const auto* stored = p.getStoredValue();
  if (!stored) {
    return;
  }
  using ValueType = std::decay_t<decltype(*stored)>;
  if constexpr (std::is_same_v<ValueType, Lengthd>) {
    AddLengthMathBytes(result, *stored);
  } else if constexpr (std::is_same_v<ValueType, LineHeight>) {
    if (stored->number.expr) {
      SaturatingAdd(result, stored->number.expr->allocatedBytes());
    }
    AddLengthMathBytes(result, stored->length);
  } else if constexpr (std::is_same_v<ValueType, TransformOrigin>) {
    AddLengthMathBytes(result, stored->x);
    AddLengthMathBytes(result, stored->y);
  } else if constexpr (std::is_same_v<ValueType, TextDecorationThickness>) {
    AddLengthMathBytes(result, stored->value);
  }
}

void AddInsetClipPathBytes(std::size_t& result, const InsetClipPath& inset) {
  for (const Lengthd& len : inset.offsets) {
    AddLengthMathBytes(result, len);
  }
  for (const Lengthd& len : inset.radiiX) {
    AddLengthMathBytes(result, len);
  }
  for (const Lengthd& len : inset.radiiY) {
    AddLengthMathBytes(result, len);
  }
}

void AddClipPathBytes(std::size_t& result, const ClipPath* clip) {
  if (!clip) {
    return;
  }
  if (const auto* inset = std::get_if<InsetClipPath>(&clip->value)) {
    AddInsetClipPathBytes(result, *inset);
  } else if (const auto* circle = std::get_if<CircleClipPath>(&clip->value)) {
    AddLengthMathBytes(result, circle->radius);
    AddLengthMathBytes(result, circle->x.offset);
    AddLengthMathBytes(result, circle->y.offset);
  } else if (const auto* ellipse = std::get_if<EllipseClipPath>(&clip->value)) {
    AddLengthMathBytes(result, ellipse->radiusX);
    AddLengthMathBytes(result, ellipse->radiusY);
    AddLengthMathBytes(result, ellipse->x.offset);
    AddLengthMathBytes(result, ellipse->y.offset);
  } else if (const auto* polygon = std::get_if<PolygonClipPath>(&clip->value)) {
    SaturatingAddArrayBytes(result, polygon->vertices.capacity(), sizeof(PolygonClipPath::Vertex));
    for (const auto& v : polygon->vertices) {
      AddLengthMathBytes(result, v.x);
      AddLengthMathBytes(result, v.y);
    }
  } else if (const auto* path = std::get_if<PathClipPath>(&clip->value)) {
    SaturatingAdd(result,
                  path->data.retainedBytes().value_or(std::numeric_limits<std::size_t>::max()));
  }
}

void AddFilterEffectsBytes(std::size_t& result, const std::vector<FilterEffect>* effects) {
  if (!effects) {
    return;
  }
  SaturatingAddArrayBytes(result, effects->capacity(), sizeof(FilterEffect));
  for (const FilterEffect& effect : *effects) {
    if (const auto* blur = std::get_if<FilterEffect::Blur>(&effect.value)) {
      AddLengthMathBytes(result, blur->stdDeviationX);
      AddLengthMathBytes(result, blur->stdDeviationY);
    } else if (const auto* shadow = std::get_if<FilterEffect::DropShadow>(&effect.value)) {
      AddLengthMathBytes(result, shadow->offsetX);
      AddLengthMathBytes(result, shadow->offsetY);
      AddLengthMathBytes(result, shadow->stdDeviation);
    }
  }
}

void AddDasharrayAndFontBytes(std::size_t& result, const StrokeDasharray* dasharray,
                              const SmallVector<RcString, 1>* families,
                              const FontVariationSettings* variations) {
  if (dasharray) {
    SaturatingAddArrayBytes(result, dasharray->capacity(), sizeof(Lengthd));
    for (const Lengthd& dash : *dasharray) {
      AddLengthMathBytes(result, dash);
    }
  }
  if (families) {
    SaturatingAddArrayBytes(result, families->capacity(), sizeof(RcString));
    for (const RcString& family : *families) {
      SaturatingAdd(result, family.size());
    }
  }
  if (variations && variations->capacity() > 4) {
    SaturatingAddArrayBytes(result, variations->capacity(), sizeof(FontVariationAxis));
  }
}

template <typename T>
void AddVectorCapacityBytes(std::size_t& result, const std::vector<T>* values) {
  if (values != nullptr) {
    SaturatingAddArrayBytes(result, values->capacity(), sizeof(T));
  }
}

void AddGradientStopsBytes(std::size_t& result, const std::vector<CssGradientStop>& stops) {
  SaturatingAddArrayBytes(result, stops.capacity(), sizeof(CssGradientStop));
  for (const CssGradientStop& stop : stops) {
    if (stop.position.has_value()) {
      AddLengthMathBytes(result, *stop.position);
    }
  }
}

void AddMaskImageBytes(std::size_t& result, const std::vector<MaskImageSource>* maskImages) {
  if (!maskImages) {
    return;
  }
  SaturatingAddArrayBytes(result, maskImages->capacity(), sizeof(MaskImageSource));
  for (const MaskImageSource& source : *maskImages) {
    if (const auto* ref = std::get_if<Reference>(&source.value)) {
      SaturatingAdd(result, ref->href.size());
    } else if (const auto* lin = std::get_if<CssLinearGradient>(&source.value)) {
      AddGradientStopsBytes(result, lin->stops);
    } else if (const auto* rad = std::get_if<CssRadialGradient>(&source.value)) {
      AddGradientStopsBytes(result, rad->stops);
      if (rad->radiusX.has_value()) {
        AddLengthMathBytes(result, *rad->radiusX);
      }
      if (rad->radiusY.has_value()) {
        AddLengthMathBytes(result, *rad->radiusY);
      }
      AddLengthMathBytes(result, rad->center.x.offset);
      AddLengthMathBytes(result, rad->center.y.offset);
    }
  }
}

void AddMaskLonghandBytes(std::size_t& result, const PropertyRegistry& registry) {
  AddMaskImageBytes(result, registry.maskImage.getStoredValue());
  AddVectorCapacityBytes(result, registry.maskMode.getStoredValue());
  AddVectorCapacityBytes(result, registry.maskRepeat.getStoredValue());
  AddVectorCapacityBytes(result, registry.maskClip.getStoredValue());
  AddVectorCapacityBytes(result, registry.maskOrigin.getStoredValue());
  AddVectorCapacityBytes(result, registry.maskComposite.getStoredValue());
  if (const auto* positions = registry.maskPosition.getStoredValue()) {
    SaturatingAddArrayBytes(result, positions->capacity(), sizeof(MaskPosition));
    for (const MaskPosition& pos : *positions) {
      AddLengthMathBytes(result, pos.x.offset);
      AddLengthMathBytes(result, pos.y.offset);
    }
  }
  if (const auto* sizes = registry.maskSize.getStoredValue()) {
    SaturatingAddArrayBytes(result, sizes->capacity(), sizeof(MaskSize));
    for (const MaskSize& size : *sizes) {
      if (size.width.has_value()) {
        AddLengthMathBytes(result, *size.width);
      }
      if (size.height.has_value()) {
        AddLengthMathBytes(result, *size.height);
      }
    }
  }
}

}  // namespace

std::size_t PropertyRegistry::complexPropertyBytes() const {
  std::size_t result = 0;
  std::apply([&](const auto&... prop) { (InspectPropertyMathBytes(result, prop), ...); },
             allProperties());
  AddDasharrayAndFontBytes(result, strokeDasharray.getStoredValue(), fontFamily.getStoredValue(),
                           fontVariationSettings.getStoredValue());
  AddFilterEffectsBytes(result, filter.getStoredValue());
  AddClipPathBytes(result, clipPath.getStoredValue());
  AddMaskLonghandBytes(result, *this);
  bool hasSharedDeclarations = false;
  for (const auto& entry : unparsedProperties) {
    const parser::UnparsedProperty& property = entry.second;
    using MapValue = decltype(unparsedProperties)::value_type;
    SaturatingAdd(result, sizeof(MapValue) + 3 * sizeof(void*));

    AddComponentValuesBytes(result, property.declaration.values);
    hasSharedDeclarations |= property.variableSource || property.presentationVariable;
  }
  if (hasSharedDeclarations) {
    SaturatingAdd(result, PendingDeclarationBytes(unparsedProperties));
  }
  if (inlineDeferredDiagnostics_) {
    for (const auto& diagnostic : *inlineDeferredDiagnostics_) {
      SaturatingAdd(result, sizeof(ParseDiagnostic) + diagnostic.reason.size());
    }
  }
  return result;
}

Property<css::Color>& PropertyRegistry::resourceColor(std::size_t index) {
  UTILS_RELEASE_ASSERT(index < kResourceColorCount);
  const std::array<Property<css::Color>*, kResourceColorCount> colors{&floodColor, &stopColor,
                                                                      &lightingColor};
  return *colors[index];
}

void PropertyRegistry::reconcileResourceColorMutation(std::size_t index) {
  const auto& color = resourceColor(index);
  auto& overlay = inlineResourceColors_[index];
  if (overlay) {
    const auto& selected =
        overlay->value.specificity >= overlay->base.specificity ? overlay->value : overlay->base;
    if (color.state != selected.state || color.specificity != selected.specificity ||
        color.get() != selected.get()) {
      overlay.reset();
      unparsedProperties.erase(RcString(color.name));
    }
  }
}

void PropertyRegistry::refreshResourceColor(std::size_t index) {
  auto& color = resourceColor(index);
  const auto& overlay = inlineResourceColors_[index];
  if (overlay) {
    color = overlay->base;
    if (overlay->value.specificity >= color.specificity) {
      color = overlay->value;
    }
  }
}

ParseResult<bool> PropertyRegistry::parseResourceColorAttribute(
    std::size_t index, const parser::PropertyParseFnParams& params) {
  if (auto error = parseResourceColor(index, params)) {
    return std::move(*error);
  }
  discardPendingPresentationVariable(resourceColor(index).name);
  return true;
}

std::optional<ParseDiagnostic> PropertyRegistry::parseResourceColor(
    std::size_t index, const parser::PropertyParseFnParams& params) {
  reconcileResourceColorMutation(index);
  auto& overlay = inlineResourceColors_[index];
  auto& destination = overlay ? overlay->base : resourceColor(index);
  auto error = parser::Parse(
      params,
      [](const parser::PropertyParseFnParams& params) {
        return css::parser::ColorParser::Parse(params.components());
      },
      &destination);
  refreshResourceColor(index);
  return error;
}

#if defined(__clang__) && defined(__APPLE__) && defined(__OPTIMIZE__)
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && \
    !__has_feature(undefined_behavior_sanitizer)
#define DONNER_APPLE_PENDING_PROPERTY_MINSIZE 1
#endif
#endif

#if defined(DONNER_APPLE_PENDING_PROPERTY_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

namespace {

bool IsPendingVariable(const parser::UnparsedProperty& value) {
  return value.sourceDeclaration().variableReferences == css::VariableReferences::Valid &&
         !std::string_view(value.sourceDeclaration().name).starts_with("--");
}

css::Declaration VariableUnset(const css::Declaration& source) {
  std::vector<css::ComponentValue> unset;
  unset.emplace_back(css::Token(css::Token::Ident(RcString("unset")), 0));
  return css::Declaration(source.name, std::move(unset), source.sourceOffset, source.important);
}

// These operations run only when a variable declaration owns a pending field.
struct VariableField {
  std::string_view name;
  PropertyState& state;
  css::Specificity& specificity;
  void* value;
  void (*resetValue)(void*);
  void (*installValue)(void*, void*);

  bool isSpecified() const { return state != PropertyState::NotSet; }
  void reset(PropertyState newState, css::Specificity priority) const {
    resetValue(value);
    state = newState;
    specificity = priority;
  }
  // The same field accessor selected both values, so their optional storage types agree.
  void install(VariableField source) const {
    installValue(value, source.value);
    state = source.state;
    specificity = source.specificity;
  }
};

template <typename Value>
void ResetVariableValue(void* storage) {
  static_cast<std::optional<Value>*>(storage)->reset();
}

template <typename Value>
void InstallVariableValue(void* destination, void* source) {
  *static_cast<std::optional<Value>*>(destination) =
      std::move(*static_cast<std::optional<Value>*>(source));
}

using VariableFieldAccessor = VariableField (*)(PropertyRegistry&);

template <std::size_t Index>
VariableField GetVariableField(PropertyRegistry& registry) {
  auto fields = registry.allPropertiesMutable();
  auto& property = std::get<Index>(fields);
  using Value = typename std::remove_reference_t<decltype(property)>::Type;
  return {property.name,
          property.state,
          property.specificity,
          &property.value,
          ResetVariableValue<Value>,
          InstallVariableValue<Value>};
}

template <std::size_t... Index>
constexpr auto VariableFieldAccessors(std::index_sequence<Index...>) {
  return std::array<VariableFieldAccessor, sizeof...(Index)>{GetVariableField<Index>...};
}

constexpr auto kVariableFields =
    VariableFieldAccessors(std::make_index_sequence<PropertyRegistry::numProperties()>());

struct SelectedVariableField {
  VariableFieldAccessor get;
  VariableField field;
};

std::optional<SelectedVariableField> FindVariableField(PropertyRegistry& registry,
                                                       std::string_view name) {
  for (auto get : kVariableFields) {
    VariableField field = get(registry);
    if (field.name == name) {
      return SelectedVariableField{get, field};
    }
  }
  return std::nullopt;
}

std::shared_ptr<const css::Declaration> PreviousPresentationVariable(
    const parser::UnparsedProperty& previous, css::Specificity specificity) {
  if (specificity.isStyleAttribute() && previous.variableFromPresentation &&
      IsPendingVariable(previous)) {
    return previous.variableSource;
  }
  return previous.presentationVariable;
}

}  // namespace

void PropertyRegistry::writeVariableAwareDeclaration(
    const RcString& name, const css::Declaration& declaration, css::Specificity specificity,
    bool presentation, bool wins, std::shared_ptr<const css::Declaration> variable) {
  if (!variable && declaration.variableReferences == css::VariableReferences::Valid) {
    variable = std::make_shared<const css::Declaration>(declaration);
  }
  mayHaveVariableInputs_ |= static_cast<bool>(variable);
  // The lightweight entry identifies the destination; its raw token tree has one owner.
  const auto storedDeclaration = [&] {
    return variable ? css::Declaration(declaration.name, {}, declaration.sourceOffset,
                                       declaration.important)
                    : declaration;
  };
  auto previous = unparsedProperties.find(name);
  if (!wins) {
    if (!presentation) {
      return;
    }
    if (previous != unparsedProperties.end() && !previous->second.variableFromPresentation) {
      previous->second.presentationVariable = std::move(variable);
      return;
    }
    // A concrete inline winner has no deferred entry. Keep the latest attribute here so an
    // inline edit can reveal it and an attribute edit can replace or remove it.
  }
  std::shared_ptr<const css::Declaration> presentationVariable;
  if (previous != unparsedProperties.end() && !presentation) {
    presentationVariable = PreviousPresentationVariable(previous->second, specificity);
  }
  unparsedProperties.insert_or_assign(
      name,
      parser::UnparsedProperty{storedDeclaration(), specificity, std::move(presentationVariable),
                               false, presentation, variable});
}

std::optional<ParseDiagnostic> PropertyRegistry::deferResourceColorVariable(
    std::size_t index, const css::Declaration& declaration, css::Specificity specificity,
    bool presentation) {
  auto params = parser::PropertyParseFnParams::Create(
      declaration, specificity, parser::PropertyParseBehavior::AllowUserUnits);
  params.explicitState = PropertyState::PendingSubstitution;
  if (auto error = parseResourceColor(index, params)) {
    return error;
  }
  const auto& output = resourceColor(index);
  writeVariableAwareDeclaration(declaration.name, declaration, params.specificity, presentation,
                                output.state == PropertyState::PendingSubstitution &&
                                    output.specificity == params.specificity);
  return std::nullopt;
}

std::optional<ParseDiagnostic> PropertyRegistry::deferVariableDeclaration(
    const css::Declaration& declaration, css::Specificity specificity, bool presentation) {
  for (std::size_t index = 0; index < kResourceColorCount; ++index) {
    if (resourceColor(index).name == declaration.name) {
      return deferResourceColorVariable(index, declaration, specificity, presentation);
    }
  }
  PropertyRegistry targets;
  if (auto error = targets.parseProperty(VariableUnset(declaration), specificity)) {
    return error;
  }
  const auto effective =
      declaration.important ? css::Specificity::Important(specificity) : specificity;
  // Use the actual property parser to identify all fields a shorthand can replace. A later
  // concrete declaration clears its marker only if it wins the ordinary cascade.
  const auto variable = std::make_shared<const css::Declaration>(declaration);
  for (auto get : kVariableFields) {
    if (!get(targets).isSpecified()) {
      continue;
    }
    const auto property = get(*this);
    const bool wins = !property.isSpecified() || property.specificity <= effective;
    if (wins) {
      property.reset(PropertyState::PendingSubstitution, effective);
    }
    writeVariableAwareDeclaration(RcString(property.name), declaration, effective, presentation,
                                  wins, variable);
  }
  for (const auto& [name, _] : targets.unparsedProperties) {
    const auto current = unparsedProperties.find(name);
    writeVariableAwareDeclaration(
        name, declaration, effective, presentation,
        current == unparsedProperties.end() || current->second.specificity <= effective, variable);
  }
  return std::nullopt;
}

namespace {

bool ParseExpandedVariable(PropertyRegistry& properties, const css::Declaration& declaration,
                           const parser::UnparsedProperty& winner) {
  if (winner.variableFromPresentation) {
    if (const auto* parse = kProperties.find(declaration.name)) {
      if (RequiresCssLengthUnits(declaration.name)) {
        return !(*parse)(properties, parser::PropertyParseFnParams::Create(
                                         declaration, winner.specificity,
                                         parser::PropertyParseBehavior::AllowUserUnits));
      }
    } else if (declaration.name != "flood-color" && declaration.name != "stop-color" &&
               declaration.name != "lighting-color" &&
               kValidPresentationAttributes.contains(declaration.name)) {
      return true;
    }
  }
  return !properties.parseProperty(declaration, winner.specificity);
}

using DeferredPropertyValidateFn =
    std::optional<ParseDiagnostic> (*)(const parser::PropertyParseFnParams& params);

template <typename ResultT>
std::optional<ParseDiagnostic> DiagnosticIfError(ParseResult<ResultT>&& result) {
  return result.hasError() ? std::optional(std::move(result.error())) : std::nullopt;
}

std::optional<ParseDiagnostic> ValidateDeferredUserUnitLength(
    const parser::PropertyParseFnParams& params) {
  return DiagnosticIfError(parser::ParseLengthPercentage(params.components(), true));
}

std::optional<ParseDiagnostic> ValidateDeferredUserUnitLengthOrAuto(
    const parser::PropertyParseFnParams& params) {
  return DiagnosticIfError(parser::ParseLengthPercentageOrAuto(params.components(), true));
}

std::optional<ParseDiagnostic> ValidateDeferredAlpha(const parser::PropertyParseFnParams& params) {
  return DiagnosticIfError(parser::ParseAlphaValue(params.components()));
}

constexpr std::array<std::pair<std::string_view, DeferredPropertyValidateFn>, 13>
    kDeferredPropertyValidators{{
        {"d",
         [](const parser::PropertyParseFnParams& params) {
           return DiagnosticIfError(parser::ParsePathDataProperty(params.components()));
         }},
        {"transform",
         [](const parser::PropertyParseFnParams& params) {
           return DiagnosticIfError(parser::CssTransformParser::Parse(params.components()));
         }},
        {"flood-opacity", ValidateDeferredAlpha},
        {"stop-opacity", ValidateDeferredAlpha},
        {"x", ValidateDeferredUserUnitLength},
        {"y", ValidateDeferredUserUnitLength},
        {"width", ValidateDeferredUserUnitLengthOrAuto},
        {"height", ValidateDeferredUserUnitLengthOrAuto},
        {"cx", ValidateDeferredUserUnitLength},
        {"cy", ValidateDeferredUserUnitLength},
        {"r", ValidateDeferredUserUnitLength},
        {"rx", ValidateDeferredUserUnitLengthOrAuto},
        {"ry", ValidateDeferredUserUnitLengthOrAuto},
    }};

DONNER_CONSTEXPR_MAP auto kDeferredValidators = makeCompileTimeMap(kDeferredPropertyValidators);

std::optional<ParseDiagnostic> ValidateDeferredProperty(const css::Declaration& declaration) {
  const auto params = parser::PropertyParseFnParams::Create(declaration, css::Specificity(),
                                                            parser::PropertyParseBehavior::Default);
  if (params.explicitState != PropertyState::NotSet) {
    return std::nullopt;
  }
  const DeferredPropertyValidateFn* validate = kDeferredValidators.find(declaration.name);
  return validate ? (*validate)(params) : std::nullopt;
}

void RecordInlineDeferredDiagnostic(
    std::shared_ptr<const std::vector<ParseDiagnostic>>& diagnostics, std::string_view name,
    std::optional<ParseDiagnostic> error) {
  if (!error || kDeferredValidators.find(name) == nullptr) {
    return;
  }
  constexpr std::size_t kMaximumInlineDeferredDiagnostics = 64;
  constexpr std::size_t kMaximumStyleDiagnosticBytes = 4096;
  if (diagnostics && diagnostics->size() >= kMaximumInlineDeferredDiagnostics) {
    return;
  }
  if (error->reason.size() > kMaximumStyleDiagnosticBytes) {
    error->reason =
        RcString(std::string_view(error->reason).substr(0, kMaximumStyleDiagnosticBytes));
  }
  auto next = diagnostics ? std::make_shared<std::vector<ParseDiagnostic>>(*diagnostics)
                          : std::make_shared<std::vector<ParseDiagnostic>>();
  next->push_back(std::move(*error));
  diagnostics = std::move(next);
}

}  // namespace

bool PropertyRegistry::hasPendingVariableDeclarations() const {
  if (!mayHaveVariableInputs_) {
    return false;
  }
  return std::ranges::any_of(unparsedProperties, [](const auto& item) {
    return IsPendingVariable(item.second) || item.second.presentationVariable;
  });
}

void PropertyRegistry::discardSupersededVariableDeclarations() {
  // Remove placeholders superseded by concrete declarations before substituting any tokens.
  std::erase_if(unparsedProperties, [&](const auto& item) {
    if (!IsPendingVariable(item.second)) {
      return false;
    }
    const auto field = FindVariableField(*this, item.first);
    if (!field) {
      return false;
    }
    if (!field->field.isSpecified() && item.second.specificity == css::Specificity()) {
      field->field.reset(PropertyState::PendingSubstitution, item.second.specificity);
    }
    return field->field.state != PropertyState::PendingSubstitution;
  });
}

std::optional<FileOffset> PropertyRegistry::resolveVariableDeclarations(
    const css::VariableLookup& lookup, const std::function<bool(std::size_t, std::size_t)>& admit) {
  discardSupersededVariableDeclarations();
  std::optional<FileOffset> exhaustedAt;

  for (auto first = unparsedProperties.begin(); first != unparsedProperties.end();
       first = std::find_if(unparsedProperties.begin(), unparsedProperties.end(),
                            [](const auto& item) { return IsPendingVariable(item.second); })) {
    if (!IsPendingVariable(first->second)) {
      continue;
    }
    const auto original = first->second;
    auto expanded =
        css::SubstituteVariables(original.sourceDeclaration().values, lookup, {}, admit);
    if (!exhaustedAt && expanded.status == css::VariableSubstitutionStatus::LimitExceeded) {
      exhaustedAt = original.sourceDeclaration().sourceOffset;
    }
    auto declaration = VariableUnset(original.sourceDeclaration());
    if (expanded.status == css::VariableSubstitutionStatus::Resolved) {
      declaration.values = std::move(expanded.values);
    }
    PropertyRegistry resolved;
    const bool parsed = ParseExpandedVariable(resolved, declaration, original);
    if (!parsed) {
      declaration = VariableUnset(original.sourceDeclaration());
    }
    applyResolvedVariableGroup(original, declaration, resolved, parsed);
  }
  for (auto& [_, entry] : unparsedProperties) {
    entry.presentationVariable.reset();
  }
  return exhaustedAt;
}

void PropertyRegistry::applyResolvedVariableGroup(const parser::UnparsedProperty& original,
                                                  const css::Declaration& declaration,
                                                  PropertyRegistry& resolved, bool parsed) {
  // A shorthand may own several fields. Apply one expansion only to the fields it still owns.
  for (auto it = unparsedProperties.begin(); it != unparsedProperties.end();) {
    if (!IsPendingVariable(it->second) || it->second.specificity != original.specificity ||
        it->second.variableSource != original.variableSource) {
      ++it;
      continue;
    }
    if (const auto field = FindVariableField(*this, it->first)) {
      const auto value = field->get(resolved);
      if (parsed && value.isSpecified()) {
        field->field.install(value);
      } else {
        field->field.reset(PropertyState::ExplicitUnset, original.specificity);
      }
      it = unparsedProperties.erase(it);
    } else {
      it->second.declaration = declaration;
      it->second.variableSource.reset();
      it->second.substituted = true;
      ++it;
    }
  }
}

#if defined(DONNER_APPLE_PENDING_PROPERTY_MINSIZE)
#pragma clang attribute pop
#endif

std::optional<ParseDiagnostic> PropertyRegistry::storeDeferredProperty(
    const css::Declaration& declaration, css::Specificity specificity) {
  if (auto error = ValidateDeferredProperty(declaration)) {
    return error;
  }
  const auto effective =
      declaration.important ? css::Specificity::Important(specificity) : specificity;
  const auto [previous, inserted] = unparsedProperties.try_emplace(
      declaration.name, parser::UnparsedProperty{declaration, effective});
  if (!inserted && previous->second.specificity <= effective) {
    if (IsPendingVariable(previous->second) || previous->second.presentationVariable) {
      writeVariableAwareDeclaration(declaration.name, declaration, effective, false, true);
    } else {
      previous->second = parser::UnparsedProperty{declaration, effective};
    }
  }
  return std::nullopt;
}

#if defined(DONNER_APPLE_PENDING_PROPERTY_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

std::optional<ParseDiagnostic> PropertyRegistry::parseVariableDeclaration(
    const css::Declaration& declaration, css::Specificity specificity) {
  if (storeCustomProperty(declaration, specificity)) {
    return std::nullopt;
  }
  if (declaration.variableReferences == css::VariableReferences::Valid) {
    return deferVariableDeclaration(declaration, specificity);
  }
  ParseDiagnostic error;
  error.reason = "Invalid CSS variable reference";
  error.range.start = declaration.sourceOffset;
  return error;
}

#if defined(DONNER_APPLE_PENDING_PROPERTY_MINSIZE)
#pragma clang attribute pop
#endif

std::optional<ParseDiagnostic> PropertyRegistry::parseProperty(const css::Declaration& declaration,
                                                               css::Specificity specificity) {
  if (declaration.variableReferences != css::VariableReferences::None) {
    return parseVariableDeclaration(declaration, specificity);
  }
  const std::string_view name(declaration.name);
  if (name == "flood-color" || name == "stop-color" || name == "lighting-color") {
    return parseResourceColor(
        name == "flood-color"  ? 0
        : name == "stop-color" ? 1
                               : 2,
        parser::PropertyParseFnParams::Create(declaration, specificity,
                                              parser::PropertyParseBehavior::AllowUserUnits));
  }

  const PropertyParseFn* parseFn = kProperties.find(name);
  if (parseFn != nullptr) {
    const parser::PropertyParseBehavior parseBehavior =
        RequiresCssLengthUnits(name) ? parser::PropertyParseBehavior::Default
                                     : parser::PropertyParseBehavior::AllowUserUnits;
    return (*parseFn)(
        *this, parser::PropertyParseFnParams::Create(declaration, specificity, parseBehavior));
  }

  // Only store unparsed properties if they are valid presentation attribute names.
  if (kValidPresentationAttributes.contains(name)) {
    return storeDeferredProperty(declaration, specificity);
  } else if (!storeCustomProperty(declaration, specificity)) {
    ParseDiagnostic err;
    err.reason = "Unknown property '" + declaration.name + "'";
    err.range.start = declaration.sourceOffset;
    return err;
  }

  return std::nullopt;
}

bool PropertyRegistry::supportsDeclaration(const css::Declaration& declaration) {
  const std::string_view name(declaration.name);
  const std::span<const std::string_view> names = propertyNames();
  if (!name.starts_with("--") && std::ranges::find(names, name) == names.end() &&
      kDeferredValidators.find(name) == nullptr) {
    return false;
  }
  PropertyRegistry scratch;
  return !scratch.parseProperty(declaration, css::Specificity()).has_value();
}

bool PropertyRegistry::parseInlineResourceColor(
    const css::Declaration& declaration,
    std::array<Property<css::Color>, kResourceColorCount>& selectedColors) {
  auto color =
      std::find_if(selectedColors.begin(), selectedColors.end(),
                   [&](const auto& selected) { return selected.name == declaration.name; });
  if (color == selectedColors.end()) {
    return false;
  }
  const std::size_t index = static_cast<std::size_t>(color - selectedColors.begin());
  if (declaration.variableReferences == css::VariableReferences::Invalid) {
    return true;
  }
  auto params =
      parser::PropertyParseFnParams::Create(declaration, css::Specificity::StyleAttribute(),
                                            parser::PropertyParseBehavior::AllowUserUnits);
  if (color->isSpecified() && params.specificity < color->specificity) {
    return true;
  }
  const bool variable = declaration.variableReferences == css::VariableReferences::Valid;
  if (variable) {
    params.explicitState = PropertyState::PendingSubstitution;
  }
  const auto error = parser::Parse(
      params,
      [](const parser::PropertyParseFnParams& params) {
        return css::parser::ColorParser::Parse(params.components());
      },
      &*color);
  if (error) {
    if (!inlineResourceColors_[index]) {
      unparsedProperties.try_emplace(
          declaration.name,
          parser::UnparsedProperty{declaration, css::Specificity::StyleAttribute()});
    }
    return true;
  }
  if (inlineResourceColors_[index]) {
    inlineResourceColors_[index]->value = *color;
  } else {
    inlineResourceColors_[index].emplace(InlineResourceColor{resourceColor(index), *color});
  }
  refreshResourceColor(index);
  writeVariableAwareDeclaration(declaration.name, declaration,
                                variable ? params.specificity : css::Specificity::StyleAttribute(),
                                false, true);
  return true;
}

bool PropertyRegistry::storeCustomProperty(const css::Declaration& declaration,
                                           css::Specificity specificity) {
  const std::string_view name(declaration.name);
  if (name.size() <= 2 || !name.starts_with("--")) {
    return false;
  }
  if (declaration.variableReferences == css::VariableReferences::Invalid) {
    return true;
  }
  mayHaveVariableInputs_ |= declaration.variableReferences == css::VariableReferences::Valid;
  if (declaration.important) {
    specificity = css::Specificity::Important(specificity);
  }
  const auto previous = unparsedProperties.find(declaration.name);
  if (previous == unparsedProperties.end()) {
    unparsedProperties.emplace(declaration.name,
                               parser::UnparsedProperty{declaration, specificity});
  } else if (previous->second.specificity <= specificity) {
    previous->second = parser::UnparsedProperty{declaration, specificity};
  }
  return true;
}

bool PropertyRegistry::parseStyle(std::string_view str) {
  css::parser::DeclarationListParser::SecurityStats securityStats;
  const std::vector<css::Declaration> declarations =
      css::parser::DeclarationListParser::ParseOnlyDeclarations(str, &securityStats);
  if (securityStats.rejected) {
    return false;
  }
  std::array<Property<css::Color>, kResourceColorCount> selectedColors{floodColor, stopColor,
                                                                       lightingColor};
  for (std::size_t index = 0; index < selectedColors.size(); ++index) {
    reconcileResourceColorMutation(index);
    if (inlineResourceColors_[index]) {
      selectedColors[index] = inlineResourceColors_[index]->value;
    } else {
      selectedColors[index].clear();
    }
  }
  for (const auto& declaration : declarations) {
    if (!parseInlineResourceColor(declaration, selectedColors)) {
      RecordInlineDeferredDiagnostic(
          inlineDeferredDiagnostics_, declaration.name,
          parseProperty(declaration, css::Specificity::StyleAttribute()));
    }
  }
  return true;
}

namespace {

parser::UnparsedProperty PresentationVariableEntry(
    const std::shared_ptr<const css::Declaration>& attribute) {
  return {css::Declaration(attribute->name, {}, attribute->sourceOffset, attribute->important),
          css::Specificity(),
          {},
          false,
          true,
          attribute};
}

}  // namespace

void PropertyRegistry::restorePresentationVariable(const RcString& name,
                                                   const PropertyRegistry& declared) {
  const auto it = declared.unparsedProperties.find(name);
  if (it == declared.unparsedProperties.end()) {
    return;
  }
  const auto& attribute = it->second.variableFromPresentation ? it->second.variableSource
                                                              : it->second.presentationVariable;
  if (attribute) {
    unparsedProperties.insert_or_assign(name, PresentationVariableEntry(attribute));
    mayHaveVariableInputs_ = true;
  }
}

void PropertyRegistry::clearStyleAttributeProperties() {
  inlineDeferredDiagnostics_.reset();
  for (std::size_t index = 0; index < inlineResourceColors_.size(); ++index) {
    reconcileResourceColorMutation(index);
    if (inlineResourceColors_[index]) {
      resourceColor(index) = inlineResourceColors_[index]->base;
      inlineResourceColors_[index].reset();
    }
  }
  auto properties = allPropertiesMutable();
  forEachProperty<0, numProperties()>([&properties](auto i) {
    auto& property = std::get<i.value>(properties);
    if (property.specificity.isStyleAttribute()) {
      property.clear();
    }
  });

  for (auto it = unparsedProperties.begin(); it != unparsedProperties.end();) {
    if (!it->second.specificity.isStyleAttribute()) {
      ++it;
    } else if (const auto base = it->second.presentationVariable) {
      it->second = PresentationVariableEntry(base);
      ++it;
    } else {
      it = unparsedProperties.erase(it);
    }
  }
}

namespace {

/// Clears \p property when a presentation attribute declared it. Only presentation attributes
/// declare at 0,0,0 in an element's local registry. @return Whether it was cleared.
template <typename PropertyT>
bool ClearPresentationDeclaration(PropertyT& property) {
  if (!property.isSpecified() || property.specificity != css::Specificity()) {
    return false;
  }
  property.clear();
  return true;
}

}  // namespace

PropertyRegistry::PresentationAttributeClear PropertyRegistry::clearResourceColorPresentation(
    std::size_t index) {
  reconcileResourceColorMutation(index);
  auto& overlay = inlineResourceColors_[index];
  const bool cleared = ClearPresentationDeclaration(overlay ? overlay->base : resourceColor(index));
  refreshResourceColor(index);
  return cleared ? PresentationAttributeClear::Cleared : PresentationAttributeClear::NotSet;
}

namespace {

bool IsPendingPresentationVariable(const parser::UnparsedProperty& entry, std::string_view name) {
  return entry.variableFromPresentation && IsPendingVariable(entry) &&
         entry.sourceDeclaration().name == name;
}

}  // namespace

bool PropertyRegistry::hasPendingPresentationVariable(std::string_view name) const {
  if (!mayHaveVariableInputs_) {
    return false;
  }
  return std::ranges::any_of(unparsedProperties, [&](const auto& entry) {
    return IsPendingPresentationVariable(entry.second, name) ||
           (entry.second.presentationVariable && entry.second.presentationVariable->name == name);
  });
}

bool PropertyRegistry::discardPendingPresentationVariable(std::string_view name) {
  return removePendingPresentationVariable(name, false);
}

#if defined(DONNER_APPLE_PENDING_PROPERTY_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

bool PropertyRegistry::removePendingPresentationVariable(std::string_view name, bool clearMarkers) {
  if (!mayHaveVariableInputs_) {
    return false;
  }
  bool removed = false;
  for (auto it = unparsedProperties.begin(); it != unparsedProperties.end();) {
    if (IsPendingPresentationVariable(it->second, name)) {
      if (clearMarkers) {
        const auto field = FindVariableField(*this, it->first);
        if (field && field->field.state == PropertyState::PendingSubstitution &&
            field->field.specificity == it->second.specificity) {
          field->field.reset(PropertyState::NotSet, css::Specificity());
        }
      }
      it = unparsedProperties.erase(it);
      removed = true;
    } else {
      auto& base = it->second.presentationVariable;
      if (base && base->name == name) {
        base.reset();
        removed = true;
      }
      ++it;
    }
  }
  return removed;
}

#if defined(DONNER_APPLE_PENDING_PROPERTY_MINSIZE)
#pragma clang attribute pop
#endif

PropertyRegistry::PresentationAttributeClear PropertyRegistry::clearPresentationAttribute(
    std::string_view name) {
  const bool pendingRemoved = removePendingPresentationVariable(name, true);
  for (std::size_t index = 0; index < kResourceColorCount; ++index) {
    if (name == resourceColor(index).name) {
      const auto result = clearResourceColorPresentation(index);
      return pendingRemoved ? PresentationAttributeClear::Cleared : result;
    }
  }

  // An attribute can write properties other than the one it is named after: a shorthand such as
  // `text-decoration` writes its longhands, and an alias such as `glyph-orientation-vertical`
  // writes `text-orientation`. Applying it to an empty registry finds every property it writes.
  // An alias shares its target's slot, so removing either name clears that one slot.
  PropertyRegistry written;
  if (name == "transform" || !kProperties.find(name) ||
      written.parsePresentationAttribute(name, "inherit").hasError()) {
    return PresentationAttributeClear::NotStored;
  }
  bool writes = false;
  bool cleared = pendingRemoved;
  auto properties = allPropertiesMutable();
  const auto writtenProperties = written.allProperties();
  forEachProperty<0, numProperties()>([&](auto i) {
    if (std::get<i.value>(writtenProperties).isSpecified()) {
      writes = true;
      cleared |= ClearPresentationDeclaration(std::get<i.value>(properties));
    }
  });
  if (!writes) {
    return PresentationAttributeClear::NotStored;
  }
  return cleared ? PresentationAttributeClear::Cleared : PresentationAttributeClear::NotSet;
}

std::optional<ParseResult<bool>> PropertyRegistry::parseVariablePresentationAttribute(
    std::string_view name, std::string_view value, css::Specificity specificity) {
  // A CSS function needs a literal opening parenthesis. Escapes can spell the function name.
  if (value.find('(') == std::string_view::npos ||
      value.find_first_of("vV\\") == std::string_view::npos) {
    return std::nullopt;
  }
  css::Declaration declaration(RcString(name), css::parser::ValueParser::Parse(value));
  if (declaration.variableReferences == css::VariableReferences::None) {
    return std::nullopt;
  }
  auto error = declaration.variableReferences == css::VariableReferences::Invalid
                   ? parseProperty(declaration, specificity)
                   : deferVariableDeclaration(declaration, specificity, true);
  if (error) {
    return ParseResult<bool>(std::move(*error));
  }
  return ParseResult<bool>(true);
}

ParseResult<bool> PropertyRegistry::parsePresentationAttribute(std::string_view name,
                                                               std::string_view value,
                                                               EntityHandle handle,
                                                               css::Specificity specificity) {
  /* TODO(jwmcglynn): The SVG2 spec says the name may be similar to the attribute, not
   * necessarily the same. There may need to be a second mapping.
   */
  /* For attributes, fields may be unitless, in which case they are specified in "user units",
   * see https://www.w3.org/TR/SVG2/coords.html#TermUserUnits. For this case, the spec says to
   * adjust the grammar to modify things like <length> to [<length> | <number>], see
   * https://www.w3.org/TR/SVG2/types.html#syntax.
   *
   * In practice, we propagate an "AllowUserUnits" flag. "User units" are specified as being
   * equivalent to pixels.
   */

  if (!kValidPresentationAttributes.contains(name)) {
    return false;
  }

  if (auto variable = parseVariablePresentationAttribute(name, value, specificity)) {
    return std::move(*variable);
  }

  parser::PropertyParseFnParams params = parser::PropertyParseFnParams::CreateForAttribute(value);
  params.specificity = specificity;

  for (std::size_t index = 0; index < kResourceColorCount; ++index) {
    if (name == resourceColor(index).name) {
      return parseResourceColorAttribute(index, params);
    }
  }

  const PropertyParseFn* parseFn = kProperties.find(name);
  if (parseFn != nullptr) {
    auto maybeError = (*parseFn)(*this, params);
    if (maybeError.has_value()) {
      return std::move(maybeError.value());
    }

    discardPendingPresentationVariable(name);
    return true;
  }

  // Handle 'transform' as a special case - it's stored in TransformComponent, not
  // PropertyRegistry.
  if (handle != EntityHandle() &&
      StringUtils::EqualsLowercase(name, std::string_view("transform"))) {
    auto& transform = handle.get_or_emplace<components::TransformComponent>();
    auto maybeError = parser::Parse(
        params,
        [](const parser::PropertyParseFnParams& params) {
          if (const std::string_view* str =
                  std::get_if<std::string_view>(&params.valueOrComponents)) {
            return parser::TransformParser::ParseCssTransform(*str);
          } else {
            return parser::CssTransformParser::Parse(params.components());
          }
        },
        &transform.transform);
    if (maybeError) {
      return std::move(maybeError.value());
    }

    discardPendingPresentationVariable(name);
    return true;
  }

  return false;
}

void PropertyRegistry::resolveElementColors(ParseWarningSink& warningSink) {
  for (std::size_t index = 0; index < inlineResourceColors_.size(); ++index) {
    reconcileResourceColorMutation(index);
    auto it = unparsedProperties.find(RcString(resourceColor(index).name));
    if (inlineResourceColors_[index]) {
      refreshResourceColor(index);
    } else if (it != unparsedProperties.end()) {
      const auto params =
          parser::PropertyParseFnParams::Create(it->second.declaration, it->second.specificity,
                                                parser::PropertyParseBehavior::AllowUserUnits);
      if (auto error = parseResourceColor(index, params)) {
        warningSink.add(std::move(*error));
      }
    }
    if (it != unparsedProperties.end()) {
      unparsedProperties.erase(it);
    }
  }
  if (inlineDeferredDiagnostics_) {
    for (const auto& diagnostic : *inlineDeferredDiagnostics_) {
      warningSink.add(ParseDiagnostic(diagnostic));
    }
    inlineDeferredDiagnostics_.reset();
  }
}

bool PropertyRegistry::isPresentationAttributeInherited(std::string_view name) {
  if (StringUtils::EqualsLowercase(name, std::string_view("transform"))) {
    return false;
  }

  // Each property's name and cascade mode are fixed for the life of the process - every
  // property is declared with a literal name - so the answer is read from a table built once
  // rather than by constructing (and destroying) a whole registry per call just to inspect
  // that metadata. This runs once per presentation attribute that a document sets, so the
  // per-call registry was charged to every parse.
  static const std::array<std::pair<std::string_view, bool>, numProperties()> kInheritedByName =
      [] {
        std::array<std::pair<std::string_view, bool>, numProperties()> table = {};
        PropertyRegistry registry;
        const auto properties = registry.allProperties();
        forEachProperty<0, numProperties()>([&properties, &table](auto i) {
          const auto& property = std::get<i.value>(properties);
          using PropertyType = std::decay_t<decltype(property)>;
          table[i.value] = {property.name, PropertyType::kCascadeMode != PropertyCascade::None};
        });
        return table;
      }();

  // Later entries win, matching the previous scan, which kept assigning as it walked the
  // whole property list rather than stopping at the first name match.
  bool inherited = false;
  for (const auto& [propertyName, propertyInherits] : kInheritedByName) {
    if (propertyName == name) {
      inherited = propertyInherits;
    }
  }

  return inherited;
}

void PropertyRegistry::resolveInsetClipLengths(double rootFontSizePx) {
  if (clipPathAncestorHops != 0) {
    return;
  }
  const ClipPath* stored = clipPath.getStoredValue();
  if (!stored) {
    return;
  }
  const auto* inset = std::get_if<InsetClipPath>(&stored->value);
  if (!inset) {
    return;
  }
  InsetClipPath computed = *inset;
  FontMetrics metrics = FontMetrics::DefaultsWithFontSize(fontSize.get().value().value);
  metrics.rootFontSize = rootFontSizePx;
  if (!ResolveInsetLengthArray(computed.offsets, metrics) ||
      !ResolveInsetLengthArray(computed.radiiX, metrics) ||
      !ResolveInsetLengthArray(computed.radiiY, metrics)) {
    // Keep an unrepresentable declaration clipped rather than disabling its clip.
    computed.offsets.fill(Lengthd(50, Lengthd::Unit::Percent));
    computed.radiiX.fill(Lengthd());
    computed.radiiY.fill(Lengthd());
  }
  clipPath.substitute(ClipPath(std::move(computed)));
}

namespace {

double ComputeResolvedFontSizePx(const Lengthd& fs, double parentFontSizePx, double rootFontSizePx,
                                 const Box2d& viewportBox, std::optional<double> parentLineHeightPx,
                                 std::optional<double> rootLineHeightPx,
                                 bool rootVerticalWritingMode,
                                 const FontMetrics* resolvedParentMetrics) {
  FontMetrics parentMetrics = resolvedParentMetrics
                                  ? *resolvedParentMetrics
                                  : FontMetrics::DefaultsWithFontSize(parentFontSizePx);
  parentMetrics.fontSize = parentFontSizePx;
  parentMetrics.rootFontSize = rootFontSizePx;
  if (!resolvedParentMetrics) {
    parentMetrics.lhPx = parentLineHeightPx;
    parentMetrics.rootLhPx = rootLineHeightPx;
    parentMetrics.rootVerticalWritingMode = rootVerticalWritingMode;
  }

  double resolvedPx = 0.0;
  if (fs.hasMathExpr()) {
    const CssMathExprPtr bound =
        fs.mathExpr->bindDeclaringLengths(parentFontSizePx, rootFontSizePx, parentFontSizePx);
    resolvedPx = std::max(0.0, bound->evaluate(viewportBox, parentMetrics, LengthExtent::Mixed));
  } else if (fs.unit == Lengthd::Unit::Percent) {
    resolvedPx = fs.value / 100.0 * parentFontSizePx;
  } else if (fs.unit == Lengthd::Unit::Em) {
    resolvedPx = fs.value * parentFontSizePx;
  } else if (fs.unit == Lengthd::Unit::Rem) {
    resolvedPx = fs.value * rootFontSizePx;
  } else {
    resolvedPx = fs.toPixels(viewportBox, parentMetrics, Lengthd::Extent::Mixed);
  }
  return (std::isfinite(resolvedPx) && resolvedPx >= 0.0) ? resolvedPx : 0.0;
}

LineHeight ResolveLineHeightForFontSize(const Lengthd& lhLen, double resolvedPx,
                                        double rootFontSizePx) {
  if (lhLen.hasMathExpr()) {
    const CssMathExprPtr bound =
        lhLen.mathExpr->bindDeclaringLengths(resolvedPx, rootFontSizePx, resolvedPx);
    if (bound->isConstant()) {
      return LineHeight::Length(
          Lengthd(std::max(0.0, bound->evaluate(Box2d(), FontMetrics())), Lengthd::Unit::Px));
    }
    return LineHeight::Length(Lengthd::FromMathExpr(bound));
  }
  if (lhLen.unit == Lengthd::Unit::Percent) {
    return LineHeight::Length(Lengthd(lhLen.value / 100.0 * resolvedPx, Lengthd::Unit::Px));
  }
  if (lhLen.unit == Lengthd::Unit::Em) {
    return LineHeight::Length(Lengthd(lhLen.value * resolvedPx, Lengthd::Unit::Px));
  }
  if (lhLen.unit == Lengthd::Unit::Rem) {
    return LineHeight::Length(Lengthd(lhLen.value * rootFontSizePx, Lengthd::Unit::Px));
  }
  if (IsAbsoluteLengthUnit(lhLen.unit)) {
    return LineHeight::Length(
        Lengthd(lhLen.toPixels(Box2d(), FontMetrics(), Lengthd::Extent::Mixed), Lengthd::Unit::Px));
  }
  return LineHeight::Length(lhLen);
}

LineHeight ResolveLineHeightNumberForFontSize(const CssMathScalar& num, double resolvedPx,
                                              double rootFontSizePx) {
  if (num.isConstant()) {
    return LineHeight::Number(num.constantValue);
  }
  const CssMathExprPtr bound =
      num.expr->bindDeclaringLengths(resolvedPx, rootFontSizePx, resolvedPx);
  if (!bound->usesPercentage() && !bound->usesViewportUnit() && !bound->usesFontMetricUnit()) {
    FontMetrics metrics = FontMetrics::DefaultsWithFontSize(resolvedPx);
    metrics.rootFontSize = rootFontSizePx;
    return LineHeight::Number(bound->evaluate(Box2d(), metrics));
  }
  return LineHeight::Number(CssMathScalar::FromExpr(bound));
}

void ResolveStoredLineHeightForFontSize(Property<LineHeight, PropertyCascade::Inherit>& lineHeight,
                                        double resolvedPx, double effectiveRootFontSizePx) {
  const LineHeight* storedLh = lineHeight.getStoredValue();
  if (!storedLh || storedLh->ancestorHops != 0) {
    return;
  }
  if (storedLh->isLength()) {
    lineHeight.value =
        ResolveLineHeightForFontSize(storedLh->length, resolvedPx, effectiveRootFontSizePx);
  } else if (storedLh->isNumber() && !storedLh->number.isConstant()) {
    lineHeight.value =
        ResolveLineHeightNumberForFontSize(storedLh->number, resolvedPx, effectiveRootFontSizePx);
  }
}

Lengthd ResolveTextIndentForFontSize(const Lengthd& indent, double resolvedPx,
                                     double rootFontSizePx) {
  if (indent.hasMathExpr()) {
    const CssMathExprPtr bound =
        indent.mathExpr->bindDeclaringLengths(resolvedPx, rootFontSizePx, std::nullopt);
    if (!bound->usesPercentage() && !bound->usesViewportUnit() && !bound->usesFontMetricUnit()) {
      FontMetrics metrics = FontMetrics::DefaultsWithFontSize(resolvedPx);
      metrics.rootFontSize = rootFontSizePx;
      return Lengthd(bound->evaluate(Box2d(), metrics), Lengthd::Unit::Px);
    }
    return Lengthd::FromMathExpr(bound);
  }
  if (indent.unit == Lengthd::Unit::Em) {
    return Lengthd(indent.value * resolvedPx, Lengthd::Unit::Px);
  }
  if (indent.unit == Lengthd::Unit::Rem) {
    return Lengthd(indent.value * rootFontSizePx, Lengthd::Unit::Px);
  }
  if (!NeedsDeferredLayoutResolution(indent) && indent.unit != Lengthd::Unit::Px) {
    return Lengthd(indent.toPixels(Box2d(), FontMetrics(), Lengthd::Extent::Mixed),
                   Lengthd::Unit::Px);
  }
  return indent;
}

Lengthd ResolveFontSizeRelativeLength(const Lengthd& length, double resolvedPx,
                                      double rootFontSizePx) {
  if (length.hasMathExpr()) {
    const CssMathExprPtr bound =
        length.mathExpr->bindDeclaringLengths(resolvedPx, rootFontSizePx, std::nullopt);
    if (!bound->usesPercentage() && !bound->usesViewportUnit() && !bound->usesFontMetricUnit()) {
      FontMetrics metrics = FontMetrics::DefaultsWithFontSize(resolvedPx);
      metrics.rootFontSize = rootFontSizePx;
      return Lengthd(bound->evaluate(Box2d(), metrics), Lengthd::Unit::Px);
    }
    return Lengthd::FromMathExpr(bound);
  }
  if (length.unit == Lengthd::Unit::Em) {
    return Lengthd(length.value * resolvedPx, Lengthd::Unit::Px);
  }
  if (length.unit == Lengthd::Unit::Rem) {
    return Lengthd(length.value * rootFontSizePx, Lengthd::Unit::Px);
  }
  return length;
}

void ResolveStoredFontSizeRelativeLength(Property<Lengthd, PropertyCascade::Inherit>& property,
                                         double resolvedPx, double rootFontSizePx) {
  if (const Lengthd* stored = property.getStoredValue()) {
    property.value = ResolveFontSizeRelativeLength(*stored, resolvedPx, rootFontSizePx);
  }
}

void ResolveStoredFontSizeRelativeDasharray(
    Property<StrokeDasharray, PropertyCascade::Inherit>& property, double resolvedPx,
    double rootFontSizePx) {
  if (property.value.has_value()) {
    for (Lengthd& dash : *property.value) {
      dash = ResolveFontSizeRelativeLength(dash, resolvedPx, rootFontSizePx);
    }
  }
}

void ResolveCssGradientStopsForFontSize(std::vector<CssGradientStop>& stops, double resolvedPx,
                                        double rootFontSizePx) {
  for (CssGradientStop& stop : stops) {
    if (stop.position.has_value()) {
      stop.position = ResolveFontSizeRelativeLength(*stop.position, resolvedPx, rootFontSizePx);
    }
  }
}

void ResolveMaskImageLengthsForFontSize(std::vector<MaskImageSource>& sources, double resolvedPx,
                                        double rootFontSizePx) {
  for (MaskImageSource& source : sources) {
    if (auto* lin = std::get_if<CssLinearGradient>(&source.value)) {
      ResolveCssGradientStopsForFontSize(lin->stops, resolvedPx, rootFontSizePx);
    } else if (auto* rad = std::get_if<CssRadialGradient>(&source.value)) {
      if (rad->radiusX.has_value()) {
        rad->radiusX = ResolveFontSizeRelativeLength(*rad->radiusX, resolvedPx, rootFontSizePx);
      }
      if (rad->radiusY.has_value()) {
        rad->radiusY = ResolveFontSizeRelativeLength(*rad->radiusY, resolvedPx, rootFontSizePx);
      }
      rad->center.x.offset =
          ResolveFontSizeRelativeLength(rad->center.x.offset, resolvedPx, rootFontSizePx);
      rad->center.y.offset =
          ResolveFontSizeRelativeLength(rad->center.y.offset, resolvedPx, rootFontSizePx);
      ResolveCssGradientStopsForFontSize(rad->stops, resolvedPx, rootFontSizePx);
    }
  }
}

void ResolveMaskLengthsForFontSize(PropertyRegistry& properties, double resolvedPx,
                                   double rootFontSizePx) {
  if (properties.maskSize.value.has_value()) {
    for (MaskSize& size : *properties.maskSize.value) {
      if (size.width.has_value()) {
        size.width = ResolveFontSizeRelativeLength(*size.width, resolvedPx, rootFontSizePx);
      }
      if (size.height.has_value()) {
        size.height = ResolveFontSizeRelativeLength(*size.height, resolvedPx, rootFontSizePx);
      }
    }
  }
  if (properties.maskPosition.value.has_value()) {
    for (MaskPosition& pos : *properties.maskPosition.value) {
      pos.x.offset = ResolveFontSizeRelativeLength(pos.x.offset, resolvedPx, rootFontSizePx);
      pos.y.offset = ResolveFontSizeRelativeLength(pos.y.offset, resolvedPx, rootFontSizePx);
    }
  }
  if (properties.maskImage.value.has_value()) {
    ResolveMaskImageLengthsForFontSize(*properties.maskImage.value, resolvedPx, rootFontSizePx);
  }
}

}  // namespace

void PropertyRegistry::resolveFontSize(double parentFontSizePx, double rootFontSizePx,
                                       const Box2d& viewportBox, bool isRootElement,
                                       std::optional<double> parentLineHeightPx,
                                       std::optional<double> rootLineHeightPx,
                                       bool rootVerticalWritingMode,
                                       const FontMetrics* resolvedParentMetrics) {
  const double resolvedPx = ComputeResolvedFontSizePx(
      fontSize.get().value(), parentFontSizePx, rootFontSizePx, viewportBox, parentLineHeightPx,
      rootLineHeightPx, rootVerticalWritingMode, resolvedParentMetrics);
  fontSize.value = Lengthd(resolvedPx, Lengthd::Unit::Px);
  const double effectiveRootFontSizePx = isRootElement ? resolvedPx : rootFontSizePx;

  // Resolve declaring `em`/`%`/`rem` on `line-height` against this element's computed font-size so
  // descendants inherit the computed length (while unitless numbers inherit as multipliers).
  // Inherited length line-heights (`ancestorHops > 0`) were already resolved on their declaring
  // ancestor and keep both their bound length and inheritance provenance.
  if (lineHeight.state == PropertyState::Inherit ||
      lineHeight.state == PropertyState::ExplicitUnset) {
    lineHeight.set(lineHeight.get().value(), lineHeight.specificity);
  }
  ResolveStoredLineHeightForFontSize(lineHeight, resolvedPx, effectiveRootFontSizePx);

  const Lengthd indent = textIndent.get().value();
  if (textIndent.state == PropertyState::Inherit ||
      textIndent.state == PropertyState::ExplicitUnset) {
    // Missing ancestor values still compute to the initial value before descendants inherit.
    textIndent.set(indent, textIndent.specificity);
  }
  if (textIndentAncestorHops == 0) {
    textIndent.value = ResolveTextIndentForFontSize(indent, resolvedPx, effectiveRootFontSizePx);
  }

  // Inherited stroke and spacing lengths compute `em`/`rem` on the declaring element so
  // descendants with a different `font-size` inherit the computed length.
  ResolveStoredFontSizeRelativeLength(strokeWidth, resolvedPx, effectiveRootFontSizePx);
  ResolveStoredFontSizeRelativeLength(strokeDashoffset, resolvedPx, effectiveRootFontSizePx);
  ResolveStoredFontSizeRelativeDasharray(strokeDasharray, resolvedPx, effectiveRootFontSizePx);
  ResolveStoredFontSizeRelativeLength(letterSpacing, resolvedPx, effectiveRootFontSizePx);
  ResolveStoredFontSizeRelativeLength(wordSpacing, resolvedPx, effectiveRootFontSizePx);
  ResolveMaskLengthsForFontSize(*this, resolvedPx, effectiveRootFontSizePx);
}

void PropertyRegistry::resolveTextDecorationThickness(double rootFontSizePx) {
  const auto* stored = textDecorationThickness.getStoredValue();
  if (!stored || stored->kind != TextDecorationThickness::Kind::Length) {
    return;
  }
  FontMetrics metrics = FontMetrics::DefaultsWithFontSize(fontSize.get().value().value);
  metrics.rootFontSize = rootFontSizePx;
  if (stored->value.hasMathExpr()) {
    if (NeedsDeferredLayoutResolution(stored->value)) {
      TextDecorationThickness resolved = *stored;
      resolved.value = Lengthd::FromMathExpr(stored->value.mathExpr->bindDeclaringLengths(
          metrics.fontSize, metrics.rootFontSize, std::nullopt));
      textDecorationThickness.substitute(std::move(resolved));
      return;
    }
  } else if (NeedsDeferredLayoutResolution(stored->value)) {
    return;
  }
  const double pixels = stored->value.toPixels(Box2d(), metrics);
  TextDecorationThickness resolved = *stored;
  resolved.value = Lengthd(pixels, Lengthd::Unit::Px);
  textDecorationThickness.substitute(resolved);
}

void PropertyRegistry::resolveFontWeight(int parentFontWeight) {
  const int fw = fontWeight.get().value();
  if (fw == kFontWeightBolder) {
    // CSS Fonts Level 4 §2.5: bolder relative to inherited weight.
    int resolved;
    if (parentFontWeight < 350) {
      resolved = 400;
    } else if (parentFontWeight <= 550) {
      resolved = 700;
    } else {
      resolved = 900;
    }
    fontWeight.value = resolved;
  } else if (fw == kFontWeightLighter) {
    // CSS Fonts Level 4 §2.5: lighter relative to inherited weight.
    int resolved;
    if (parentFontWeight <= 550) {
      resolved = 100;
    } else if (parentFontWeight <= 750) {
      resolved = 400;
    } else {
      resolved = 700;
    }
    fontWeight.value = resolved;
  }
}

void PropertyRegistry::resolveFontStretch(int parentFontStretch) {
  const int fs = fontStretch.get().value();
  if (fs == kFontStretchNarrower) {
    // Move one step narrower, clamped to UltraCondensed.
    int resolved = parentFontStretch - 1;
    if (resolved < static_cast<int>(FontStretch::UltraCondensed)) {
      resolved = static_cast<int>(FontStretch::UltraCondensed);
    }
    fontStretch.value = resolved;
  } else if (fs == kFontStretchWider) {
    // Move one step wider, clamped to UltraExpanded.
    int resolved = parentFontStretch + 1;
    if (resolved > static_cast<int>(FontStretch::UltraExpanded)) {
      resolved = static_cast<int>(FontStretch::UltraExpanded);
    }
    fontStretch.value = resolved;
  }
}

std::ostream& operator<<(std::ostream& os, const PropertyRegistry& registry) {
  os << "PropertyRegistry {\n";

  // const_cast avoids unnecessary code duplication for `allProperties()` for a debug
  // codepath. NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  const auto resultProperties = const_cast<PropertyRegistry&>(registry).allProperties();
  PropertyRegistry::forEachProperty<0, PropertyRegistry::numProperties()>(
      [&os, &resultProperties](auto i) {
        const auto& property = std::get<i.value>(resultProperties);
        if (property.isSpecified()) {
          os << "  " << property << std::endl;
        }
      });

  return os << "}\n";
}

}  // namespace donner::svg

#if defined(DONNER_APPLE_PENDING_PROPERTY_MINSIZE)
#undef DONNER_APPLE_PENDING_PROPERTY_MINSIZE
#endif

#if defined(DONNER_APPLE_PROPERTY_MINSIZE)
#pragma clang attribute pop
#undef DONNER_APPLE_PROPERTY_MINSIZE
#endif
