#pragma once
/// @file

#include <optional>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/svg/components/layout/SizedElementComponent.h"

namespace donner::svg::components {

/**
 * Stores unique parameters for the \ref xml_symbol element.
 *
 * refX and refY provide a reference point (if needed) when the symbol is instantiated by a \ref
 * xml_use element. Per SVG2 they accept a `<length>` (including percentages, which resolve against
 * the symbol's viewBox at layout time) or a keyword that maps to a percentage: refX
 * left/center/right -> 0%/50%/100%, refY top/center/bottom -> 0%/50%/100%.
 */
struct SymbolComponent {
  Lengthd refX;  //!< The reference x coordinate. Defaults to 0 (no unit).
  Lengthd refY;  //!< The reference y coordinate. Defaults to 0 (no unit).

  /// The properties of the sized element, `x`, `y`, `width`, `height`.
  SizedElementProperties properties;
};

/**
 * Active SMIL animation overrides for a \ref xml_symbol element's `refX` and `refY` attributes.
 */
struct AnimatedSymbolComponent {
  std::optional<Lengthd> refX;  ///< Animated `refX` override, if active.
  std::optional<Lengthd> refY;  ///< Animated `refY` override, if active.
};

/**
 * Return the base \ref SymbolComponent for \p entity overlaid with any active
 * \ref AnimatedSymbolComponent values.
 */
inline std::optional<SymbolComponent> PresentedSymbolComponent(const Registry& registry,
                                                               Entity entity) {
  const auto* base = registry.try_get<SymbolComponent>(entity);
  if (!base) {
    return std::nullopt;
  }
  SymbolComponent result = *base;
  if (const auto* animated = registry.try_get<AnimatedSymbolComponent>(entity)) {
    result.refX = animated->refX.value_or(result.refX);
    result.refY = animated->refY.value_or(result.refY);
  }
  return result;
}

}  // namespace donner::svg::components
