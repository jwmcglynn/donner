#pragma once
/// @file

#include <cstdint>
#include <optional>
#include <ostream>
#include <string_view>
#include <variant>

namespace donner::css {

/**
 * Round a color channel to an 8-bit value. Values outside [0, 255] are clamped and NaN is zero.
 *
 * Values half way between two channels round towards positive infinity, per
 * https://www.w3.org/TR/css-color-4/#rgb-functions, including those that floating-point error
 * leaves slightly below the half.
 *
 * @param value Channel value, where 255 is the full intensity.
 */
uint8_t RoundToChannel(double value);

/**
 * Represents as 32-bit RGBA color, with each component in the range [0, 255].
 *
 * To construct, with an alpha channel:
 * ```
 * RGBA(r, g, b, a);
 * ```
 *
 * With no alpha:
 * ```
 * RGBA::RGB(r, g, b);
 * ```
 */
struct RGBA {
  uint8_t r = 0xFF;  ///< Red component, in the range [0, 255].
  uint8_t g = 0xFF;  ///< Green component, in the range [0, 255].
  uint8_t b = 0xFF;  ///< Blue component, in the range [0, 255].
  uint8_t a = 0xFF;  ///< Alpha component, in the range [0, 255].

  /// Default constructor, initializes to fully opaque white.
  constexpr RGBA() = default;

  /// Constructor, initializes to the given RGBA values.
  constexpr RGBA(uint8_t r, uint8_t g, uint8_t b, uint8_t a) : r(r), g(g), b(b), a(a) {}

  /// Constructor, for RGB colors, which are fully opaque.
  static constexpr RGBA RGB(uint8_t r, uint8_t g, uint8_t b) { return {r, g, b, 0xFF}; }

  /// Equality operator.
  bool operator==(const RGBA&) const = default;

  /**
   * Convert the color to a hex string, such as `#ff0000`.
   *
   * @returns `#rrggbb` if the color is opaque, or `#rrggbbaa` if the color has an alpha channel.
   */
  std::string toHexString() const;

  /**
   * Ostream output operator.
   *
   * Outputs: `rgba(r, g, b, a)`.
   *
   * @param os The output stream.
   * @param color The color to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const RGBA& color);
};

/**
 * Convert an HSL color to RGBA, per https://www.w3.org/TR/css-color-4/#hsl-to-rgb.
 *
 * The conversion runs in double precision and rounds each channel with \ref RoundToChannel. Prefer
 * it to \ref HSLA::toRGBA when the components are available as `double`, since \ref HSLA stores
 * them as `float`.
 *
 * @param hueDegrees The hue component, in degrees. Angles outside [0, 360) wrap around.
 * @param saturation The saturation component, where 1 is 100%. Expected in [0, 1].
 * @param lightness The lightness component, where 1 is 100%. Expected in [0, 1].
 * @param alpha The alpha component, as a uint8 [0, 255].
 * @return The color in sRGB. A component that is NaN or infinite gives channels in [0, 255], but
 *   not a meaningful color.
 */
RGBA HslToRGBA(double hueDegrees, double saturation, double lightness, uint8_t alpha = 0xFF);

/// Represents an HSLA color.
struct HSLA {
  float hDeg;        ///< Hue component, in degrees [0, 360].
  float s;           ///< Saturation component, as a percentage [0, 1].
  float l;           ///< Lightness component, as a percentage [0, 1].
  uint8_t a = 0xFF;  ///< Alpha component, as uint8 [0, 255].

  /**
   * Constructor, initializes to the given HSLA values.
   *
   * @param hDeg The hue component, in degrees [0, 360].
   * @param s The saturation component, as a percentage [0, 1].
   * @param l The lightness component, as a percentage [0, 1].
   * @param a The alpha component, as a uint8 [0, 255].
   */
  constexpr HSLA(float hDeg, float s, float l, uint8_t a) : hDeg(hDeg), s(s), l(l), a(a) {}

  /**
   * Constructor, for HSL colors, which are fully opaque.
   *
   * @param hDeg The hue component, in degrees [0, 360].
   * @param s The saturation component, as a percentage [0, 1].
   * @param l The lightness component, as a percentage [0, 1].
   */
  static constexpr HSLA HSL(float hDeg, float s, float l) { return {hDeg, s, l, 0xFF}; }

  /// Convert the color to an RGBA color.
  RGBA toRGBA() const;

  /// Equality operator.
  bool operator==(const HSLA&) const = default;

