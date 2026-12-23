#pragma once
/// @file

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <span>
#include <unordered_map>

#include "donner/base/Path.h"
#include "donner/svg/core/FontVariant.h"
#include "donner/svg/core/FontVariationSettings.h"
#include "donner/svg/core/TextOrientation.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::svg {

/// Font vertical metrics in font design units (unscaled).
struct FontVMetrics {
  int ascent = 0;   ///< Positive, above baseline.
  int descent = 0;  ///< Negative, below baseline.
  int lineGap = 0;  ///< Extra spacing between lines.
  /// x-height in design units, from OS/2 sxHeight or the lowercase x glyph's top bearing.
  /// Zero means neither metric is available.
  int xHeight = 0;
  /// Cap height in design units, from OS/2 sCapHeight, uppercase O top bearing, or ascent.
  /// Zero means unavailable.
  int capHeight = 0;
  /// Number of design units in one em, or zero when unavailable.
  int unitsPerEm = 0;
};

/**
 * Ascent, in design units, that upright glyphs hang from when a face has no vertical metrics.
 *
 * A face that sets USE_TYPO_METRICS (OS/2 version 4 or later, `fsSelection` bit 7) declares its
 * typographic ascender to be its line metric, so that value is used; every other face uses the
 * horizontal header's ascender. Both text backends call this so they place such glyphs alike.
 *
 * @param fontManager Owner of the validated font tables.
 * @param font Font to read.
 * @return The ascent, or a nonpositive value when the face supplies none.
 */
inline int SynthesizedVerticalOriginAscent(const FontManager& fontManager, FontHandle font) {
  const auto readInt16 = [](std::span<const uint8_t> table, std::size_t offset) {
    return static_cast<int16_t>(static_cast<uint16_t>((table[offset] << 8) | table[offset + 1]));
  };
  if (const auto os2 = fontManager.sfntTable(font, "OS/2"); os2 && os2->size() >= 70) {
    const auto version = static_cast<uint16_t>(readInt16(*os2, 0));
    const auto selection = static_cast<uint16_t>(readInt16(*os2, 62));
    const int typographicAscender = readInt16(*os2, 68);
    if (version >= 4 && (selection & 0x80u) != 0 && typographicAscender > 0) {
      return typographicAscender;
    }
  }
  const auto hhea = fontManager.sfntTable(font, "hhea");
  return hhea && hhea->size() >= 6 ? readInt16(*hhea, 4) : 0;
}

/// Line decoration positioning metrics in font design units.
struct UnderlineMetrics {
  double position = 0;   ///< Signed offset from baseline in font design units (negative = below).
  double thickness = 0;  ///< Stroke thickness in font design units.
};

/// Sub/superscript Y offsets from the OS/2 table, in font design units.
struct SubSuperMetrics {
  int subscriptYOffset = 0;
  int superscriptYOffset = 0;
};

/**
 * Abstract font backend for text rendering operations.
 *
 * Abstracts all font-engine-specific calls (stb_truetype, HarfBuzz+FreeType) behind a
 * uniform interface. Used by TextEngine for layout and by renderers for glyph outlines
 * and font metrics.
 *
 * Implementations:
 * - TextBackendSimple: stb_truetype with bounded small-cap and joined color substitutions,
 *   and trusted sbix PNG strikes
 * - TextBackendFull: HarfBuzz + FreeType (full OpenType shaping)
 */
class TextBackend {
public:
  virtual ~TextBackend() = default;

  /// Whether this backend may consume only fonts whose byte provenance is trusted.
  virtual bool requiresTrustedFontData() const { return false; }

  // ── Font metrics ──────────────────────────────────────────────

  /// Vertical metrics (ascent, descent, lineGap) in font design units.
  virtual FontVMetrics fontVMetrics(FontHandle font) const = 0;

  /// Scale factor: font design units → pixels, normalized to ascent−descent height.
  /// This is `stbtt_ScaleForPixelHeight` semantics.
  virtual float scaleForPixelHeight(FontHandle font, float pixelHeight) const = 0;

