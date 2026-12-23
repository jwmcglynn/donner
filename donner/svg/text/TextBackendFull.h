#pragma once
/// @file

#include <functional>
#include <optional>

#include "donner/svg/text/TextBackend.h"

struct hb_font_t;

namespace donner::svg {

/**
 * HarfBuzz + FreeType font backend.
 *
 * Provides full OpenType shaping (GSUB/GPOS), variation-aware FreeType outlines and HarfBuzz
 * shaping, cursive script detection, native small-caps queries, and bitmap glyph extraction
 * (sbix and CBDT/CBLC).
 */
class TextBackendFull final : public TextBackend {
public:
  /// Construct a full text backend using the provided font manager and ECS registry.
  TextBackendFull(FontManager& fontManager, Registry& registry);
  ~TextBackendFull() override;

  // Non-copyable (owns HarfBuzz/FreeType resources).
  TextBackendFull(const TextBackendFull&) = delete;
  TextBackendFull& operator=(const TextBackendFull&) = delete;

  FontVMetrics fontVMetrics(FontHandle font) const override;
  float scaleForPixelHeight(FontHandle font, float pixelHeight) const override;
  float scaleForEmToPixels(FontHandle font, float pixelHeight) const override;
  std::optional<UnderlineMetrics> underlineMetrics(FontHandle font) const override;
  std::optional<UnderlineMetrics> strikeoutMetrics(FontHandle font) const override;
  std::optional<SubSuperMetrics> subSuperMetrics(FontHandle font) const override;
  Path glyphOutline(FontHandle font, int glyphIndex, float scale) const override;
  Path glyphOutline(FontHandle font, int glyphIndex, float scale,
                    bool allowSyntheticOblique) const override;
  Path glyphOutlineWithVariations(FontHandle font, int glyphIndex, float scale,
                                  bool allowSyntheticOblique,
                                  const FontVariationSettings& variations) const override;
  std::optional<FontManager::GlyphOutlineComplexity> variableGlyphOutlineComplexity(
      FontHandle font, int glyphIndex, const FontVariationSettings& variations) const override;
  bool isBitmapOnly(FontHandle font) const override;
  bool isCursive(uint32_t codepoint) const override;
  bool hasSmallCapsFeature(FontHandle font) const override;
  bool supportsComplexShaping() const override { return true; }
  uint32_t singleConcreteScript(std::string_view text) const override;
  bool hasSmallCapsFeatureForRun(FontHandle font, std::string_view text, size_t offset,
                                 size_t length, bool vertical, TextOrientation orientation,
                                 const ShapingContext* context) const override;
  std::optional<BitmapGlyph> bitmapGlyph(FontHandle font, int glyphIndex,
                                         float scale) const override;
  std::optional<BitmapGlyphMetrics> bitmapGlyphMetrics(FontHandle font, int glyphIndex,
                                                       float scale) const override;
  std::optional<BitmapGlyph> bitmapGlyph(FontHandle font, int glyphIndex, float scale,
                                         const BitmapGlyphMetrics& admitted,
                                         std::size_t maximumRgbaBytes) const override;
  ShapedRun shapeRun(FontHandle font, float fontSizePx, std::string_view spanText,
                     size_t byteOffset, size_t byteLength, bool isVertical, FontVariant fontVariant,
                     bool forceLogicalOrder) const override;
  ShapedRun shapeRun(FontHandle font, float fontSizePx, std::string_view spanText,
                     size_t byteOffset, size_t byteLength, bool isVertical,
                     TextOrientation textOrientation, FontVariant fontVariant,
                     bool forceLogicalOrder) const override;
  ShapedRun shapeRunNoKerning(FontHandle font, float fontSizePx, std::string_view spanText,
                              size_t byteOffset, size_t byteLength, bool isVertical,
                              FontVariant fontVariant, bool forceLogicalOrder) const override;
  ShapedRun shapeRunNoKerning(FontHandle font, float fontSizePx, std::string_view spanText,
                              size_t byteOffset, size_t byteLength, bool isVertical,
                              TextOrientation textOrientation, FontVariant fontVariant,
                              bool forceLogicalOrder) const override;
  ShapedRun shapeRunInContext(FontHandle font, float fontSizePx, std::string_view spanText,
                              const ShapingContext& context, size_t byteOffset, size_t byteLength,
                              bool isVertical, TextOrientation textOrientation,
                              FontVariant fontVariant, bool kerning) const override;
  ShapedRun shapeRunWithVariations(FontHandle font, float fontSizePx, std::string_view spanText,
                                   size_t byteOffset, size_t byteLength, bool isVertical,
                                   TextOrientation textOrientation, FontVariant fontVariant,
                                   bool forceLogicalOrder,
                                   const VariationRequest& variations) const override;
  ShapedRun shapeRunNoKerningWithVariations(FontHandle font, float fontSizePx,
                                            std::string_view spanText, size_t byteOffset,
                                            size_t byteLength, bool isVertical,
                                            TextOrientation textOrientation,
                                            FontVariant fontVariant, bool forceLogicalOrder,
                                            const VariationRequest& variations) const override;
  ShapedRun shapeRunInContextWithVariations(
      FontHandle font, float fontSizePx, std::string_view spanText, const ShapingContext& context,
      size_t byteOffset, size_t byteLength, bool isVertical, TextOrientation textOrientation,
      FontVariant fontVariant, bool kerning, const VariationRequest& variations) const override;
  double crossSpanKern(FontHandle prevFont, float prevSizePx, FontHandle curFont, float curSizePx,
                       uint32_t prevCodepoint, uint32_t curCodepoint,
                       bool isVertical) const override;
  double crossSpanKern(FontHandle prevFont, float prevSizePx, FontHandle curFont, float curSizePx,
                       uint32_t prevCodepoint, uint32_t curCodepoint, bool isVertical,
                       TextOrientation textOrientation) const override;

