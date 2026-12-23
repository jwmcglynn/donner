#pragma once
/// @file
/// Limits on the font-wide variation data of document fonts.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "donner/base/fonts/SfntUtils.h"

namespace donner::fonts {

/// Maximum number of `fvar` axes.
inline constexpr std::size_t kMaximumVariationAxes = 32;

/// Maximum number of `fvar` named instances.
inline constexpr std::size_t kMaximumNamedInstances = 1024;

/// Maximum steps to select one instance. A step is an `avar` mapping, an `MVAR` record, or a test
/// of one axis of a variation region.
inline constexpr std::size_t kMaximumInstanceSteps = 2048;

/// Maximum steps to map the coordinates of every named instance, which happens once for each font.
inline constexpr std::size_t kMaximumNamedInstanceSteps = 65536;

/// Maximum bytes that loading the variation stores and index maps of one font may allocate.
inline constexpr std::size_t kMaximumVariationStoreBytes = 4 * 1024 * 1024;

/// Maximum size of loaded variation stores and index maps relative to the font. Deltas keep their
/// size when they are loaded. Regions and index maps grow more, but are a small part of a font.
inline constexpr std::size_t kMaximumVariationStoreGrowth = 4;

/// Maximum steps to evaluate the `FeatureVariations` of `GSUB` and `GPOS`, which happens for each
/// shaping call. A step is a record, a condition, a substitution, or a test of one axis of a region
/// that a condition reads.
inline constexpr std::size_t kMaximumFeatureVariationSteps = 1024;

/// Maximum combinations of `FeatureVariations` records that `GSUB` and `GPOS` can select. The text
/// library keeps a shaping plan for each.
inline constexpr std::size_t kMaximumFeatureVariationPlans = 256;

/// Maximum tests of one axis of a `GDEF` variation region, for all regions of the font.
inline constexpr std::size_t kMaximumLayoutRegionSteps = 2048;

/// Maximum regions that adjust one `GPOS` value.
inline constexpr std::size_t kMaximumLayoutRowRegions = 64;

/// Font-wide variation data of a document font, checked before a text library reads it.
struct FontVariationProfile {
  /// Bytes to replace with zeros in the copy of the font that the text libraries read.
  struct ClearedBytes {
    std::size_t offset = 0;
    std::size_t length = 0;
  };

  /// Whether the font can leave its default instance. False when it exceeds a limit.
  bool canVary = true;
  /// Steps to select one instance.
  std::size_t instanceSteps = 0;
  /// Steps to adjust the metrics of one glyph from `HVAR` and `VVAR`.
  std::size_t glyphMetricSteps = 0;
  /// Steps of the variation data in `GSUB`, `GPOS` and `GDEF` for each shaping call.
  std::size_t shapingSteps = 0;
  /// Regions that adjust one `GPOS` value.
  std::size_t positionRegions = 0;
  /// Removes the data that the text libraries must not read. Empty for most fonts.
  std::vector<ClearedBytes> cleared;
};

/**
 * Check the font-wide variation data of a font.
 *
 * A font over a limit loses its `fvar` table and the variation data in `GSUB`, `GPOS` and `GDEF`,
 * so that it is static. A font within the limits loses `cvar`, which only adjusts hinting, `COLR`
 * variations, which Donner does not draw, the conditions on single lookups in `FeatureVariations`,
 * and each optional part that is empty or malformed.
 *
 * @param data Decoded sfnt bytes that the text libraries read. No table may overlap the table
 *   directory; see \ref SfntFont::tablesFollowDirectory.
 * @param font Index of \p data.
 */
FontVariationProfile ProfileFontVariations(std::span<const uint8_t> data, const SfntFont& font);

}  // namespace donner::fonts
