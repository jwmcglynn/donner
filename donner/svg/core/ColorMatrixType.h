#pragma once
/// @file

#include <array>
#include <cstdint>
#include <ostream>
#include <string_view>

#include "donner/svg/core/EnumKeywords.h"

namespace donner::svg {

/**
 * Matrix operation of an \ref xml_feColorMatrix filter primitive, from its `type` attribute.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-fecolormatrix-type
 */
enum class ColorMatrixType : uint8_t {
  Matrix,            ///< [DEFAULT] A full 5x4 matrix, 20 values in row order.
  Saturate,          ///< Saturation adjustment, one value.
  HueRotate,         ///< Hue rotation, one angle in degrees.
  LuminanceToAlpha,  ///< Luminance to alpha conversion, no values.
};

/// Attribute keywords of \ref ColorMatrixType, in the order of its enumerators.
inline constexpr std::array<std::string_view, 4> kColorMatrixTypeKeywords = {
    "matrix", "saturate", "hueRotate", "luminanceToAlpha"};

/// ostream output operator for \ref ColorMatrixType, writes the attribute keyword.
inline std::ostream& operator<<(std::ostream& os, ColorMatrixType value) {
  return os << KeywordFromEnum(kColorMatrixTypeKeywords, value);
}

}  // namespace donner::svg
