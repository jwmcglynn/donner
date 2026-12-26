#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/svg/core/LengthAdjust.h"

namespace donner::svg::components {

/**
 * Defines the start of a text element, which may have other text elements as children. Created on
 * each \ref xml_text, \ref xml_tspan, and \ref xml_textPath element.
 */
struct TextComponent {
  /// Text content.
  RcString text;

  /// Direct text in DOM order, split into chunks at child elements. The
  /// \ref TextChunkPositionComponent of a child element tells which chunk comes after it.
  ///
  /// After a parse, chunk 0 is the text before the first child element, chunk 1 is the text between
  /// the first and second child elements, and so on, with empty chunks where there is no text. Text
  /// and CDATA nodes with no element between them share a chunk, also when a comment separates
  /// them. Inserting or removing child elements changes positions and can leave several chunks, or
  /// none, between two of them.
  SmallVector<RcString, 1> textChunks;

  /**
   * Append direct text to the chunk after the last child element.
   *
   * @param value Text that follows the current direct text, with no child element between them.
   */
  void appendToLastChunk(std::string_view value) {
    if (textChunks.empty()) {
      textChunks.emplace_back(value);
    } else if (textChunks.back().empty()) {
      textChunks.back() = RcString(value);
    } else {
      textChunks.back() = RcString(textChunks.back() + value);
    }
  }

  /// Start the chunk that follows a child element.
  void beginChunkAfterChild() {
    if (textChunks.empty()) {
      textChunks.emplace_back(RcString());
    }
    textChunks.emplace_back(RcString());
  }

  /// Override for the text length. If empty, the property is not set.
  std::optional<Lengthd> textLength;

  /// How to adjust the text length, either by adding spacing between glyphs or stretching the
  /// glyphs themselves.
  LengthAdjust lengthAdjust = LengthAdjust::Default;

  /// Chunks that lie between the same two child elements are joined once there are this many
  /// chunks. Each join sets it to twice the chunks that are left, so repeated changes stay bounded
  /// and cheap. 32 bits fit into the padding after \ref lengthAdjust.
  std::uint32_t joinChunksAt = 16;
};

/**
 * Where a child element splits the direct text of its parent. Set on children of elements with a
 * \ref TextComponent.
 */
struct TextChunkPositionComponent {
  std::size_t firstChunkAfter = 0;  ///< Index of the first chunk after the child element.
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

DONNER_DECLARE_ECS_STORAGE_EXTERN(::donner::svg::components::TextComponent)
