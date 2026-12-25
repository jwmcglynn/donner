#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

#include <cstddef>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/svg/parser/CssAttributeValue.h"
#include "donner/svg/properties/PropertyParsing.h"

namespace donner::svg::components {

namespace {

template <typename T, std::size_t N>
T KeywordOrInitial(std::string_view value, const std::pair<std::string_view, T> (&keywords)[N],
                   T initial) {
  const RcString text = parser::KeywordText(value);
  for (const auto& [keyword, result] : keywords) {
    if (text == keyword) {
      return result;
    }
  }
  return initial;
}

}  // namespace

FECompositeComponent::Operator FECompositeComponent::OperatorFromAttribute(std::string_view value) {
  static constexpr std::pair<std::string_view, Operator> kKeywords[] = {
      {"over", Operator::Over},
      {"in", Operator::In},
      {"out", Operator::Out},
      {"atop", Operator::Atop},
      {"xor", Operator::Xor},
      {"lighter", Operator::Lighter},
      {"arithmetic", Operator::Arithmetic},
  };
  return KeywordOrInitial(value, kKeywords, FECompositeComponent().op);
}

FEBlendComponent::Mode FEBlendComponent::ModeFromAttribute(std::string_view value) {
  static constexpr std::pair<std::string_view, Mode> kKeywords[] = {
      {"normal", Mode::Normal},
      {"multiply", Mode::Multiply},
      {"screen", Mode::Screen},
      {"overlay", Mode::Overlay},
      {"darken", Mode::Darken},
      {"lighten", Mode::Lighten},
      {"color-dodge", Mode::ColorDodge},
      {"color-burn", Mode::ColorBurn},
      {"hard-light", Mode::HardLight},
      {"soft-light", Mode::SoftLight},
      {"difference", Mode::Difference},
      {"exclusion", Mode::Exclusion},
      {"hue", Mode::Hue},
      {"saturation", Mode::Saturation},
      {"color", Mode::Color},
      {"luminosity", Mode::Luminosity},
  };
  return KeywordOrInitial(value, kKeywords, FEBlendComponent().mode);
}

ParseResult<bool> ParseFeFloodPresentationAttribute(EntityHandle handle, std::string_view name,
                                                    const parser::PropertyParseFnParams& params) {
  auto& comp = handle.get_or_emplace<FEFloodComponent>();
  if (name == "flood-color") {
    if (auto maybeError = Parse(
            params,
            [](const parser::PropertyParseFnParams& params) {
              return css::parser::ColorParser::Parse(params.components());
            },
            &comp.floodColor)) {
      return std::move(maybeError.value());
    }
    return true;
  } else if (name == "flood-opacity") {
    if (auto maybeError = Parse(
            params,
            [](const parser::PropertyParseFnParams& params) {
              return parser::ParseAlphaValue(params.components());
            },
            &comp.floodOpacity)) {
      return std::move(maybeError.value());
    }
    return true;
  }
  return false;
}

ParseResult<bool> ParseFeDropShadowPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params) {
  auto& comp = handle.get_or_emplace<FEDropShadowComponent>();
  if (name == "flood-color") {
    if (auto maybeError = Parse(
            params,
            [](const parser::PropertyParseFnParams& params) {
              return css::parser::ColorParser::Parse(params.components());
            },
            &comp.floodColor)) {
      return std::move(maybeError.value());
    }
    return true;
  } else if (name == "flood-opacity") {
    if (auto maybeError = Parse(
            params,
            [](const parser::PropertyParseFnParams& params) {
              return parser::ParseAlphaValue(params.components());
            },
            &comp.floodOpacity)) {
      return std::move(maybeError.value());
    }
    return true;
  }
  return false;
}

ParseResult<bool> ParseFeDiffuseLightingPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params) {
  if (name == "lighting-color") {
    auto& comp = handle.get_or_emplace<FEDiffuseLightingComponent>();
    if (auto maybeError = Parse(
            params,
            [](const parser::PropertyParseFnParams& params) {
              return css::parser::ColorParser::Parse(params.components());
            },
            &comp.lightingColor)) {
      return std::move(maybeError.value());
    }
    return true;
  }
  return false;
}

ParseResult<bool> ParseFeSpecularLightingPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params) {
  if (name == "lighting-color") {
    auto& comp = handle.get_or_emplace<FESpecularLightingComponent>();
    if (auto maybeError = Parse(
            params,
            [](const parser::PropertyParseFnParams& params) {
              return css::parser::ColorParser::Parse(params.components());
            },
            &comp.lightingColor)) {
      return std::move(maybeError.value());
    }
    return true;
  }
  return false;
}

}  // namespace donner::svg::components
