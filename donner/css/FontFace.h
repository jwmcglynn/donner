#pragma once
/// @file

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/RcString.h"

namespace donner::css {

/// Descriptors supported by Donner's @font-face parser.
enum class FontFaceDescriptor {
  Unknown,
  Family,
  Source,
  Weight,
  Width,
  Style,
  UnicodeRange,
  Display
};

/// Values of the `@font-face` `font-display` descriptor (CSS Fonts 4).
enum class FontDisplay : uint8_t {
  Auto,
  Block,
  Swap,
  Fallback,
  Optional,
};

/// Inclusive Unicode code point interval from `@font-face` `unicode-range`.
struct UnicodeRange {
  uint32_t start = 0;       ///< Inclusive start code point (0..0x10FFFF).
  uint32_t end = 0x10FFFF;  ///< Inclusive end code point (start..0x10FFFF).

  /// Returns true if @p codepoint is within [start, end].
  constexpr bool contains(uint32_t codepoint) const {
    return codepoint >= start && codepoint <= end;
  }

  /// Equality comparison.
  bool operator==(const UnicodeRange& other) const = default;
};

/// Look up an ASCII case-insensitive descriptor, including the font-stretch alias for font-width.
FontFaceDescriptor IdentifyFontFaceDescriptor(std::string_view name);

/**
 * A single entry listed in `src:`-either a local face, a URL, or inline data.
 *
 * \ref FontFaceIdentityKey is total over every field below: it is what decides whether two
 * declarations are the same declaration, and callers deduplicate on it, dropping the later of two
 * that match. A field added here without being added there makes two sources that differ only in
 * that field indistinguishable, and the second one is then silently discarded in favour of the
 * first. Extend the key with any field added here.
 */
struct FontFaceSource {
  /**
   * Specifies the source type for a font face declaration.
   */
  enum class Kind : uint8_t {
    Local,  ///< Font is loaded from a local system font by name (local() function)
    Url,    ///< Font is loaded from a remote URL or file path (url() function)
    Data    ///< Font is embedded as inline data using a data URI scheme
  };

  /// Font source kind.
  Kind kind;

  /// The payload of the source, which can be a URL or shared font data bytes. Using shared_ptr
  /// for the data variant avoids deep-copying font bytes (~13MB per font set) when FontFace
  /// objects are copied across documents, preventing glibc heap fragmentation in test suites.
  std::variant<RcString, std::shared_ptr<const std::vector<uint8_t>>> payload;

  /// Format hint, if provided, e.g. "woff2" or "opentype".
  RcString formatHint;

  /// Technology hints, if provided, e.g. {"variations","color-COLRv1"}.
  std::vector<RcString> techHints;

  /// True only for application-controlled font bytes, never parsed document sources.
  bool trusted = false;
};

/**
 * In-memory representation of a single `@font-face` rule.
 *
 * \ref FontFaceIdentityKey covers every effective descriptor and source below. As explained for
 * \ref FontFaceSource, extend the key with any field added here; otherwise two rules differing
 * only in the new field become one and the second is dropped.
 */
struct FontFace {
  RcString familyName;                  ///< font-family descriptor
  std::vector<FontFaceSource> sources;  ///< ordered src list
  int fontWeight = 400;  ///< First weight endpoint (integer 1-1000, 400=normal, 700=bold)
  int fontStyle = 0;     ///< font-style descriptor (0=normal, 1=italic, 2=oblique)
  int fontStretch = 5;   ///< font-stretch descriptor (1-9, 5=normal, matching FontStretch enum)
  /// Optional second weight endpoint. Absence means the scalar fontWeight value.
  std::optional<int> fontWeightMaximum;

  /// Optional width endpoints in percent (100 means normal), overriding fontStretch when valid.
  /// A single percentage uses equal endpoints; absence preserves the legacy named-width field.
  std::optional<std::pair<double, double>> fontStretchPercentRange;

  /// Whether the rule has a valid font-weight descriptor. Only a declared range limits the weight
  /// that font-weight selects on a variable font.
  bool fontWeightDeclared = false;
  /// Whether the rule has a valid font-width (font-stretch) descriptor; see fontWeightDeclared.
  bool fontStretchDeclared = false;

  /// Optional `unicode-range` intervals restricting the code points this face participates in.
  /// Empty means the initial value `U+0-10FFFF` (all Unicode code points).
  std::vector<UnicodeRange> unicodeRange;

  /// `font-display` descriptor value (initial `auto`).
  FontDisplay fontDisplay = FontDisplay::Auto;

  /// Returns true if @p codepoint falls within \ref unicodeRange (or if \ref unicodeRange is
  /// empty).
  bool coversCodepoint(uint32_t codepoint) const;

  /**
   * Convert a legacy named width to its CSS percentage: normal (5) becomes 100.0.
   *
   * @param stretch Named-width ordinal, clamped to 1 (ultra-condensed) through 9 (ultra-expanded).
   * @return The corresponding percentage, from 50.0 through 200.0.
   */
  static double FontStretchPercentage(int stretch);

  /// Return ordered, inclusive width percentages. Invalid programmatic ranges (negative or
  /// non-finite endpoints) fall back to fontStretch. Zero is canonicalized to positive zero.
  std::pair<double, double> normalizedFontStretchRange() const;

  /// Return ordered, inclusive endpoints. Programmatic endpoints are clamped to 1-1000;
  /// parsed out-of-range descriptors are rejected before constructing a face.
  std::pair<int, int> normalizedFontWeightRange() const;
};

/**
 * Build a string that identifies an `@font-face` declaration.
 *
 * Two declarations produce the same key exactly when they would select the same face and resolve
 * to the same bytes: the matching descriptors (family, compared case-insensitively, plus normalized
 * weight range, style, and normalized width range) together with the ordered source list, including
 * each source's kind, trust, format and technology hints, and payload identity. Inline data
 * payloads are immutable and shared by pointer, so the pointer value identifies the bytes as long
 * as something holds a reference to them; the key is only meaningful while its holder keeps that
 * reference alive.
 *
 * Weight endpoints use their normalized values, so a scalar and the equivalent single-point
 * range share an identity. Width keywords and equivalent percentage ranges also share an identity.
 * Every variable-length field is length-prefixed, so a separator character
 * appearing inside a family name, hint, or URL cannot make two different declarations produce one
 * key.
 *
 * The intended use is deduplication: callers that re-announce a document's `@font-face` set (a
 * style recompute does this on every pass) key on this so an unchanged declaration keeps whatever
 * identity and cached state it already had.
 *
 * @param face The declaration to identify.
 */
std::string FontFaceIdentityKey(const FontFace& face);

}  // namespace donner::css
