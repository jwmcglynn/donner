#pragma once
/// @file

#include <optional>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/base/RcString.h"
#include "donner/svg/core/LengthAdjust.h"

namespace donner::svg::components {

/**
 * Defines the start of a text element, which may have other text elements as children. Created on
 * each \ref xml_text, \ref xml_tspan, and \ref xml_textPath element.
 */
struct TextComponent {
  /// Text content.
  RcString text;

  /// Direct text chunks between child elements, in DOM order.
  ///
  /// Chunk 0 is the text before the first child element, chunk 1 is the text between the first
  /// and second child elements, and so on. Empty chunks are preserved so mixed text and element
  /// content can be reconstructed in order during layout.
  SmallVector<RcString, 1> textChunks;

  /// Override for the text length. If empty, the property is not set.
  std::optional<Lengthd> textLength;

  /// How to adjust the text length, either by adding spacing between glyphs or stretching the
  /// glyphs themselves.
  LengthAdjust lengthAdjust = LengthAdjust::Default;
};

/**
 * Active SMIL animation override for a text content element's `lengthAdjust` attribute. An animated
 * `textLength` depends on where the text is used, so the text engine samples it during layout.
 */
struct AnimatedTextComponent {
  std::optional<LengthAdjust> lengthAdjust;  ///< Animated `lengthAdjust` override, if active.
};

/**
 * Return the presented `lengthAdjust` for \p entity, overlaying any active
 * \ref AnimatedTextComponent override onto \ref TextComponent.
 */
inline LengthAdjust PresentedLengthAdjust(const Registry& registry, Entity entity) {
  if (const auto* animated = registry.try_get<AnimatedTextComponent>(entity);
      animated && animated->lengthAdjust.has_value()) {
    return *animated->lengthAdjust;
  }
  const auto* base = registry.try_get<TextComponent>(entity);
  return base ? base->lengthAdjust : LengthAdjust::Default;
}

}  // namespace donner::svg::components
