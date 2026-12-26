#pragma once
/// @file
/// Bounded OpenType `COLR` (v0 and solid/transformed v1 subset) + `CPAL` glyph inspection.

#include <optional>
#include <vector>

#include "donner/base/Transform.h"
#include "donner/css/Color.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::svg {

/// One vector outline layer resolved from an OpenType `COLR` + `CPAL` color glyph.
struct ColrGlyphLayer {
  /// Glyph ID in the same font whose outline is filled for this layer.
  int glyphIndex = 0;

  /// Layer color from `CPAL` palette 0, or `std::nullopt` when palette index `0xFFFF` selects the
  /// host text's foreground fill color.
  std::optional<css::RGBA> color;

  /// Alpha multiplier from COLR v1 `PaintSolid` (`F2DOT14`) when \ref color is `std::nullopt`.
  double foregroundAlpha = 1.0;

  /// Optional transform mapping layer-glyph design units to base-glyph design units (identity for
  /// COLR v0).
  Transform2d glyphFromLayer;
};

/// Resolve the paint layers for one glyph from a validated font's `COLR` and `CPAL` tables.
///
/// Returns `std::nullopt` when the font has no usable `COLR`/`CPAL` tables, the glyph has no color
/// entry, or the color record exceeds safety bounds or uses an unsupported COLR v1 paint format.
[[nodiscard]] std::optional<std::vector<ColrGlyphLayer>> QueryColrGlyphLayers(
    const FontManager& manager, FontHandle font, int glyphIndex);

}  // namespace donner::svg
