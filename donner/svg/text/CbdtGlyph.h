#pragma once
/// @file
/// Bounded OpenType `CBLC` + `CBDT` PNG bitmap glyph inspection and decoding.

#include <cstddef>
#include <optional>

#include "donner/svg/text/TextBackend.h"

namespace donner::svg {

class FontManager;

/// Query one supported `CBLC`/`CBDT` PNG glyph without materializing its pixels.
[[nodiscard]] std::optional<TextBackend::BitmapGlyphMetrics> CbdtGlyphMetrics(
    const FontManager& manager, FontHandle font, int glyphIndex, float requestedScale);

/// Decode a `CBLC`/`CBDT` PNG glyph only after its current metrics match the admitted values.
[[nodiscard]] std::optional<TextBackend::BitmapGlyph> DecodeCbdtGlyph(
    const FontManager& manager, FontHandle font, int glyphIndex, float requestedScale,
    const TextBackend::BitmapGlyphMetrics& admitted, std::size_t maximumRgbaBytes);

}  // namespace donner::svg
