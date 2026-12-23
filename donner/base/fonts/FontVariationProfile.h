#pragma once
/// @file
/// Limits on the font-wide variation data of document fonts.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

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

/// Maximum size of loaded variation stores and index maps relative to the font. A store grows at
/// most four times when it is loaded, unless its subtables share data.
inline constexpr std::size_t kMaximumVariationStoreGrowth = 4;

/// Font-wide variation data of a document font, checked before a text library reads it.
struct FontVariationProfile {
  /// Tables that \ref hides can name.
  static constexpr std::array<std::string_view, 6> kTables = {"fvar", "avar", "MVAR",
                                                              "HVAR", "VVAR", "cvar"};

  /// Whether the font can leave its default instance. False when it exceeds a limit.
  bool canVary = true;
  /// Steps to select one instance.
  std::size_t instanceSteps = 0;
  /// Steps to adjust the metrics of one glyph from `HVAR` and `VVAR`.
  std::size_t glyphMetricSteps = 0;
  /// Bit for each entry of \ref kTables that the text libraries must not read.
  std::uint8_t hiddenTables = 0;

  /// Return true when the text libraries must not read the table \p tag.
  bool hides(std::string_view tag) const;
};

/**
 * Check the font-wide variation data of a font.
 *
 * A font over a limit hides `fvar`, so that it is static. A font within the limits hides `cvar`,
 * which only adjusts hinting, and each optional table that is empty or malformed.
 *
 * @param data Decoded sfnt bytes that the text libraries read.
 * @param font Index of \p data.
 */
FontVariationProfile ProfileFontVariations(std::span<const uint8_t> data, const SfntFont& font);

}  // namespace donner::fonts