  /// Scale factor: em units → pixels. Differs from scaleForPixelHeight when
  /// ascent−descent != unitsPerEm. This is the correct scale for CSS font-size.
  virtual float scaleForEmToPixels(FontHandle font, float pixelHeight) const = 0;

  // ── Table-derived metrics ─────────────────────────────────────

  /// Underline position/thickness from the 'post' table, in font design units.
  /// Returns std::nullopt if the table is missing.
  virtual std::optional<UnderlineMetrics> underlineMetrics(FontHandle font) const = 0;

  /// Strikeout position/thickness from the OS/2 table, in font design units.
  /// Returns std::nullopt if the table is missing.
  virtual std::optional<UnderlineMetrics> strikeoutMetrics(FontHandle font) const = 0;

  /// Sub/superscript Y offsets from the OS/2 table, in font design units.
  /// Returns std::nullopt if the table is missing.
  virtual std::optional<SubSuperMetrics> subSuperMetrics(FontHandle font) const = 0;

  // ── Glyph operations ─────────────────────────────────────────

  /// Extract a glyph outline as a Path. Coordinates are in font units
  /// scaled by \p scale, with Y flipped for SVG's y-down convention.
  virtual Path glyphOutline(FontHandle font, int glyphIndex, float scale) const = 0;

  /// Extract an outline with per-glyph synthetic-oblique permission.
  /// @param font Face whose glyph is extracted.
  /// @param glyphIndex Glyph index in the face.
  /// @param scale Font-unit to pixel scale.
  /// @param allowSyntheticOblique Whether a synthesized oblique transform may be applied.
  /// @return The glyph outline; native styles and variable axes are always preserved.
  virtual Path glyphOutline(FontHandle font, int glyphIndex, float scale,
                            bool allowSyntheticOblique) const {
    (void)allowSyntheticOblique;
    return glyphOutline(font, glyphIndex, scale);
  }

  /// Extract an outline at the effective OpenType variation coordinates.
  virtual Path glyphOutlineWithVariations(FontHandle font, int glyphIndex, float scale,
                                          bool allowSyntheticOblique,
                                          const FontVariationSettings& variations) const {
    (void)variations;
    return glyphOutline(font, glyphIndex, scale, allowSyntheticOblique);
  }

  /// Backend-specific predecode complexity when variation processing adds work to the base glyph.
  virtual std::optional<FontManager::GlyphOutlineComplexity> variableGlyphOutlineComplexity(
      FontHandle, int, const FontVariationSettings&) const {
    return std::nullopt;
  }

  /// Returns true if the font is bitmap-only (no vector outlines).
  virtual bool isBitmapOnly(FontHandle font) const = 0;

  // ── Capability queries ────────────────────────────────────────

  /// Returns true if letter-spacing should be suppressed for this codepoint
  /// (cursive/connected scripts like Arabic). Simple backends return false.
  virtual bool isCursive(uint32_t codepoint) const = 0;

  /// Returns whether the face has native small caps for a Latin probe in the default language.
  virtual bool hasSmallCapsFeature(FontHandle font) const = 0;

  /// Returns true when the backend performs OpenType complex shaping (GSUB/GPOS) that can form
  /// ligatures, conjuncts, or contextual marks across adjacent `<tspan>` boundaries.
  virtual bool supportsComplexShaping() const { return false; }

  /// Script classification returned by \ref singleConcreteScript.
  static constexpr uint32_t kNeutralScript = 0;
  static constexpr uint32_t kMixedScripts = 0xFFFFFFFFu;

  /// Classifies a UTF-8 slice's concrete script for cross-span shaping compatibility:
  /// returns \ref kNeutralScript when all codepoints are Common/Inherited/Unknown, a non-zero
  /// script identifier when all concrete codepoints share one script, or \ref kMixedScripts when
  /// multiple distinct concrete scripts appear in \p text.
  virtual uint32_t singleConcreteScript([[maybe_unused]] std::string_view text) const {
    return kNeutralScript;
  }

  // ── Bitmap glyphs (optional) ──────────────────────────────────

