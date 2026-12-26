#include "donner/svg/components/shape/RectComponent.h"

#include <array>
#include <string_view>

#include "donner/base/CompileTimeMap.h"
#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/parser/LengthPercentageParser.h"

namespace donner::svg::components {
namespace {

using RectPresentationAttributeParseFn = std::optional<ParseDiagnostic> (*)(
    RectProperties& properties, const parser::PropertyParseFnParams& params);

/// Parses `width` or `height` of a rect, where `auto` is zero.
ParseResult<Lengthd> ParseRectDimension(const parser::PropertyParseFnParams& params) {
  return parser::ParseNonNegativeLengthOrAuto(params).map<Lengthd>(
      [](std::optional<Lengthd> value) { return value.value_or(Lengthd()); });
}

constexpr std::array<std::pair<std::string_view, RectPresentationAttributeParseFn>, 6>
    kPropertyEntries{{
        {"x",
         [](RectProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(
               params,
               [](const parser::PropertyParseFnParams& params) {
                 return parser::ParseLengthPercentage(params.components(), params.allowUserUnits());
               },
               &properties.x);
         }},
        {"y",
         [](RectProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(
               params,
               [](const parser::PropertyParseFnParams& params) {
                 return parser::ParseLengthPercentage(params.components(), params.allowUserUnits());
               },
               &properties.y);
         }},
        {"width",
         [](RectProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(params, ParseRectDimension, &properties.width);
         }},
        {"height",
         [](RectProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(params, ParseRectDimension, &properties.height);
         }},
        {"rx",
         [](RectProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(params, parser::ParseNonNegativeLengthOrAuto, &properties.rx);
         }},
        {"ry",
         [](RectProperties& properties, const parser::PropertyParseFnParams& params) {
           return Parse(params, parser::ParseNonNegativeLengthOrAuto, &properties.ry);
         }},
    }};

DONNER_CONSTEXPR_MAP auto kProperties = makeCompileTimeMap(kPropertyEntries);

}  // namespace

ComputedRectComponent::ComputedRectComponent(
    const RectProperties& inputProperties,
    const std::map<RcString, parser::UnparsedProperty>& unparsedProperties,
    ParseWarningSink& warningSink)
    : properties(inputProperties) {
  for (const auto& [name, property] : unparsedProperties) {
    const std::string_view propertyName(name);
    const auto params =
        parser::PropertyParseFnParams::Create(property, parser::PropertyParseBehavior::Default);
    const RectPresentationAttributeParseFn* parseFn = kProperties.find(propertyName);
    if (!parseFn) {
      continue;
    }
    if (std::optional<ParseDiagnostic> maybeError = (*parseFn)(properties, params)) {
      warningSink.add(std::move(maybeError.value()));
    }
  }
}

ParseResult<bool> ParseRectPresentationAttribute(EntityHandle handle, std::string_view name,
                                                 const parser::PropertyParseFnParams& params) {
  const RectPresentationAttributeParseFn* parseFn = kProperties.find(name);
  if (parseFn != nullptr) {
    RectProperties& properties = handle.get_or_emplace<RectComponent>().properties;
    auto maybeError = (*parseFn)(properties, params);
    if (maybeError) {
      return std::move(maybeError).value();
    } else {
      // Property found and parsed successfully. Drop stale computed geometry so
      // on-demand readers (computedSpline, worldBounds, editor overlay chrome)
      // see the new values - matching SVGRectElement::invalidate().
      handle.remove<ComputedRectComponent>();
      handle.remove<ComputedPathComponent>();
      return true;
    }
  }

  return false;
}

}  // namespace donner::svg::components