  /**
   * Ostream output operator.
   *
   * Outputs: `hsla(h, s, l, a)`.
   *
   * @param os The output stream.
   * @param color The color to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const HSLA& color);
};

/**
 * Represents a CSS color value, like a \ref RGBA color from a `#rrggbb` or `#rgb` hex value, or the
 * `currentcolor` keyword.
 *
 * Colors are parsed using \ref donner::css::parser::ColorParser.
 *
 * Colors are sRGB. The parser converts every color function to \ref RGBA, including `hsl()` and
 * functions of other color spaces such as `oklch()`. It never stores an \ref HSLA, which is for
 * colors that are built in code.
 */
struct Color {
  /// Represents the `currentColor` keyword.
  struct CurrentColor {
    /// Equality operator.
    bool operator==(const CurrentColor&) const = default;

    /// Ostream output operator.
    friend std::ostream& operator<<(std::ostream& os, const CurrentColor&) {
      return os << "currentColor";
    }
  };

  /// A variant for supported color types.
  using Type = std::variant<RGBA, CurrentColor, HSLA>;

  /// The color value.
  Type value;

  /**
   * Construct a new color object from a supported color type.
   *
   * For example:
   * ```
   * Color(RGBA::RGB(0xFF, 0x00, 0x00));
   * ```
   *
   * @param value The color value.
   */
  /* implicit */ constexpr Color(Type value) : value(value) {}

  /// Equality operator.
  bool operator==(const Color& other) const { return value == other.value; }

  /// Equality operator for Color == RGBA.
  bool operator==(const RGBA& other) const {
    return std::holds_alternative<RGBA>(value) && std::get<RGBA>(value) == other;
  }

  /// Equality operator RGBA == Color.
  friend bool operator==(const RGBA& lhs, const Color& rhs) { return rhs == lhs; }

  /// Equality operator for Color == HSLA.
  bool operator==(const HSLA& other) const {
    return std::holds_alternative<HSLA>(value) && std::get<HSLA>(value) == other;
  }
  /// Equality operator for Color == CurrentColor.
  bool operator==(const CurrentColor& other) const {
    return std::holds_alternative<CurrentColor>(value);
  }

  /**
   * Parse a named color, such as `red` or `steelblue`.
   *
   * All colors on the CSS named color list are supported,
   * https://www.w3.org/TR/css-color-4/#named-colors, plus two special colors, `transparent` and
   * `currentcolor`.
   *
   * @param name The color name, such as `red` or `steelblue`.
   * @return The parsed color, or `std::nullopt` if the color could not be parsed.
   */
  static std::optional<Color> ByName(std::string_view name);

  /// Returns true if the color is `currentcolor`.
  bool isCurrentColor() const { return std::holds_alternative<CurrentColor>(value); }

  /// Returns true if the color is an RGBA color.
  bool hasRGBA() const { return std::holds_alternative<RGBA>(value); }

  /**
   * Returns the RGBA color value, if this object stores an RGBA color.
   *
   * @pre `hasRGBA()` returns true.
   */
  RGBA rgba() const { return std::get<RGBA>(value); }

  /// Returns true if the color is an HSLA color.
  bool hasHSLA() const { return std::holds_alternative<HSLA>(value); }

  /**
   * Returns the HSLA color value, if this object stores an HSLA color.
   *
   * @pre `hasHSLA()` returns true.
   */
  HSLA hsla() const { return std::get<HSLA>(value); }

  /**
   * Returns the color as RGBA. Note that \ref isCurrentColor() colors cannot be converted to RGBA
   * and will assert if called.
   */
  RGBA asRGBA() const;

  /**
   * Resolves the current value of this color to RGBA, by using the current rendering state, such as
   * the \p currentColor and \p opacity.
   *
   * @param currentColor The current color, used if this color is `currentcolor`.
   * @param opacity The current opacity, used to multiply the alpha channel.
   */
  RGBA resolve(RGBA currentColor, float opacity) const;

  /**
   * Ostream output operator.
   *
   * Example output:
   * ```
   * Color(currentColor)
   * ```
   *
   * or
   * ```
   * Color(rgba(0, 255, 128, 255))
   * ```
   *
   * @param os The output stream.
   * @param color The color to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const Color& color);
};

/**
 * Construct a \ref donner::css::Color from a 24-bit RGB hex literal.
 *
 * For example:
 * ```
 * const Color red = RgbHex(0xFF0000);
 * ```
 *
 * @param value Integer representation of the color value (0xRRGGBB).
 */
constexpr Color RgbHex(uint32_t value) {
  return Color(RGBA::RGB((value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF));
}

/**
 * Construct a \ref donner::css::Color from a 32-bit RGBA hex literal.
 *
 * For example, for 50% opacity red:
 * ```
 * const Color red = RgbaHex(0xFF000080);
 * ```
 *
 * @param value Integer representation of the color value (0xRRGGBBAA).
 */
constexpr Color RgbaHex(uint32_t value) {
  return Color(RGBA((value >> 24) & 0xFF, (value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF));
}

}  // namespace donner::css
