#pragma once
/// @file
/// Bounded OpenType `sbix` PNG glyph inspection and decoding.

#include <cstddef>
#include <optional>

#include "donner/svg/text/TextBackend.h"

namespace donner::svg {

class FontManager;

/// Query one supported sbix PNG glyph without materializing its pixels.
[[nodiscard]] std::optional<TextBackend::BitmapGlyphMetrics> SbixGlyphMetrics(
    const FontManager& manager, FontHandle font, int glyphIndex, float requestedScale);

/// Decode an sbix PNG only after its current metrics match the independently admitted values.
[[nodiscard]] std::optional<TextBackend::BitmapGlyph> DecodeSbixGlyph(
    const FontManager& manager, FontHandle font, int glyphIndex, float requestedScale,
    const TextBackend::BitmapGlyphMetrics& admitted, std::size_t maximumRgbaBytes);

}  // namespace donner::svg
