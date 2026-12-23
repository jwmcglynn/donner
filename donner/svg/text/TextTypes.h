#pragma once
/// @file

#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "donner/base/Path.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/core/FontVariationSettings.h"
#include "donner/svg/core/WritingMode.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::svg {

/// Lifetime charge for retained text-path measurement geometry.
class TextPathMeasurementReservation {
public:
  /// Reserve geometry bytes from a document family, returning null on refusal.
  static std::shared_ptr<TextPathMeasurementReservation> Create(
      std::shared_ptr<components::DocumentResourceFamilyBudget> family, std::size_t bytes) {
    if (!family ||
        !family->reserve(components::DocumentResourceFamilyBudget::Kind::Geometry, bytes)) {
      return nullptr;
    }
    return std::shared_ptr<TextPathMeasurementReservation>(
        new TextPathMeasurementReservation(std::move(family), bytes));
  }

  ~TextPathMeasurementReservation() {
    family_->release(components::DocumentResourceFamilyBudget::Kind::Geometry, bytes_);
  }

  TextPathMeasurementReservation(const TextPathMeasurementReservation&) = delete;
  TextPathMeasurementReservation& operator=(const TextPathMeasurementReservation&) = delete;

  /// Reduce the retained charge after measurement determines exact capacities.
  void shrink(std::size_t bytes) {
    if (bytes < bytes_) {
      family_->release(components::DocumentResourceFamilyBudget::Kind::Geometry, bytes_ - bytes);
      bytes_ = bytes;
    }
  }

private:
  TextPathMeasurementReservation(std::shared_ptr<components::DocumentResourceFamilyBudget> family,
                                 std::size_t bytes)
      : family_(std::move(family)), bytes_(bytes) {}

  std::shared_ptr<components::DocumentResourceFamilyBudget> family_;
  std::size_t bytes_ = 0;
};

/// Shared path mapping used to warp glyph outlines for `textPath method="stretch"`.
struct StretchedTextPath {
  Path::MeasuredPath measuredPath;
  std::vector<double> segmentEndDistances;
  double startOffset = 0.0;
  bool closed = false;
  bool linear = false;
  std::shared_ptr<TextPathMeasurementReservation> measurementReservation;
};

/// Resolved face and used font size for layout or declaring-element decoration metrics.
struct ResolvedTextFont {
  FontHandle font;
  float usedSizePx = 0.0f;
};

/// Resolved face and size with the variation coordinates that text in the same style requests.
struct ResolvedTextInstance {
  ResolvedTextFont font;             ///< Face and used size.
  FontVariationSettings variations;  ///< Coordinates of the font properties and explicit settings.
};

/**
 * A single positioned glyph in a laid-out text run.
 *
 * Produced by the text engine for simple and full shaping backends.
 */
