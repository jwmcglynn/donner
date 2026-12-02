#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <ostream>

#include "donner/base/Box.h"
#include "donner/base/MathUtils.h"
#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"

namespace donner {

/**
 * The unit identifier for a length, corresponding to CSS Values and Units Level 4 length units.
 * See https://www.w3.org/TR/css-values-4/#lengths for definitions.
 */
enum class LengthUnit : uint8_t {
  None,     ///< Unitless.
  Percent,  ///< Percentage, using the '\%' symbol.

  // Absolute lengths, https://www.w3.org/TR/css-values-4/#absolute-lengths
  Cm,  ///< Centimeters, 1cm = 96px/2.54.
  Mm,  ///< Millimeters, 1mm = 1/10th of 1cm.
  Q,   ///< Quarter-millimeters, 1Q = 1/40th of 1cm.
  In,  ///< Inches, 1in = 2.54cm = 96px.
  Pc,  ///< Picas, 1pc = 1/6th of 1in.
  Pt,  ///< Points, 1pt = 1/72nd of 1in.
  Px,  ///< Pixels, 1px = 1/96th of 1in.

  // Font-relative lengths, https://www.w3.org/TR/css-values-4/#font-relative-lengths
  Em,    ///< Font size, 1em = current font size.
  Ex,    ///< x-height of the current font.
  Ch,    ///< Advance measure of the '0' glyph in the current font.
  Rem,   ///< Root font size, 1rem = font size of the root element.
  Vw,    ///< Viewport width, 1vw = 1% of viewport width.
  Vh,    ///< Viewport height, 1vh = 1% of viewport height.
  Vmin,  ///< Smaller of viewport width and height, 1vmin = 1% of min(vw, vh).
  Vmax,  ///< Larger of viewport width and height, 1vmax = 1% of max(vw, vh).

  // CSS Values Level 4 font-relative lengths
  Cap,   ///< Cap height of the current font.
  Ic,    ///< Advance measure of the '水' (U+6C34) glyph in the current font.
  Lh,    ///< Computed line-height of the current element.
  Rex,   ///< x-height of the root element's font.
  Rcap,  ///< Cap height of the root element's font.
  Rch,   ///< Advance measure of the '0' glyph in the root element's font.
  Ric,   ///< Advance measure of the '水' (U+6C34) glyph in the root element's font.
  Rlh,   ///< Computed line-height of the root element.

