#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/Utils.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::svg {

/// Validated location and design scale of one OpenType SVG glyph document.
struct OpenTypeSvgGlyphMetrics {
  FontHandle font;                   ///< Font containing the SVG table.
  int glyphIndex = 0;                ///< Glyph represented by the document.
  std::uint16_t unitsPerEm = 0;      ///< Design units in one em.
  std::uint32_t documentOffset = 0;  ///< Document offset within the SVG table.
  std::uint32_t encodedLength = 0;   ///< Plain-text or gzip-encoded document bytes.
  bool gzipEncoded = false;          ///< Whether the document has the gzip signature.

  bool operator==(const OpenTypeSvgGlyphMetrics&) const = default;
};

/// Decoded XML document for one OpenType SVG glyph.
struct OpenTypeSvgGlyphDocument {
  std::vector<std::uint8_t> bytes;  ///< Plain UTF-8 SVG XML bytes.
  std::uint16_t unitsPerEm = 0;     ///< Design units in one em.
  int glyphIndex = 0;               ///< Glyph selected from this document.
};

/**
 * Outcome of resolving one glyph's SVG document, a function of the font bytes alone.
 *
 * Text geometry and both renderers consume the same resolution, so whether a glyph is drawn from
 * its SVG document never depends on whether, or how often, the text was drawn before.
 */
struct OpenTypeSvgGlyphResolution {
  /// True when the document parsed within its bounds and all of its ink could be bounded.
  bool eligible = false;
  std::uint16_t unitsPerEm = 0;  ///< Design units in one em.
  /// Conservative ink bounds in design units, y down with the baseline at zero, for a host that
  /// supplies a fill and no stroke. No value when the glyph element draws nothing.
  std::optional<Box2d> inkBounds;
  /// Conservative ink bounds in design units, y down with the baseline at zero, when the host also
  /// supplies a stroke so `context-stroke` can paint. No value when the glyph element draws
  /// nothing.
  std::optional<Box2d> strokedInkBounds;
  /// Encoded plus decoded document bytes this resolution examined, whether or not it succeeded.
  std::size_t workBytes = 0;
};

/**
 * Resolves a located SVG glyph document, given the metadata \ref QueryOpenTypeSvgGlyph returned
 * for it. Implemented by the renderer layer, which owns the SVG parser and the render-tree
 * measurement the text layer cannot depend on.
 */
using OpenTypeSvgGlyphResolverFn = OpenTypeSvgGlyphResolution (*)(
    Registry& registry, const FontManager& fontManager, const OpenTypeSvgGlyphMetrics& metrics);

/// Maximum encoded or decoded bytes admitted for one embedded SVG glyph document.
inline constexpr std::size_t kMaximumOpenTypeSvgGlyphDocumentBytes = 1024 * 1024;

/// Work done by one \ref QueryOpenTypeSvgGlyph call, for tests that pin its cost.
struct OpenTypeSvgGlyphLookupStats {
  std::size_t recordsRead = 0;  ///< Document records read by the binary search.
};

/**
 * Locate a trusted font's SVG glyph document without copying or decompressing it.
 *
 * The SVG table header, the size of the document list and the `head` units-per-em value are
 * validated, then the records, which OpenType requires sorted and non-overlapping, are binary
 * searched. Each record read is validated, so a lookup reads at most 17 of the up to 65,535
 * records. A table whose records are out of order can miss a glyph, never read outside the table.
 *
 * @param fontManager Owner of the validated font tables.
 * @param font Trusted font to inspect; untrusted document fonts are refused.
 * @param glyphIndex Glyph identifier to locate.
 * @param stats Optional counters, incremented by this lookup.
 * @return Validated document metadata, or no value when absent or malformed.
 */
[[nodiscard]] std::optional<OpenTypeSvgGlyphMetrics> QueryOpenTypeSvgGlyph(
    const FontManager& fontManager, FontHandle font, int glyphIndex,
    OpenTypeSvgGlyphLookupStats* stats = nullptr);