  /// Bitmap glyph data from supported color-font strikes (sbix or CBDT/CBLC).
  struct BitmapGlyph {
    std::vector<uint8_t> rgbaPixels;  ///< RGBA pixel data (premultiplied alpha).
    int width = 0;                    ///< Bitmap width in pixels.
    int height = 0;                   ///< Bitmap height in pixels.
    double bearingX = 0;              ///< Horizontal offset from glyph origin.
    double bearingY = 0;              ///< Vertical offset from baseline (positive = up).
    double scale = 1.0;               ///< Scale factor to apply.
  };

  /// Validated bitmap cost and placement metadata; not an authentication or cache identity token.
  struct BitmapGlyphMetrics {
    FontHandle font;               ///< Font whose metrics were queried.
    int glyphIndex = 0;            ///< Glyph index within the font.
    int selectedStrikeIndex = -1;  ///< Selected embedded strike, or -1 without fixed strikes.
    int width = 0;                 ///< Native bitmap width in pixels.
    int height = 0;                ///< Native bitmap height in pixels.
    std::size_t rgbaBytes = 0;     ///< Checked tightly packed RGBA storage bytes.
    double bearingX = 0;           ///< Scaled horizontal bearing from glyph origin.
    double bearingY = 0;           ///< Scaled upward bearing from baseline.
    double scale = 1.0;            ///< Native bitmap pixel scale.
    float requestedScale = 0;      ///< Scale used for this metadata query.
    /// @fn bool BitmapGlyphMetrics::operator==(const BitmapGlyphMetrics& other) const
    /// Compare all cost and placement fields exactly.
    /// @param other Metrics to compare.
    /// @return True when every field matches.
    bool operator==(const BitmapGlyphMetrics& other) const = default;
  };

  /// Query bounded bitmap metadata without materializing bitmap pixels.
  /// @param font Font to query.
  /// @param glyphIndex Glyph within the font.
  /// @param scale Requested scale.
  virtual std::optional<BitmapGlyphMetrics> bitmapGlyphMetrics([[maybe_unused]] FontHandle font,
                                                               [[maybe_unused]] int glyphIndex,
                                                               [[maybe_unused]] float scale) const {
    return std::nullopt;
  }

  /// Decode only after independently revalidating admitted metrics and the RGBA byte limit.
  /// This bounds converted RGBA storage, not every internal decoder allocation.
  /// @param font Font to decode.
  /// @param glyphIndex Glyph within the font.
  /// @param scale Requested scale.
  /// @param admitted Previously queried cost and placement metadata.
  /// @param maximumRgbaBytes Maximum allowed converted RGBA storage bytes.
  virtual std::optional<BitmapGlyph> bitmapGlyph(
      [[maybe_unused]] FontHandle font, [[maybe_unused]] int glyphIndex,
      [[maybe_unused]] float scale, [[maybe_unused]] const BitmapGlyphMetrics& admitted,
      [[maybe_unused]] std::size_t maximumRgbaBytes) const {
    return std::nullopt;
  }

  /// Extract a bitmap glyph from a supported embedded strike. Both backends decode the bounded
  /// trusted sbix PNG subset; the full backend also decodes CBDT/CBLC through FreeType.
  /// Returns std::nullopt when no supported bitmap replaces the scalable outline.
  virtual std::optional<BitmapGlyph> bitmapGlyph(FontHandle font, int glyphIndex,
                                                 float scale) const = 0;

  // ── Shaping ───────────────────────────────────────────────────

  struct VariationRequest;

  /// A single shaped glyph with advance and cluster info.
  struct ShapedGlyph {
    int glyphIndex = 0;          ///< Backend-specific glyph ID.
    double xAdvance = 0;         ///< Nominal horizontal advance (without kerning).
    double yAdvance = 0;         ///< Nominal vertical advance (without kerning).
    double xKern = 0;            ///< Kerning adjustment to apply before this glyph.
    double yKern = 0;            ///< Kerning adjustment (vertical mode).
    double xOffset = 0;          ///< Horizontal offset (GPOS mark positioning; 0 for simple).
    double yOffset = 0;          ///< Vertical offset (GPOS mark positioning; 0 for simple).
    uint32_t cluster = 0;        ///< Byte offset into the shaped text range.
    float fontSizeScale = 1.0f;  ///< < 1.0 for synthesized small-caps glyphs.

