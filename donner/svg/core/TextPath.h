#pragma once
/// @file

#include <cstdint>
#include <ostream>

#include "donner/base/Utils.h"

namespace donner::svg {

/**
 * Values for the `"method"` attribute,
 * https://www.w3.org/TR/SVG2/text.html#TextPathElementMethodAttribute.
 *
 * This is used on the \ref xml_textPath element, and selects how glyphs are placed along the path.
 */
enum class TextPathMethod : uint8_t {
  /// Each glyph is rigidly rotated and translated onto the path tangent.
  Align,
  /// Glyph outline endpoints and control points follow the path's perpendiculars.
  Stretch,
  /// The default value for the `"method"` attribute, which is `align`.
  Default = Align,
};

/// Ostream output operator for \ref TextPathMethod enum, outputs the enum name with prefix, e.g.
/// `TextPathMethod::Align`.
inline std::ostream& operator<<(std::ostream& os, TextPathMethod method) {
  switch (method) {
    case TextPathMethod::Align: return os << "TextPathMethod::Align";
    case TextPathMethod::Stretch: return os << "TextPathMethod::Stretch";
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

/**
 * Values for the `"side"` attribute,
 * https://www.w3.org/TR/SVG2/text.html#TextPathElementSideAttribute.
 *
 * This is used on the \ref xml_textPath element, and selects which side of the path text is on.
 */
enum class TextPathSide : uint8_t {
  /// Text is rendered on the left side of the path, relative to the path direction.
  Left,
  /// Text is rendered on the other side, by reversing the direction of travel.
  Right,
  /// The default value for the `"side"` attribute, which is `left`.
  Default = Left,
};

/// Ostream output operator for \ref TextPathSide enum, outputs the enum name with prefix, e.g.
/// `TextPathSide::Left`.
inline std::ostream& operator<<(std::ostream& os, TextPathSide side) {
  switch (side) {
    case TextPathSide::Left: return os << "TextPathSide::Left";
    case TextPathSide::Right: return os << "TextPathSide::Right";
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

/**
 * Values for the `"spacing"` attribute,
 * https://www.w3.org/TR/SVG2/text.html#TextPathElementSpacingAttribute.
 *
 * This is used on the \ref xml_textPath element, and controls the spacing between glyphs.
 */
enum class TextPathSpacing : uint8_t {
  /// The user agent chooses the inter-glyph spacing. Donner chooses the same spacing as \ref Exact.
  Auto,
  /// Glyphs advance by exactly their shaped widths.
  Exact,
  /// The default value for the `"spacing"` attribute, which is `exact`.
  Default = Exact,
};

/// Ostream output operator for \ref TextPathSpacing enum, outputs the enum name with prefix, e.g.
/// `TextPathSpacing::Exact`.
inline std::ostream& operator<<(std::ostream& os, TextPathSpacing spacing) {
  switch (spacing) {
    case TextPathSpacing::Auto: return os << "TextPathSpacing::Auto";
    case TextPathSpacing::Exact: return os << "TextPathSpacing::Exact";
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

}  // namespace donner::svg
