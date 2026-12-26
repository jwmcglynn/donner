#pragma once
/// @file
/// Internal bridge letting the editor apply transient per-frame transform previews without
/// touching document source text or including ECS component headers.

#include <cstdint>

#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg::internal {

/// Classification of the winning `transform` declaration on an element.
enum class CssTransformCascade : std::uint8_t {
  None,       ///< No CSS/inline-style `transform` winner (presentation attribute or unset).
  Normal,     ///< Winning CSS rule or inline-style `transform` without `!important`.
  Important,  ///< Winning CSS rule or inline-style `transform` marked `!important`.
};

/// Apply a transient parent-space transform override to \p element without mutating document
/// source text, and invalidate layout and render-tree caches.
void SetTransientElementTransform(const SVGElement& element, const Transform2d& parentFromEntity);

/// Clear any transient override-specificity transform on \p element, restore its authored
/// `transform` presentation attribute at presentation specificity if present, and invalidate
/// layout and render-tree caches.
void ClearTransientElementTransform(const SVGElement& element);

/// Classify \p element's winning `transform` declaration in one style computation.
[[nodiscard]] CssTransformCascade ClassifyCssCascadedTransform(const SVGElement& element);

/// Return true when \p element's computed style contains a `transform` declaration from a CSS
/// rule or inline `style` attribute (rather than the `transform` presentation attribute).
[[nodiscard]] bool HasCssCascadedTransform(const SVGElement& element);

}  // namespace donner::svg::internal