  /// Whether the HarfBuzz/FreeType glyph-load flags suppress embedded bitmap strikes.
  ///
  /// This narrow test seam verifies that document-provided fonts cannot make HarfBuzz metric
  /// callbacks decode embedded bitmap strikes.
  [[nodiscard]] bool embeddedBitmapLoadingDisabledForTesting(FontHandle font) const;

  /// Total bytes of shaping context scanned to detect direction and script, a test seam that
  /// bounds the work shaping a chunk's ranges in context does.
  [[nodiscard]] std::size_t detectedContextBytesForTesting() const { return detectedContextBytes_; }

  /// Total range bytes actually supplied to shaping, including fallback and analysis calls.
  [[nodiscard]] std::size_t shapedBytesForTesting() const { return shapedBytes_; }

  /// Number of admitted untrusted-font vertical-origin parent callbacks.
  [[nodiscard]] std::size_t delegatedVerticalOriginCallsForTesting() const {
    return delegatedVerticalOriginCalls_;
  }
  /// Number of admitted untrusted-font vertical-advance parent callbacks.
  [[nodiscard]] std::size_t delegatedVerticalAdvanceCallsForTesting() const {
    return delegatedVerticalAdvanceCalls_;
  }

  /// Whether FreeType sees hinting control value variations (`cvar`) in this face.
  [[nodiscard]] bool appliesControlValueVariationsForTesting(FontHandle font) const;

  /// Total font-wide work of this untrusted face's coordinate changes.
  [[nodiscard]] std::size_t coordinateChangeWorkForTesting(FontHandle font) const;

  /// Number of admitted glyph loads that apply variation data from an untrusted font.
  [[nodiscard]] std::size_t variableGlyphLoadsForTesting() const { return variableGlyphLoads_; }

