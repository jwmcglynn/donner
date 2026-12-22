#pragma once
/// @file

#include <cstdint>
#include <optional>
#include <string_view>

#include "donner/base/Utils.h"
#include "donner/css/Color.h"

namespace donner::svg::parser {

/// Variant kind returned by \ref TryParsePaintServerFast.
enum class FastPaintServerKind : std::uint8_t {
  None,              ///< Keyword `none`.
  ContextFill,       ///< Keyword `context-fill`.
  ContextStroke,     ///< Keyword `context-stroke`.
  Solid,             ///< Named or `#hex` solid color.
  ElementReference,  ///< Unquoted `url(...)` reference with optional simple fallback.
};

/**
 * Borrowed representation of a comment-free, escape-free presentation-attribute `<paint>` value
 * parsed without constructing CSS component values or allocating heap strings.
 */
struct FastParsedPaintServer {
  FastPaintServerKind kind = FastPaintServerKind::None;  ///< Parsed paint variant.
  css::Color color{css::RGBA()};                         ///< Color when `kind == Solid`.
  std::string_view referenceHref;                        ///< Borrowed URL slice for references.
  std::optional<css::Color> fallback;                    ///< Optional reference fallback color.
};

/**
 * Fast-paths comment-free, escape-free presentation-attribute `<paint>` strings directly on
 * \p value without CSS component-value tokenization.
 *
 * Accepts `none`, `context-fill`, `context-stroke`, CSS Color 4 named colors (including
 * `transparent` and `currentColor`), `#rgb`/`#rgba`/`#rrggbb`/`#rrggbbaa` hex colors, and unquoted
 * ASCII `url(...)` references with optional `none`, named-color, or hex-color fallbacks. Returns
 * `std::nullopt` for any escaped, commented, quoted, functional, CSS-wide keyword, or invalid
 * input so the full CSS tokenizer produces identical values and diagnostics.
 *
 * @param value Borrowed presentation-attribute value; `referenceHref` aliases slices of \p value.
 * @return Parsed paint view when \p value matches the fast-path grammar, or `std::nullopt`.
 */
[[nodiscard]] std::optional<FastParsedPaintServer> TryParsePaintServerFast(
    std::string_view value UTILS_LIFETIME_BOUND);

}  // namespace donner::svg::parser
