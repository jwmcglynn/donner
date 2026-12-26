#pragma once
/// @file

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

#include "donner/css/Color.h"

namespace donner::css {

/// The rectangular color spaces of the CSS Color 4 functions `lab()`, `oklab()` and `color()`.
/// `lch()` and `oklch()` are the polar forms of \ref Lab and \ref Oklab.
enum class ColorSpace {
  SRGB,             ///< `srgb`, gamma-encoded.
  SRGBLinear,       ///< `srgb-linear`.
  DisplayP3,        ///< `display-p3`, gamma-encoded.
  DisplayP3Linear,  ///< `display-p3-linear`.
  A98RGB,           ///< `a98-rgb`, gamma-encoded.
  ProPhotoRGB,      ///< `prophoto-rgb`, gamma-encoded, with a D50 white.
  Rec2020,          ///< `rec2020`, gamma-encoded.
  XYZD50,           ///< `xyz-d50`.
  XYZD65,           ///< `xyz-d65` and its alias `xyz`.
  Lab,              ///< CIE Lab with a D50 white: L in [0, 100], a and b unbounded.
  Oklab,            ///< Oklab with a D65 white: L in [0, 1], a and b unbounded.
};

/// The three components of a color, in the order that its color space lists them.
using ColorComponents = std::array<double, 3>;

/// Largest magnitude of a component. Larger values, including infinities, are limited to it, which
/// keeps every conversion finite and precise enough to retain the lightness and hue.
inline constexpr double kMaxColorComponent = 1e6;

/**
 * Look up a predefined color space of the `color()` function, ASCII case-insensitively.
 *
 * @param name Color space name, such as `display-p3`.
 * @return The color space, or `std::nullopt` if `color()` does not define \p name.
 * @see https://www.w3.org/TR/css-color-4/#predefined
 */
std::optional<ColorSpace> PredefinedColorSpaceByName(std::string_view name);

/**
 * Convert a color to CIE XYZ with a D65 white, without clamping to any gamut.
 *
 * @param space Color space of \p components.
 * @param components Color to convert, limited to \ref kMaxColorComponent. NaN is zero.
 * @see https://www.w3.org/TR/css-color-4/#color-conversion
 */
ColorComponents ColorToXyzD65(ColorSpace space, const ColorComponents& components);

/// Convert a color from CIE XYZ with a D65 white to Oklab.
ColorComponents XyzD65ToOklab(const ColorComponents& xyz);

/**
 * Convert a color to 8-bit sRGB, the format in which Donner draws.
 *
 * A color outside the sRGB gamut is mapped into it by the CSS Color 4 "binary search with local
 * MINDE" algorithm, which reduces the OkLCh chroma and keeps the lightness and hue. Channels that
 * are half way between two integers round towards positive infinity.
 *
 * @param space Color space of \p components.
 * @param components Color to convert, see \ref ColorToXyzD65 for values that are not finite.
 * @param alpha Alpha channel of the result.
 * @see https://www.w3.org/TR/css-color-4/#css-gamut-mapping
 */
RGBA ColorToSRGB(ColorSpace space, const ColorComponents& components, uint8_t alpha);

}  // namespace donner::css