struct TextGlyph {
  int glyphIndex = 0;        ///< Glyph index (backend-specific: stbtt or HarfBuzz).
  double xPosition = 0;      ///< Absolute X position for this glyph.
  double yPosition = 0;      ///< Absolute Y baseline position.
  double xAdvance = 0;       ///< Horizontal advance; staged paths use canonical local X.
  double yAdvance = 0;       ///< Flat vertical advance; zero after text-path staging.
  double xKern = 0;          ///< Kerning adjustment applied before this glyph (for path layout).
  double rotateDegrees = 0;  ///< Per-glyph rotation in degrees.
  uint32_t cluster = 0;      ///< Byte offset into the span text for the glyph's source cluster.
  /// Byte offset of the SVG positioning group; absent uses the source cluster.
  std::optional<uint32_t> positioningCluster;
  /// Inline-axis distance from the pen position to an upright vertical glyph's origin, already
  /// included in \ref yPosition. Zero for horizontal and sideways glyphs.
  double verticalOriginOffset = 0;
  float fontSizeScale = 1.0f;            ///< Per-glyph font size multiplier (< 1.0 for small-caps).
  float stretchScaleX = 1.0f;            ///< Additional X-axis glyph stretch from lengthAdjust.
  float stretchScaleY = 1.0f;            ///< Additional Y-axis glyph stretch from lengthAdjust.
  std::optional<double> textPathOrigin;  ///< Logical path distance for a stretched outline origin.
  double textPathNormalOffset = 0.0;     ///< Offset from the path along its left normal.
  std::optional<double> textPathLocalRotateDegrees;  ///< Authored rotation before path warping.
  /// True when vertical layout set this glyph sideways, a quarter turn from upright, so the
  /// glyph's own x axis runs along the inline axis.
  bool sideways = false;
  /// Face for a cluster that the run's face cannot render; null when \ref TextRun::font renders
  /// it. Use \ref GlyphFont to resolve the face that draws the glyph.
  FontHandle font;
  /// Immutable outline policy resolved from the source span and its requested font style.
  bool allowSyntheticOblique = true;
  /// A safe emergency boundary precedes this visual glyph group after contextual shaping.
  bool emergencyBreakBefore = false;
  /// First visual group of a planned line, retaining logical order between backward lines.
  bool emergencyLineStart = false;
  /// Preserved logical end space hanging before a backward line's visual content.
  bool hangingBefore = false;
  bool rightToLeft = false;  ///< Resolved source-character direction in the inline context.
  /// Global visual adjacency for source-span decoration continuity; absent on legacy layouts.
  std::optional<uint32_t> visualOrder;
  /// This visual chunk origin applies an authored inline absolute position.
  bool absoluteInlinePosition = false;
  /// First glyph, in storage order, of an SVG text chunk. Within a run, the glyphs from one such
  /// glyph up to the next belong to one chunk.
  bool startsTextChunk = false;
  /// Intrinsic vertical glyph-origin X offset from its pen, excluding baseline alignment.
  double verticalCrossOffset = 0;
  /// Full intrinsic vertical inline offset, including sideways shaping offsets when available.
  std::optional<double> verticalInlineOffset;
};

/**
 * A run of positioned glyphs laid out with one primary face. Clusters that face cannot render
 * carry their fallback face in \ref TextGlyph::font.
 */
struct TextRun {
  FontHandle font;              ///< Primary font handle for this run.
  float usedFontSizePx = 0.0f;  ///< Font size used for shaping, including font-size-adjust.
  /// Effective registered and explicit OpenType variation coordinates for this run.
  FontVariationSettings fontVariationSettings;
  std::vector<TextGlyph> glyphs;  ///< Positioned glyphs.
  bool onPath = false;            ///< True if glyphs are positioned along a textPath.
  bool textLengthAppliedOnPath =
      false;  ///< True when path placement consumed this run's textLength.
  bool shapedWithPreviousRun =
      false;  ///< True when this run's first chunk was jointly shaped with the preceding run.
  std::shared_ptr<const StretchedTextPath> stretchedTextPath;  ///< Shared nonlinear path mapping.
  WritingMode writingMode = WritingMode::HorizontalTb;  ///< Layout frame for ordinary decorations.
};

/**
 * Returns the face that draws \p glyph: its fallback face when it has one, otherwise the run's.
 *
 * @param run Run that contains \p glyph.
 * @param glyph Glyph to resolve.
 */
inline FontHandle GlyphFont(const TextRun& run, const TextGlyph& glyph) {
  return glyph.font ? glyph.font : run.font;
}

/**
 * Groups the glyph outlines a renderer collects from one run by SVG text chunk, so each chunk can
 * be painted as one shape. Glyphs without an outline collect nothing and are only noted.
 */
class TextChunkRanges {
public:
  /**
   * Notes \p glyph before its outline, if any, is collected.
   *
   * @param glyph Glyph about to be collected.
   * @param collected Number of outlines collected from the run so far.
   */
  void noteGlyph(const TextGlyph& glyph, std::size_t collected) {
    if (glyph.startsTextChunk && collected > 0 &&
        (starts_.empty() || starts_.back() != collected)) {
      starts_.push_back(collected);
    }
  }

  /**
   * Returns each chunk's half-open range of collected outlines, in order, skipping empty ones.
   *
   * @param count Number of outlines collected from the run.
   */
  [[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>> ranges(std::size_t count) const {
    std::vector<std::pair<std::size_t, std::size_t>> result;
    std::size_t begin = 0;
    for (const std::size_t start : starts_) {
      if (start > begin && start <= count) {
        result.emplace_back(begin, start);
        begin = start;
      }
    }
    if (count > begin) {
      result.emplace_back(begin, count);
    }
    return result;
  }

private:
  std::vector<std::size_t> starts_;  ///< Outline index where each chunk after the first begins.
};

}  // namespace donner::svg
