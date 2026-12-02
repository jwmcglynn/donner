#pragma once
/// @file

#include <cstdint>
#include <ostream>
#include <utility>

#include "donner/base/CssMathExpr.h"
#include "donner/base/Length.h"

namespace donner::svg {

/**
 * Computed or specified value for the CSS `line-height` property.
 *
 * - `Normal`: Uses the font's normal line height metrics (or `1.2 * fontSize` fallback).
 * - `Number`: Unitless multiplier (`number * elementFontSize`), inherited as the multiplier.
 * - `Length`: Length or percentage (including deferred CSS math expressions); percentages and
 *   `em` resolve against the declaring element's computed `font-size` and inherit as the resolved
 *   length.
 */
struct LineHeight {
  /// Value representation for `line-height`.
  enum class Kind : uint8_t {
    Normal,  ///< `normal` keyword.
    Number,  ///< Unitless multiplier (e.g., `1.25` or `calc(1lh / 16px)`).
    Length,  ///< Explicit length or percentage (e.g., `20px`, `125%`, `calc(1em + 4px)`).
  };

  Kind kind = Kind::Normal;   ///< Active value kind.
  CssMathScalar number;       ///< Unitless multiplier when `kind == Kind::Number`.
  Lengthd length;             ///< Length/percentage when `kind == Kind::Length`.
  uint16_t ancestorHops = 0;  ///< Inheritance distance to the declaring ancestor (0 = local).

  /// Create a `normal` line-height.
  static LineHeight Normal() { return LineHeight{Kind::Normal, CssMathScalar(), Lengthd(), 0}; }

  /// Create a constant unitless multiplier line-height.
  static LineHeight Number(double multiplier) {
    return LineHeight{Kind::Number, CssMathScalar(multiplier), Lengthd(), 0};
  }

  /// Create a unitless multiplier line-height from a scalar (possibly deferred math).
  static LineHeight Number(CssMathScalar multiplier) {
    return LineHeight{Kind::Number, std::move(multiplier), Lengthd(), 0};
  }

  /// Create a length or percentage line-height.
  static LineHeight Length(Lengthd len) {
    return LineHeight{Kind::Length, CssMathScalar(), std::move(len), 0};
  }

  /// Returns true if this line-height is `normal`.
  bool isNormal() const { return kind == Kind::Normal; }

  /// Returns true if this line-height is a unitless multiplier.
  bool isNumber() const { return kind == Kind::Number; }

  /// Returns true if this line-height is a length or percentage.
  bool isLength() const { return kind == Kind::Length; }

  /// Returns true if this line-height holds a deferred CSS math expression.
  bool hasMathExpr() const {
    return (kind == Kind::Number && !number.isConstant()) ||
           (kind == Kind::Length && length.hasMathExpr());
  }

  /// Equality comparison (compares CSS value; ignores inheritance provenance `ancestorHops`).
  bool operator==(const LineHeight& other) const {
    return kind == other.kind && number == other.number && length == other.length;
  }

  /// Stream formatting for diagnostics and tests.
  friend std::ostream& operator<<(std::ostream& os, const LineHeight& lh) {
    switch (lh.kind) {
      case Kind::Normal: return os << "normal";
      case Kind::Number:
        if (lh.number.expr) {
          return os << lh.number.expr->toCssText();
        }
        return os << lh.number.constantValue;
      case Kind::Length: return os << lh.length;
    }
    return os;
  }
};

}  // namespace donner::svg
