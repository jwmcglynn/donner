#pragma once
/// @file

#include <algorithm>
#include <cmath>
#include <span>

#include "donner/base/Box.h"
#include "donner/base/Length.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"

namespace donner::svg::details {

/// True when \p value is neither NaN nor infinite.
inline bool IsFiniteNumber(double value) {
  return std::isfinite(value);
}

/// True when \p length has a finite numeric value.
inline bool IsFiniteLength(const Lengthd& length) {
  return std::isfinite(length.value);
}

/// True when all four coordinates and the derived width/height of \p box are finite.
inline bool IsFiniteBox(const Box2d& box) {
  if (!std::isfinite(box.topLeft.x) || !std::isfinite(box.topLeft.y) ||
      !std::isfinite(box.bottomRight.x) || !std::isfinite(box.bottomRight.y)) {
    return false;
  }
  const Vector2d size = box.size();
  return std::isfinite(size.x) && std::isfinite(size.y);
}

/// True when all six affine coefficients of \p transform are finite.
inline bool IsFiniteTransform(const Transform2d& transform) {
  return std::ranges::all_of(transform.data,
                             [](double entry) { return std::isfinite(entry); });
}

/// True when every value in \p values is finite.
inline bool AllFiniteDoubles(std::span<const double> values) {
  return std::ranges::all_of(values, [](double value) { return std::isfinite(value); });
}

/// True when every length in \p values has a finite numeric value.
inline bool AllFiniteLengths(std::span<const Lengthd> values) {
  return std::ranges::all_of(values, [](const Lengthd& value) { return IsFiniteLength(value); });
}

/// True when both coordinates of every point in \p points are finite.
inline bool AllFinitePoints(std::span<const Vector2d> points) {
  return std::ranges::all_of(points, [](const Vector2d& point) {
    return std::isfinite(point.x) && std::isfinite(point.y);
  });
}

}  // namespace donner::svg::details
