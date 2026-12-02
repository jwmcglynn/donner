#pragma once
/// @file

#include <cmath>
#include <utility>

#include "donner/base/Box.h"
#include "donner/base/CssMathExpr.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/MathUtils.h"
#include "donner/base/RcString.h"
#include "donner/base/RelativeLengthMetrics.h"

namespace donner {

/**
 * A parsed CSS `<length-percentage>` value, as defined by
 * https://www.w3.org/TR/css-values-4/#typedef-length-percentage
 *
 * A length is either a numeric value paired with a \ref LengthUnit, or a deferred CSS math
 * expression (\ref CssMathExpr) when context-dependent units (such as `%`, `em`, `lh`, `cap`, or
 * viewport units) remain to be resolved at layout or render time.
 *
 * @tparam T Value storage type, typically double.
 */
template <typename T>
struct Length {
  /// The unit identifier for the length.
  using Unit = LengthUnit;
  /// ViewBox extent selector for percentage resolution.
  using Extent = LengthExtent;

  /// The numeric value of the length (always 0 when \ref mathExpr is non-null).
  T value = T(0);
  /// The unit identifier of the length.
  Unit unit = Unit::None;
  /// Optional deferred CSS math expression (null for literal and constant-folded lengths).
  CssMathExprPtr mathExpr;

  /// Default constructor, initializes to unitless 0.
  Length() = default;

  /**
   * Construct a length from a value and unit.
   *
   * @param value The numeric value of the length.
   * @param unit The unit identifier of the length.
   */
  explicit Length(T value, Unit unit = Unit::None) : value(value), unit(unit) {}

  /**
   * Construct a deferred length backed by a compiled CSS math expression.
   *
   * @param expr Non-null compiled CSS math expression.
   */
  static Length FromMathExpr(CssMathExprPtr expr) {
    Length result(T(0), Unit::Px);
    result.mathExpr = std::move(expr);
    return result;
  }

  /// Returns true if this length is backed by a deferred CSS math expression.
  bool hasMathExpr() const { return static_cast<bool>(mathExpr); }

  /// Returns true if resolving this length requires a percentage basis.
  bool usesPercentage() const {
    return unit == Unit::Percent || (mathExpr && mathExpr->usesPercentage());
  }

  /// Returns true if resolving this length depends on viewport dimensions.
  bool usesViewportUnit() const {
    return IsViewportLengthUnit(unit) || (mathExpr && mathExpr->usesViewportUnit());
  }

  /// Equality operator, using near-equals comparison for scalar values and structural equality for
  /// deferred math expressions.
  bool operator==(const Length& other) const {
    if (hasMathExpr() || other.hasMathExpr()) {
      return hasMathExpr() && other.hasMathExpr() && *mathExpr == *other.mathExpr;
    }
    if (unit != other.unit) {
      return false;
    }

    return NearEquals(value, other.value);
  }

  /// Spaceship operator, ordered by math presence, then unit or expression, then value.
  std::partial_ordering operator<=>(const Length& other) const {
    if (hasMathExpr() != other.hasMathExpr()) {
      return hasMathExpr() <=> other.hasMathExpr();
    }
    if (hasMathExpr()) {
      return *mathExpr <=> *other.mathExpr;
    }
    if (unit != other.unit) {
      return std::partial_ordering(unit <=> other.unit);
    }
    if (NearEquals(value, other.value)) {
      return std::partial_ordering::equivalent;
    }
    return value <=> other.value;
  }

  /// Returns true if the length is an absolute dimension (not a percentage, relative unit, or
  /// deferred math expression).
  bool isAbsoluteSize() const { return !hasMathExpr() && IsAbsoluteLengthUnit(unit); }

  /// Returns true if resolving this length requires font-table metrics (`ex`, `cap`, `ch`, `ic`,
  /// `lh`, `r*`, or a deferred CSS math expression referencing one).
  bool usesFontMetricUnit() const {
    return IsFontMetricLengthUnit(unit) || (hasMathExpr() && mathExpr->usesFontMetricUnit());
  }

  /**
   * Convert the length to pixels, following the CSS Values and Units Level 4 rules.
   *
   * @param viewBox ViewBox of the element for computing percentage conversions, also used for
   *   viewport units when \p fontMetrics has no viewport size.
   * @param fontMetrics Font size and viewport metrics for relative units.
   * @param extent Which extent of the viewBox to use for percentage lengths.
   * @return Length in pixels.
   */
  T toPixels(const Box2<T>& viewBox, const FontMetrics& fontMetrics,
             Extent extent = Extent::Mixed) const {
    if (UTILS_PREDICT_FALSE(hasMathExpr())) {
      const Box2d viewBoxD(Vector2d(viewBox.topLeft.x, viewBox.topLeft.y),
                           Vector2d(viewBox.bottomRight.x, viewBox.bottomRight.y));
      return static_cast<T>(mathExpr->evaluate(viewBoxD, fontMetrics, extent));
    }
    const Box2d viewBoxD(Vector2d(viewBox.topLeft.x, viewBox.topLeft.y),
                         Vector2d(viewBox.bottomRight.x, viewBox.bottomRight.y));
    return static_cast<T>(
        ResolveLengthUnitToPixels(static_cast<double>(value), unit, viewBoxD, fontMetrics, extent));
  }

  /**
   * ostream-output operator for Length.
   *
   * @param os The ostream to write to.
   * @param length Length class to output.
   * @return The ostream that was written to, for chaining.
   */
  friend std::ostream& operator<<(std::ostream& os, const Length<T>& length) {
    if (UTILS_PREDICT_FALSE(length.hasMathExpr())) {
      return os << length.mathExpr->toCssText();
    }
    return os << length.value << length.unit;
  }

  /**
   * Serialize this length to its canonical CSS text form, e.g. `10`, `10px`, `50%`, `1.5em`.
   */
  RcString toRcString() const {
    if (UTILS_PREDICT_FALSE(hasMathExpr())) {
      return mathExpr->toCssText();
    }
    const char* suffix = LengthUnitSuffix(unit);
    return RcString::fromFormat("{}{}", detail::FormatNumberForSVG(static_cast<double>(value)),
                                suffix);
  }
};

// Helper typedefs.
/// Shorthand for \ref Length<double>.
using Lengthd = Length<double>;

}  // namespace donner
