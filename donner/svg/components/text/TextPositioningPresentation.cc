#include "donner/svg/components/text/TextPositioningPresentation.h"

#include <string_view>
#include <utility>

#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/parser/TextPositionListParser.h"

namespace donner::svg::components {

namespace {

/// Invalidate the enclosing text root's cached layout. Positioning attributes also feed
/// \ref ComputedTextComponent (per-character x/y/dx/dy/rotate lists), so that is dropped too.
void InvalidateTextRootLayout(EntityHandle handle) {
  const Entity textRoot = InvalidateTextLayout(handle);
  if (textRoot != entt::null) {
    handle.registry()->remove<ComputedTextComponent>(textRoot);
  }
}

}  // namespace

ParseResult<bool> ParseTextPositioningPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params) {
  const bool isX = name == "x";
  const bool isY = name == "y";
  const bool isDx = name == "dx";
  const bool isDy = name == "dy";
  const bool isRotate = name == "rotate";
  if (!isX && !isY && !isDx && !isDy && !isRotate) {
    return false;
  }

  // These are attribute-only inputs (not CSS properties), so only the raw
  // attribute-value form is handled.
  const std::string_view* rawValue = std::get_if<std::string_view>(&params.valueOrComponents);
  if (rawValue == nullptr) {
    return false;
  }

  if (isRotate) {
    auto list = svg::parser::ParseTextRotateList(*rawValue);
    if (list.hasError()) {
      return std::move(list).error();
    }
    handle.get_or_emplace<TextPositioningComponent>().rotateDegrees = std::move(list).result();
  } else {
    auto list = svg::parser::ParseTextLengthList(*rawValue);
    if (list.hasError()) {
      return std::move(list).error();
    }
    const auto field = isX    ? &TextPositioningComponent::x
                       : isY  ? &TextPositioningComponent::y
                       : isDx ? &TextPositioningComponent::dx
                              : &TextPositioningComponent::dy;
    handle.get_or_emplace<TextPositioningComponent>().*field = std::move(list).result();
  }

  InvalidateTextRootLayout(handle);
  return true;
}

}  // namespace donner::svg::components
