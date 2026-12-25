#pragma once
/// @file

#include <array>
#include <cstdint>
#include <ostream>
#include <string_view>

#include "donner/svg/core/EnumKeywords.h"

namespace donner::svg {

/**
 * Noise function of an \ref xml_feTurbulence filter primitive, from its `type` attribute.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-feturbulence-type
 */
enum class TurbulenceType : uint8_t {
  FractalNoise,  ///< Sum of the noise octaves.
  Turbulence,    ///< [DEFAULT] Sum of the absolute values of the noise octaves.
};

/// Attribute keywords of \ref TurbulenceType, in the order of its enumerators.
inline constexpr std::array<std::string_view, 2> kTurbulenceTypeKeywords = {"fractalNoise",
                                                                            "turbulence"};

/// ostream output operator for \ref TurbulenceType, writes the attribute keyword.
inline std::ostream& operator<<(std::ostream& os, TurbulenceType value) {
  return os << KeywordFromEnum(kTurbulenceTypeKeywords, value);
}

}  // namespace donner::svg