    /// Prints every field, for debugging and test failure messages.
    friend std::ostream& operator<<(std::ostream& os, const ShapedGlyph& glyph) {
      return os << "ShapedGlyph{glyphIndex=" << glyph.glyphIndex << ", xAdvance=" << glyph.xAdvance
                << ", yAdvance=" << glyph.yAdvance << ", xKern=" << glyph.xKern
                << ", yKern=" << glyph.yKern << ", xOffset=" << glyph.xOffset
                << ", yOffset=" << glyph.yOffset << ", cluster=" << glyph.cluster
                << ", fontSizeScale=" << glyph.fontSizeScale << "}";
    }
  };

  /// Result of shaping a text range.
  struct ShapedRun {
    std::vector<ShapedGlyph> glyphs;
    /// Known source-group progression; absent when a backend leaves it implicit in its clusters.
    std::optional<bool> backward;
  };

  /// Shape a range of text, producing glyph IDs with advances and kerning.
  ///
  /// The full span text and a byte range within it are provided so context-aware
  /// backends (HarfBuzz) can use surrounding context for GSUB/GPOS.
  ///
  /// @param font       Font to shape with.
  /// @param fontSizePx Font size in pixels.
  /// @param spanText   Full span text (UTF-8).
  /// @param byteOffset Start of the range to shape within \p spanText.
  /// @param byteLength Length of the range to shape.
  /// @param isVertical True for vertical writing mode.
  /// @param fontVariant Font variant (Normal or SmallCaps).
  /// @param forceLogicalOrder If true, return glyphs sorted by cluster (DOM order)
  ///        rather than visual order. Used for per-character positioned RTL text.
  /// @return Shaped glyphs with advances, kerning, and cluster mapping.
  virtual ShapedRun shapeRun(FontHandle font, float fontSizePx, std::string_view spanText,
                             size_t byteOffset, size_t byteLength, bool isVertical,
                             FontVariant fontVariant, bool forceLogicalOrder) const = 0;

  /// Shape a range with the resolved vertical text orientation.
  virtual ShapedRun shapeRun(FontHandle font, float fontSizePx, std::string_view spanText,
                             size_t byteOffset, size_t byteLength, bool isVertical,
                             TextOrientation textOrientation, FontVariant fontVariant,
                             bool forceLogicalOrder) const {
    return shapeRun(font, fontSizePx, spanText, byteOffset, byteLength, isVertical, fontVariant,
                    forceLogicalOrder);
  }

  /// Shape one range at the effective OpenType variation coordinates.
  virtual ShapedRun shapeRunWithVariations(FontHandle font, float fontSizePx,
                                           std::string_view spanText, size_t byteOffset,
                                           size_t byteLength, bool isVertical,
                                           TextOrientation textOrientation, FontVariant fontVariant,
                                           bool forceLogicalOrder,
                                           const VariationRequest& variations) const {
    (void)variations;
    return shapeRun(font, fontSizePx, spanText, byteOffset, byteLength, isVertical, textOrientation,
                    fontVariant, forceLogicalOrder);
  }

  /// Shape one range without kerning at the effective OpenType variation coordinates.
  virtual ShapedRun shapeRunNoKerningWithVariations(FontHandle font, float fontSizePx,
                                                    std::string_view spanText, size_t byteOffset,
                                                    size_t byteLength, bool isVertical,
                                                    TextOrientation textOrientation,
                                                    FontVariant fontVariant, bool forceLogicalOrder,
                                                    const VariationRequest& variations) const {
    (void)variations;
    return shapeRunNoKerning(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                             textOrientation, fontVariant, forceLogicalOrder);
  }