  // CSS Values Level 4 viewport-percentage lengths
  Vi,     ///< 1% of initial viewport size in the root element's inline axis.
  Vb,     ///< 1% of initial viewport size in the root element's block axis.
  Svw,    ///< Small viewport width.
  Svh,    ///< Small viewport height.
  Svi,    ///< Small viewport inline axis.
  Svb,    ///< Small viewport block axis.
  Svmin,  ///< Smaller of small viewport width and height.
  Svmax,  ///< Larger of small viewport width and height.
  Lvw,    ///< Large viewport width.
  Lvh,    ///< Large viewport height.
  Lvi,    ///< Large viewport inline axis.
  Lvb,    ///< Large viewport block axis.
  Lvmin,  ///< Smaller of large viewport width and height.
  Lvmax,  ///< Larger of large viewport width and height.
  Dvw,    ///< Dynamic viewport width.
  Dvh,    ///< Dynamic viewport height.
  Dvi,    ///< Dynamic viewport inline axis.
  Dvb,    ///< Dynamic viewport block axis.
  Dvmin,  ///< Smaller of dynamic viewport width and height.
  Dvmax,  ///< Larger of dynamic viewport width and height.
};

/**
 * Selects which extent of the viewBox to use for percentage length conversions.
 * Viewport units (`vw`, `vh`, etc.) ignore this parameter.
 */
enum class LengthExtent : uint8_t {
  X,     ///< Use X component of viewBox for percentage calculations.
  Y,     ///< Use Y component of viewBox for percentage calculations.
  Mixed  ///< Use the normalized diagonal of the viewBox, sqrt(width^2 + height^2) / sqrt(2).
};

/// Returns the CSS unit suffix C-string for \p unit.
constexpr const char* LengthUnitSuffix(LengthUnit unit) {
  constexpr std::array<const char*, 45> kSuffixes = {
      "",    "%",     "cm",    "mm",   "q",    "in",  "pc",  "pt",    "px",    "em",   "ex",  "ch",
      "rem", "vw",    "vh",    "vmin", "vmax", "cap", "ic",  "lh",    "rex",   "rcap", "rch", "ric",
      "rlh", "vi",    "vb",    "svw",  "svh",  "svi", "svb", "svmin", "svmax", "lvw",  "lvh", "lvi",
      "lvb", "lvmin", "lvmax", "dvw",  "dvh",  "dvi", "dvb", "dvmin", "dvmax",
  };
  const auto index = static_cast<size_t>(unit);
  if (index < kSuffixes.size()) {
    return kSuffixes[index];
  }
  UTILS_UNREACHABLE();
}

/// OStream output operator, writes the CSS unit identifier to the stream, e.g. `%` or `px`.
inline std::ostream& operator<<(std::ostream& os, LengthUnit unit) {
  return os << LengthUnitSuffix(unit);
}

/// Returns true if \p unit is an absolute length or unitless user-space length.
constexpr bool IsAbsoluteLengthUnit(LengthUnit unit) {
  return unit == LengthUnit::None || (unit >= LengthUnit::Cm && unit <= LengthUnit::Px);
}

/// Returns true if \p unit is a viewport-percentage length unit.
constexpr bool IsViewportLengthUnit(LengthUnit unit) {
  return (unit >= LengthUnit::Vw && unit <= LengthUnit::Vmax) ||
         (unit >= LengthUnit::Vi && unit <= LengthUnit::Dvmax);
}

/// Returns true if \p unit depends on font-table metrics or computed line-height.
constexpr bool IsFontMetricLengthUnit(LengthUnit unit) {
  return unit == LengthUnit::Ex || unit == LengthUnit::Ch ||
         (unit >= LengthUnit::Cap && unit <= LengthUnit::Rlh);
}

/**
 * A container for font information relevant for computing font-relative lengths, per
 * https://www.w3.org/TR/css-values-4/#font-relative-lengths.
 */
struct FontMetrics {
  // This matches the default font size of Chrome.
  double fontSize = 16.0;      //!< "em" measurement.
  double rootFontSize = 16.0;  //!< The font-size of the root element, "rem".
  double exUnitInEm = 0.5;     //!< x-height measurement of the current font in em.
  double capUnitInEm = 0.7;    //!< Cap-height measurement of the current font in em.
  double chUnitInEm =
      0.5;  //!< Equal to the used advance measure of the "0" glyph in the font used to render it.
  double icUnitInEm = 1.0;  //!< Equal to the used advance measure of the "水" (U+6C34) glyph in em.
  /// Computed line-height of the current element in pixels ("lh").
  /// When nullopt, falls back to 1.2 * fontSize.
  std::optional<double> lhPx;

  double rootExUnitInEm = 0.5;   //!< Root font x-height in em ("rex").
  double rootCapUnitInEm = 0.7;  //!< Root font cap-height in em ("rcap").
  double rootChUnitInEm = 0.5;   //!< Root font "0" glyph advance in em ("rch").
  double rootIcUnitInEm = 1.0;   //!< Root font "水" glyph advance in em ("ric").
  /// Computed line-height of the root element in pixels ("rlh").
  /// When nullopt, falls back to 1.2 * rootFontSize.
  std::optional<double> rootLhPx;

  /// True when the root element has a vertical writing-mode (`vi`/`vb` swap axes).
  bool rootVerticalWritingMode = false;

  /// Viewport dimensions for resolving vw/vh/vmin/vmax and Values 4 viewport units.
  /// When nullopt, toPixels() falls back to viewBox dimensions.
  std::optional<Vector2d> viewportSize;

  /// The value of an "ex" unit in pixels.
  double exUnit() const { return exUnitInEm * fontSize; }

