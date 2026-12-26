#pragma once
/// @file

#include <cstdint>
#include <ostream>

#include "donner/base/Utils.h"

namespace donner::svg {

/**
 * The parsed result of the CSS `transform-box` property.
 *
 * Defines the reference box for `transform` percentage values and `transform-origin` percentage
 * resolution. For SVG elements without an associated CSS layout box, `content-box` maps to
 * `fill-box` (object bounding box) and `border-box` maps to `stroke-box` (stroke bounding box).
 *
 * @see https://drafts.csswg.org/css-transforms-1/#transform-box
 */
enum class TransformBox : uint8_t {
  ContentBox,  ///< `content-box`: CSS content box, or `fill-box` for SVG elements without one.
  BorderBox,   ///< `border-box`: CSS border box, or `stroke-box` for SVG elements without one.
  FillBox,     ///< `fill-box`: Object bounding box.
  StrokeBox,   ///< `stroke-box`: Stroke bounding box.
  ViewBox,     ///< [DEFAULT] `view-box`: Nearest SVG viewport.
};

/// Ostream output operator for \ref TransformBox, outputs the CSS keyword.
inline std::ostream& operator<<(std::ostream& os, TransformBox value) {
  switch (value) {
    case TransformBox::ContentBox: return os << "content-box";
    case TransformBox::BorderBox: return os << "border-box";
    case TransformBox::FillBox: return os << "fill-box";
    case TransformBox::StrokeBox: return os << "stroke-box";
    case TransformBox::ViewBox: return os << "view-box";
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

}  // namespace donner::svg