  /// Shape text with kerning disabled. Backends that cannot selectively disable kerning retain
  /// their normal shaping behavior.
  virtual ShapedRun shapeRunNoKerning(FontHandle font, float fontSizePx, std::string_view spanText,
                                      size_t byteOffset, size_t byteLength, bool isVertical,
                                      FontVariant fontVariant, bool forceLogicalOrder) const {
    return shapeRun(font, fontSizePx, spanText, byteOffset, byteLength, isVertical, fontVariant,
                    forceLogicalOrder);
  }

  /// Shape orientation-aware text with kerning disabled.
  virtual ShapedRun shapeRunNoKerning(FontHandle font, float fontSizePx, std::string_view spanText,
                                      size_t byteOffset, size_t byteLength, bool isVertical,
                                      TextOrientation textOrientation, FontVariant fontVariant,
                                      bool forceLogicalOrder) const {
    return shapeRunNoKerning(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                             fontVariant, forceLogicalOrder);
  }

  /// A byte range of the span text that surrounds a shaped range.
  struct ShapingContext {
    size_t byteOffset = 0;  ///< Start of the context within the span text.
    size_t byteLength = 0;  ///< Length of the context.
    /// Backend-defined shaping properties detected for the whole context.
    struct Detected {
      bool valid = false;              ///< Whether the fields below have been filled.
      bool vertical = false;           ///< Whether the context is shaped vertically.
      uint32_t direction = 0;          ///< Backend direction value.
      uint32_t script = 0;             ///< Backend script value.
      const void* language = nullptr;  ///< Backend language value.
    };
    /// Filled on first use, so the ranges of one context detect its properties once.
    mutable Detected detected;

    /// Analysis-only shaping suppresses optional substitutions to propose emergency boundaries.
    bool suppressOptionalSubstitutions = false;
    /// Analysis-only rlig comparison for font-dependent lam-alef candidate groups.
    bool suppressRligForAnalysis = false;

    /// Shared admission for all primary/fallback calls while preparing contextual fragments.
    struct WorkBudget {
      size_t bytes;
      size_t calls;
      bool rejected = false;
      /// Aggregate outline expansion admitted during shaping and vertical metric callbacks.
      size_t glyphOutlineVertices = fonts::kMaximumExpandedGlyphVertices;
      /// Aggregate outline decode work admitted during shaping and vertical metric callbacks.
      size_t glyphOutlineWork = fonts::kMaximumGlyphOutlineWork;

      /// Charge range traversal, uncached context detection and bounded surrounding context.
      /// @param rangeBytes Bytes of output text passed to the shaper.
      /// @param contextBytes Additional context bytes that must be scanned on this call.
      bool consume(size_t rangeBytes, size_t contextBytes = 0) {
        if (rejected || calls == 0 || rangeBytes > bytes || contextBytes > bytes - rangeBytes ||
            bytes - rangeBytes - contextBytes < 40u) {
          rejected = true;
          return false;
        }
        bytes -= rangeBytes + contextBytes + 40u;
        --calls;
        return true;
      }

      /// Charge one distinct variable glyph's bounded outline/coherence work.
      bool consumeGlyphOutline(std::size_t vertices, std::size_t work) {
        if (rejected || vertices > glyphOutlineVertices || work > glyphOutlineWork) {
          rejected = true;
          glyphOutlineVertices = 0;
          glyphOutlineWork = 0;
          return false;
        }
        glyphOutlineVertices -= vertices;
        glyphOutlineWork -= work;
        return true;
      }
    };
    /// Aliases a planner-owned budget alive through all synchronous fragment shaping calls.
    WorkBudget* work = nullptr;
    /// Resolved horizontal embedding parity; overrides every guessed shaping direction.
    std::optional<bool> rightToLeft;
    /// Preferred OpenType language-system tags for the authored language, when resolved.
    std::array<uint32_t, 3> openTypeLanguageTags{};
    /// Context script cached by the simple backend, independently of HarfBuzz properties.
    mutable std::optional<uint32_t> simpleUnicodeScript;
  };