/**
 * Decode the document identified by previously admitted metadata.
 *
 * Metadata is revalidated against the live font before any bytes are copied. Plain XML and the
 * OpenType-required gzip form are supported; decompression cannot exceed \p maximumBytes.
 *
 * @param fontManager Owner of the validated font tables.
 * @param admitted Metadata returned by \ref QueryOpenTypeSvgGlyph.
 * @param maximumBytes Maximum encoded and decoded document bytes.
 * @return Decoded document, or no value when revalidation or decoding fails.
 */
[[nodiscard]] std::optional<OpenTypeSvgGlyphDocument> DecodeOpenTypeSvgGlyph(
    const FontManager& fontManager, const OpenTypeSvgGlyphMetrics& admitted,
    std::size_t maximumBytes = kMaximumOpenTypeSvgGlyphDocumentBytes);

/**
 * Install the process-wide resolver. A binary that links a renderer registers one during static
 * initialization; without one, every SVG glyph document is ineligible and text uses the glyph's
 * bitmap or outline.
 *
 * @param resolver Resolver to install, or null to remove it.
 * @return The resolver that was installed before.
 */
OpenTypeSvgGlyphResolverFn SetDefaultOpenTypeSvgGlyphResolver(OpenTypeSvgGlyphResolverFn resolver);

/**
 * Chooses, for one text root, which glyphs are drawn from their SVG documents.
 *
 * The choice depends only on the fonts and on the order in which the text root's glyphs are
 * offered, never on a cache or on an earlier draw. Work is capped per text root: at most
 * \ref kMaximumDistinctGlyphs distinct glyph documents are resolved, and resolution stops once
 * they have examined \ref kMaximumWorkBytes. A glyph past either cap keeps its bitmap or outline.
 */
class OpenTypeSvgGlyphSelector {
public:
  /// Distinct SVG glyph documents one text root may resolve.
  static constexpr std::size_t kMaximumDistinctGlyphs = 256;
  /// Document bytes one text root may examine before further documents are refused. The last
  /// admitted document can exceed the remainder by at most one document's own bound.
  static constexpr std::size_t kMaximumWorkBytes = 8 * 1024 * 1024;

  /**
   * Return the resolution of an eligible SVG glyph, or null when the glyph has no document, the
   * document is ineligible, or this text root has spent its allowance.
   *
   * @param registry Document registry that owns the text.
   * @param fontManager Owner of the validated font tables.
   * @param font Font the glyph was shaped with.
   * @param glyphIndex Glyph identifier.
   */
  [[nodiscard]] const OpenTypeSvgGlyphResolution* select(Registry& registry,
                                                         const FontManager& fontManager,
                                                         FontHandle font, int glyphIndex);

  /// Each glyph this selector has decided on, in the order of its first selection. Selecting
  /// them again in this order, with the same fonts, makes the same decisions.
  ///
  /// The view aliases the selector's own storage: it is valid only while the selector lives, and
  /// only until the next call to \ref select, which can append a glyph and reallocate it.
  [[nodiscard]] std::span<const std::pair<FontHandle, int>> selectionOrder() const
      UTILS_LIFETIME_BOUND {
    return order_;
  }

private:
  /// Whether \p font is trusted and carries an `SVG ` table, remembered for the last font asked.
  bool fontHasDocuments(const FontManager& fontManager, FontHandle font);

  /// Resolve a glyph not seen before, charging this text root's allowance. Returns the resolution
  /// only when the document is eligible.
  std::optional<OpenTypeSvgGlyphResolution> resolveWithinAllowance(Registry& registry,
                                                                   const FontManager& fontManager,
                                                                   FontHandle font, int glyphIndex);

  std::unordered_map<std::uint64_t, std::optional<OpenTypeSvgGlyphResolution>> seen_;
  std::vector<std::pair<FontHandle, int>> order_;
  std::size_t distinctLeft_ = kMaximumDistinctGlyphs;
  std::size_t workBytesLeft_ = kMaximumWorkBytes;
  FontHandle tableFont_;
  bool tableFontHasDocuments_ = false;
};

}  // namespace donner::svg