  /// The value of a "cap" unit in pixels.
  double capUnit() const { return capUnitInEm * fontSize; }

  /// The value of a "ch" unit in pixels.
  double chUnit() const { return chUnitInEm * fontSize; }

  /// The value of an "ic" unit in pixels.
  double icUnit() const { return icUnitInEm * fontSize; }

  /// The value of an "lh" unit in pixels.
  double lhUnit() const { return lhPx.value_or(fontSize * 1.2); }

  /// The value of a "rex" unit in pixels.
  double rexUnit() const { return rootExUnitInEm * rootFontSize; }

  /// The value of an "rcap" unit in pixels.
  double rcapUnit() const { return rootCapUnitInEm * rootFontSize; }

  /// The value of an "rch" unit in pixels.
  double rchUnit() const { return rootChUnitInEm * rootFontSize; }

  /// The value of an "ric" unit in pixels.
  double ricUnit() const { return rootIcUnitInEm * rootFontSize; }

  /// The value of an "rlh" unit in pixels.
  double rlhUnit() const { return rootLhPx.value_or(rootFontSize * 1.2); }

  /**
   * Construct a FontMetrics with default values for a given font size.
   *
   * @param fontSize The font size to use for the default values.
   */
  static FontMetrics DefaultsWithFontSize(double fontSize) {
    FontMetrics metrics;
    metrics.fontSize = fontSize;
    metrics.rootFontSize = fontSize;
    return metrics;
  }
};

/**
 * A container with ratios for converting absolute lengths, such as "cm" or "in", see
 * https://www.w3.org/TR/css-values-4/#absolute-lengths.
 */
struct AbsoluteLengthMetrics {
  static constexpr double kDpi = 96.0;  ///< Hardcoded DPI for computing absolute lengths.
  static constexpr double kInchesToPixels = kDpi;         ///< 1 inch = 96 pixels.
  static constexpr double kPointsToPixels = kDpi / 72.0;  ///< 1 point = 1/72 inch.
  static constexpr double kCmToPixels = kDpi / 2.54;      ///< 1 cm = 1/2.54 inch.
};

namespace details {

inline double ResolvePercentLengthToPixels(double value, const Box2d& viewBox,
                                           LengthExtent extent) {
  if (extent == LengthExtent::X) {
    return value * viewBox.width() / 100.0;
  }
  if (extent == LengthExtent::Y) {
    return value * viewBox.height() / 100.0;
  }
  return value * (viewBox.size().length() * MathConstants<double>::kInvSqrt2) / 100.0;
}

inline double ResolveAbsoluteLengthToPixels(double value, LengthUnit unit) {
  constexpr std::array<double, 7> kFactors = {
      AbsoluteLengthMetrics::kCmToPixels,          // Cm
      AbsoluteLengthMetrics::kCmToPixels / 10.0,   // Mm
      AbsoluteLengthMetrics::kCmToPixels / 40.0,   // Q
      AbsoluteLengthMetrics::kInchesToPixels,      // In
      AbsoluteLengthMetrics::kInchesToPixels / 6,  // Pc
      AbsoluteLengthMetrics::kPointsToPixels,      // Pt
      1.0,                                         // Px
  };
  if (unit == LengthUnit::None) {
    return value;
  }
  return value * kFactors[static_cast<size_t>(unit) - static_cast<size_t>(LengthUnit::Cm)];
}

enum class ViewportAxis : uint8_t { W, H, Inline, Block, Min, Max };

constexpr ViewportAxis GetViewportAxis(LengthUnit unit) {
  if (unit <= LengthUnit::Vmax) {
    constexpr std::array<ViewportAxis, 4> kLegacy = {ViewportAxis::W, ViewportAxis::H,
                                                     ViewportAxis::Min, ViewportAxis::Max};
    return kLegacy[static_cast<size_t>(unit) - static_cast<size_t>(LengthUnit::Vw)];
  }
  if (unit <= LengthUnit::Vb) {
    return unit == LengthUnit::Vi ? ViewportAxis::Inline : ViewportAxis::Block;
  }
  constexpr std::array<ViewportAxis, 6> kGroup = {ViewportAxis::W,      ViewportAxis::H,
                                                  ViewportAxis::Inline, ViewportAxis::Block,
                                                  ViewportAxis::Min,    ViewportAxis::Max};
  return kGroup[(static_cast<size_t>(unit) - static_cast<size_t>(LengthUnit::Svw)) % 6];
}

inline double ResolveViewportLengthToPixels(double value, LengthUnit unit, const Box2d& viewBox,
                                            const FontMetrics& fontMetrics) {
  const double w = fontMetrics.viewportSize ? fontMetrics.viewportSize->x : viewBox.width();
  const double h = fontMetrics.viewportSize ? fontMetrics.viewportSize->y : viewBox.height();
  switch (GetViewportAxis(unit)) {
    case ViewportAxis::W: return value * w / 100.0;
    case ViewportAxis::H: return value * h / 100.0;
    case ViewportAxis::Inline: return value * (fontMetrics.rootVerticalWritingMode ? h : w) / 100.0;
    case ViewportAxis::Block: return value * (fontMetrics.rootVerticalWritingMode ? w : h) / 100.0;
    case ViewportAxis::Min: return value * std::min(w, h) / 100.0;
    case ViewportAxis::Max: return value * std::max(w, h) / 100.0;
  }
  UTILS_UNREACHABLE();
}

inline double ResolveRootFontRelativeLengthToPixels(double value, LengthUnit unit,
                                                    const FontMetrics& fontMetrics) {
  switch (unit) {
    case LengthUnit::Rem: return value * fontMetrics.rootFontSize;
    case LengthUnit::Rex: return value * fontMetrics.rexUnit();
    case LengthUnit::Rcap: return value * fontMetrics.rcapUnit();
    case LengthUnit::Rch: return value * fontMetrics.rchUnit();
    case LengthUnit::Ric: return value * fontMetrics.ricUnit();
    case LengthUnit::Rlh: return value * fontMetrics.rlhUnit();
    default: UTILS_UNREACHABLE();
  }
}

inline double ResolveFontRelativeLengthToPixels(double value, LengthUnit unit,
                                                const FontMetrics& fontMetrics) {
  if (unit == LengthUnit::Rem || unit >= LengthUnit::Rex) {
    return ResolveRootFontRelativeLengthToPixels(value, unit, fontMetrics);
  }
  switch (unit) {
    case LengthUnit::Em: return value * fontMetrics.fontSize;
    case LengthUnit::Ex: return value * fontMetrics.exUnit();
    case LengthUnit::Ch: return value * fontMetrics.chUnit();
    case LengthUnit::Cap: return value * fontMetrics.capUnit();
    case LengthUnit::Ic: return value * fontMetrics.icUnit();
    case LengthUnit::Lh: return value * fontMetrics.lhUnit();
    default: UTILS_UNREACHABLE();
  }
}

}  // namespace details

/**
 * Resolve a single scalar length value with \p unit to pixels.
 *
 * @param value Numeric value in \p unit.
 * @param unit CSS length unit.
 * @param viewBox ViewBox for percentage conversions and viewport fallback.
 * @param fontMetrics Font and viewport metrics.
 * @param extent ViewBox axis for percentage conversions.
 * @return Resolved length in pixels.
 */
inline double ResolveLengthUnitToPixels(double value, LengthUnit unit, const Box2d& viewBox,
                                        const FontMetrics& fontMetrics,
                                        LengthExtent extent = LengthExtent::Mixed) {
  if (unit == LengthUnit::Percent) {
    return details::ResolvePercentLengthToPixels(value, viewBox, extent);
  }
  if (IsAbsoluteLengthUnit(unit)) {
    return details::ResolveAbsoluteLengthToPixels(value, unit);
  }
  if (IsViewportLengthUnit(unit)) {
    return details::ResolveViewportLengthToPixels(value, unit, viewBox, fontMetrics);
  }
  return details::ResolveFontRelativeLengthToPixels(value, unit, fontMetrics);
}

}  // namespace donner