  /// Work that one text layout spends on variable glyphs, with the metrics it already measured.
  ///
  /// All shaping and kerning calls of a layout share one object. A glyph or pair then costs work
  /// once for each face, coordinates and size, and many short runs cannot each take a new
  /// allowance.
  class VariationWork {
  public:
    /// Adjustments measured for one face at one set of coordinates.
    struct Instance {
      /// Horizontal advance values by glyph, or nullopt for a glyph kept at its default.
      std::unordered_map<int, std::optional<double>> advances;
      /// Pair adjustments by (left << 32 | right), or nullopt for a default adjustment.
      std::unordered_map<std::uint64_t, std::optional<double>> pairs;
      /// Backend-defined font-scaled metrics by (kind << 32 | glyph).
      std::unordered_map<std::uint64_t, std::array<std::int32_t, 4>> metrics;
    };

    /// Find or create the measurements for one instance. References stay valid for this object's
    /// lifetime.
    /// @param font Face the glyphs belong to.
    /// @param applied Coordinates that the face can apply.
    /// @param size Backend-defined size identity, or zero for size-independent measurements.
    Instance& instance(FontHandle font, const FontVariationSettings& applied,
                       std::int64_t size = 0) {
      return instances_[Key{font, applied, size}];
    }

    /// Outline allowance for the layout. Its byte and call counts are not used.
    ShapingContext::WorkBudget budget{0, 0};

  private:
    struct Key {
      FontHandle font;
      FontVariationSettings applied;
      std::int64_t size = 0;

      bool operator==(const Key& other) const {
        return font == other.font && applied == other.applied && size == other.size;
      }
    };
    struct KeyHash {
      std::size_t operator()(const Key& key) const {
        const std::uint64_t face = static_cast<std::uint32_t>(key.font.entity());
        return static_cast<std::size_t>(
            (key.applied.digest() ^ face ^ (static_cast<std::uint64_t>(key.size) << 20u)) *
            1099511628211ull);
      }
    };
    std::unordered_map<Key, Instance, KeyHash> instances_;
  };

  /// Variation coordinates for one shaping or kerning call.
  struct VariationRequest {
    /// Request \p settings, optionally charging the work to a layout.
    /// @param settings Effective coordinates; must outlive the call.
    /// @param layout Work shared by the layout, or null to give this call its own allowance.
    // NOLINTNEXTLINE(google-explicit-constructor): A plain settings list is a complete request.
    VariationRequest(const FontVariationSettings& settings, VariationWork* layout = nullptr)
        : settings(settings), layout(layout) {}

    const FontVariationSettings& settings;  ///< Effective coordinates.
    VariationWork* layout = nullptr;        ///< Work shared by the layout, when there is one.
  };

  /// Whether the actual script and language of this range can use native small caps.
  virtual bool hasSmallCapsFeatureForRun(FontHandle font, std::string_view /*text*/,
                                         size_t /*offset*/, size_t /*length*/, bool /*vertical*/,
                                         TextOrientation /*orientation*/,
                                         const ShapingContext* /*context*/) const {
    return hasSmallCapsFeature(font);
  }