  double crossSpanKern(FontHandle previousFont, float previousSize, FontHandle currentFont,
                       float currentSize, uint32_t previousCodepoint, uint32_t currentCodepoint,
                       bool vertical, TextOrientation orientation,
                       const ShapingContext& context) const override;
  double crossSpanKernWithVariations(FontHandle previousFont, float previousSize,
                                     FontHandle currentFont, float currentSize,
                                     uint32_t previousCodepoint, uint32_t currentCodepoint,
                                     bool vertical, TextOrientation orientation,
                                     const ShapingContext* context,
                                     const VariationRequest& variations) const override;

private:
  double crossSpanKernImpl(FontHandle previousFont, float previousSize, FontHandle currentFont,
                           float currentSize, uint32_t previousCodepoint, uint32_t currentCodepoint,
                           bool vertical, TextOrientation orientation,
                           const ShapingContext* context,
                           const VariationRequest* variations = nullptr) const;
  ShapedRun shapeRunImpl(FontHandle font, float fontSizePx, std::string_view spanText,
                         size_t byteOffset, size_t byteLength, bool isVertical,
                         TextOrientation textOrientation, FontVariant fontVariant,
                         bool enableKerning, bool forceLogicalOrder,
                         const ShapingContext* context = nullptr,
                         const VariationRequest* variations = nullptr) const;
  /// Decode a previously validated current glyph slot without another metrics-only load.
  std::optional<BitmapGlyph> decodeBitmapGlyph(const BitmapGlyphMetrics& metrics) const;

  FontManager& fontManager_;
  Registry& registry_;
  /// See \ref detectedContextBytesForTesting.
  mutable std::size_t detectedContextBytes_ = 0;
  mutable std::size_t shapedBytes_ = 0;
  mutable std::size_t delegatedVerticalOriginCalls_ = 0;
  mutable std::size_t delegatedVerticalAdvanceCalls_ = 0;
  mutable std::size_t variableGlyphLoads_ = 0;

  /// Cache entry stored on the font entity.
  struct HbFontEntry;
  struct VariationGuard;

  /// Outline-load flags, which skip embedded bitmaps and suppress only a marked synthetic oblique
  /// transform.
  /// @param font Face holding the cached transform classification.
  /// @param allowSyntheticOblique Per-glyph synthesis permission.
  /// @return FreeType glyph-load flags.
  int outlineLoadFlags(FontHandle font, bool allowSyntheticOblique) const;

  /// Get or create a HarfBuzz font object for a FontHandle.
  hb_font_t* getOrCreateHbFont(FontHandle handle) const;
  HbFontEntry* getOrCreateHbFontEntry(FontHandle handle) const;

  /// Complexity of loading a glyph at the face's current coordinates, including its variation
  /// data. Returns nullopt for a glyph over the outline work limit.
  /// @param font Font that owns \p entry.
  /// @param entry Cached face, already set to \p variations.
  /// @param glyphIndex Glyph to load.
  /// @param variations Requested coordinates, or an empty list for the face's initial instance.
  std::optional<FontManager::GlyphOutlineComplexity> glyphLoadComplexity(
      FontHandle font, HbFontEntry& entry, int glyphIndex,
      const FontVariationSettings& variations) const;
  /// Measures loads that apply variation data from an untrusted face; empty for any other face. The
  /// result borrows \p entry and \p variations.
  /// @param font Font that owns \p entry.
  /// @param entry Cached face, already set to \p variations.
  /// @param variations Requested coordinates, or an empty list for the face's initial instance.
  std::function<std::optional<FontManager::GlyphOutlineComplexity>(int)> variableLoadComplexity(
      FontHandle font, HbFontEntry& entry, const FontVariationSettings& variations) const;
  /// Whether a glyph may be loaded: always for a trusted face, else within the work limit.
  bool admitGlyphLoad(FontHandle font, HbFontEntry& entry, int glyphIndex,
                      const FontVariationSettings& variations) const;
};

}  // namespace donner::svg
