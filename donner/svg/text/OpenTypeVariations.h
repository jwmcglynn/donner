#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "donner/base/Path.h"
#include "donner/svg/core/FontVariationSettings.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::svg {

/// Return the requested coordinates that \p font can apply: the axes its `fvar` table declares,
/// clamped to their ranges.
///
/// Two requests with equal results draw the same instance. A static face returns an empty list. A
/// face whose `fvar` table is malformed or unsupported returns \p requested unchanged, because the
/// text backends may read such a table differently.
FontVariationSettings AppliedFontVariations(const FontManager& manager, FontHandle font,
                                            const FontVariationSettings& requested);

/// Decode a bounded TrueType `gvar` outline at the requested variation coordinates.
///
/// Returns nullopt when the face is not a supported variable TrueType face or any required table
/// is malformed. An empty Path is a successfully decoded empty glyph.
std::optional<Path> DecodeVariableTrueTypeOutline(const FontManager& manager, FontHandle font,
                                                  int glyphIndex, float scale,
                                                  const FontVariationSettings& settings);

/// Return the `HVAR` horizontal advance adjustment in font units for one glyph.
///
/// Returns nullopt when no supported, valid adjustment is available. Callers retain the base
/// `hmtx` advance in that case.
std::optional<double> VariableHorizontalAdvanceDelta(const FontManager& manager, FontHandle font,
                                                     int glyphIndex,
                                                     const FontVariationSettings& settings);

/// Return a varied pair adjustment only when both glyphs use the same supported variable instance.
///
/// Supports bounded `GPOS` PairPos formats 1 and 2 with an optional VariationIndex XAdvDevice
/// resolved through GDEF's ItemVariationStore. Each glyph must also have a readable HVAR advance
/// and a supported simple `glyf`/`gvar` outline. Composite glyphs and unsupported pair, metric or
/// outline formats return nullopt so callers retain the default pair adjustment with the default
/// outlines and advances. Only trusted font data is admitted.
std::optional<double> CoherentVariablePairAdvanceAdjustment(const FontManager& manager,
                                                            FontHandle font, int leftGlyph,
                                                            int rightGlyph,
                                                            const FontVariationSettings& settings);

/// Return the varied pair adjustment after the caller admitted both glyph instances coherently.
std::optional<double> VariablePairAdvanceAdjustmentForCoherentGlyphs(
    const FontManager& manager, FontHandle font, int leftGlyph, int rightGlyph,
    const FontVariationSettings& settings);

/// Return the varied advance only when the simple backend can render the same glyph instance.
///
/// Valid variable formats the simple backend does not implement fall back coherently to the
/// default outline and default advance.
std::optional<double> CoherentVariableHorizontalAdvanceDelta(const FontManager& manager,
                                                             FontHandle font, int glyphIndex,
                                                             const FontVariationSettings& settings);

/// Decode a varied outline only when its horizontal metrics use the same glyph instance.
///
/// The simple tier varies simple `glyf` outlines paired with a readable `HVAR` advance. Composite
/// `glyf`, CFF2, and TrueType instances that require `gvar` phantom metrics return null so the
/// caller uses both the default outline and default advance. Font-wide MVAR and vertical VVAR
/// metrics also remain at the default instance because the current metric API carries no variation
/// coordinates.
std::optional<Path> DecodeCoherentVariableTrueTypeOutline(const FontManager& manager,
                                                          FontHandle font, int glyphIndex,
                                                          float scale,
                                                          const FontVariationSettings& settings);

/// Return the predecode work bound for a coherent simple-backend variable glyph instance.
std::optional<FontManager::GlyphOutlineComplexity> CoherentVariableGlyphOutlineComplexity(
    const FontManager& manager, FontHandle font, int glyphIndex,
    const FontVariationSettings& settings);

/// Work FreeType does with a face's font-wide variation tables.
struct FontVariationWork {
  /// Work for each change of coordinates: mapping them through `avar` and adjusting the font-wide
  /// metrics that `MVAR` lists.
  std::size_t coordinateChange = 0;
  /// Work to adjust the metrics of one glyph from `HVAR` and `VVAR`.
  std::size_t glyphMetrics = 0;
};

/// Measure the font-wide variation work of a face from its tables, independently of coordinates.
///
/// Returns nullopt when loading the tables or one change of coordinates exceeds
/// \ref fonts::kMaximumGlyphOutlineWork, or when the tables cannot be read.
std::optional<FontVariationWork> MeasureFontVariationWork(const FontManager& manager,
                                                          FontHandle font);

/// Return the work FreeType does to apply `gvar` data while it loads one glyph, including every
/// component of a composite glyph.
///
/// Returns nullopt when the work exceeds \ref fonts::kMaximumGlyphOutlineWork or cannot be read.
/// @param manager Owner of the font tables.
/// @param font Validated TrueType face.
/// @param glyphIndex Glyph to load.
/// @param normalized The face's current normalized 16.16 coordinates, one for each axis.
/// @param metricsWork \ref FontVariationWork::glyphMetrics, added for the glyph and each component.
std::optional<std::size_t> VariableGlyphLoadWork(const FontManager& manager, FontHandle font,
                                                 int glyphIndex,
                                                 std::span<const std::int32_t> normalized,
                                                 std::size_t metricsWork);

}  // namespace donner::svg
