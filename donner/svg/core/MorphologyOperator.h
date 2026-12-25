#pragma once
/// @file

#include <array>
#include <cstdint>
#include <ostream>
#include <string_view>

#include "donner/svg/core/EnumKeywords.h"

namespace donner::svg {

/**
 * Operator of an \ref xml_feMorphology filter primitive, from its `operator` attribute.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-femorphology-operator
 */
enum class MorphologyOperator : uint8_t {
  Erode,   ///< [DEFAULT] Per-channel minimum in the window, which makes the input thinner.
  Dilate,  ///< Per-channel maximum in the window, which makes the input thicker.
};

/// Attribute keywords of \ref MorphologyOperator, in the order of its enumerators.
inline constexpr std::array<std::string_view, 2> kMorphologyOperatorKeywords = {"erode", "dilate"};

/// ostream output operator for \ref MorphologyOperator, writes the attribute keyword.
inline std::ostream& operator<<(std::ostream& os, MorphologyOperator value) {
  return os << KeywordFromEnum(kMorphologyOperatorKeywords, value);
}

}  // namespace donner::svg