  /**
   * Shape [\p byteOffset, \p byteOffset + \p byteLength) as one part of \p context, such as one
   * face's share of a chunk drawn with several faces. A context-aware backend shapes the range
   * with the surrounding characters as pre- and post-context and picks its direction, script and
   * language as follows:
   * - A range with no script of its own (punctuation, spaces, symbols) takes the context's
   *   direction, script and language, so neutrals mirror and order like their neighbors. When
   *   such a range contains decimal digits in a horizontal context, it keeps the context's script
   *   and language but runs left to right, as numbers do in right-to-left text.
   * - A strong left-to-right range inside a vertically shaped context is shaped vertically.
   * - A strong right-to-left range keeps its own horizontal direction.
   *
   * A context no longer than the range adds nothing, and the range is shaped as by
   * \ref shapeRun. Other backends shape the range alone. Glyph clusters are byte offsets into
   * \p spanText, as for \ref shapeRun.
   *
   * @param font Font to shape with.
   * @param fontSizePx Font size in pixels.
   * @param spanText Full span text (UTF-8).
   * @param context Range of \p spanText that contains the shaped range.
   * @param byteOffset Start of the range to shape within \p spanText.
   * @param byteLength Length of the range to shape.
   * @param isVertical True for vertical writing mode.
   * @param textOrientation Resolved vertical text orientation.
   * @param fontVariant Font variant (Normal or SmallCaps).
   * @param kerning False to shape with kerning disabled.
   */
  virtual ShapedRun shapeRunInContext(FontHandle font, float fontSizePx, std::string_view spanText,
                                      const ShapingContext& context, size_t byteOffset,
                                      size_t byteLength, bool isVertical,
                                      TextOrientation textOrientation, FontVariant fontVariant,
                                      bool kerning) const {
    if (context.work && !context.work->consume(byteLength)) {
      return {};
    }
    return kerning ? shapeRun(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                              textOrientation, fontVariant, false)
                   : shapeRunNoKerning(font, fontSizePx, spanText, byteOffset, byteLength,
                                       isVertical, textOrientation, fontVariant, false);
  }

  /// Shape a contextual range at the effective OpenType variation coordinates.
  virtual ShapedRun shapeRunInContextWithVariations(
      FontHandle font, float fontSizePx, std::string_view spanText, const ShapingContext& context,
      size_t byteOffset, size_t byteLength, bool isVertical, TextOrientation textOrientation,
      FontVariant fontVariant, bool kerning, const VariationRequest& variations) const {
    (void)variations;
    return shapeRunInContext(font, fontSizePx, spanText, context, byteOffset, byteLength,
                             isVertical, textOrientation, fontVariant, kerning);
  }

  /// Compute cross-span kerning between the last codepoint of the previous span
  /// and the first codepoint of the current span.
  /// @return Kern adjustment in pixels (added to pen position).
  virtual double crossSpanKern(FontHandle prevFont, float prevSizePx, FontHandle curFont,
                               float curSizePx, uint32_t prevCodepoint, uint32_t curCodepoint,
                               bool isVertical) const = 0;

  /// Compute cross-span kerning with the resolved vertical orientation.
  virtual double crossSpanKern(FontHandle prevFont, float prevSizePx, FontHandle curFont,
                               float curSizePx, uint32_t prevCodepoint, uint32_t curCodepoint,
                               bool isVertical, TextOrientation textOrientation) const {
    return crossSpanKern(prevFont, prevSizePx, curFont, curSizePx, prevCodepoint, curCodepoint,
                         isVertical);
  }

  /// Resolve a visual neighboring pair inside one shared directional shaping context.
  virtual double crossSpanKern(FontHandle previousFont, float previousSize, FontHandle currentFont,
                               float currentSize, uint32_t previousCodepoint,
                               uint32_t currentCodepoint, bool vertical,
                               TextOrientation orientation, const ShapingContext& context) const {
    (void)context;
    return crossSpanKern(previousFont, previousSize, currentFont, currentSize, previousCodepoint,
                         currentCodepoint, vertical, orientation);
  }

  /// Resolve a neighboring-pair adjustment at the preceding run's variation coordinates.
  virtual double crossSpanKernWithVariations(FontHandle previousFont, float previousSize,
                                             FontHandle currentFont, float currentSize,
                                             uint32_t previousCodepoint, uint32_t currentCodepoint,
                                             bool vertical, TextOrientation orientation,
                                             const ShapingContext* context,
                                             const VariationRequest& variations) const {
    (void)variations;
    return context
               ? crossSpanKern(previousFont, previousSize, currentFont, currentSize,
                               previousCodepoint, currentCodepoint, vertical, orientation, *context)
               : crossSpanKern(previousFont, previousSize, currentFont, currentSize,
                               previousCodepoint, currentCodepoint, vertical, orientation);
  }

  /// Compute cross-span kerning with kerning disabled.
  virtual double crossSpanKernNoKerning(FontHandle, float, FontHandle, float, uint32_t, uint32_t,
                                        bool) const {
    return 0.0;
  }
};

}  // namespace donner::svg
