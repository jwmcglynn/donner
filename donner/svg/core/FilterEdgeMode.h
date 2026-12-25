#pragma once
/// @file

#include <array>
#include <cstdint>
#include <ostream>
#include <string_view>

#include "donner/svg/core/EnumKeywords.h"

namespace donner::svg {

/**
 * How a filter primitive extends its input image past the edges, from the `edgeMode` attribute of
 * \ref xml_feGaussianBlur and \ref xml_feConvolveMatrix.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-fegaussianblur-edgemode
 */
enum class FilterEdgeMode : uint8_t {
  None,       ///< Transparent black pixels.
  Duplicate,  ///< The nearest edge pixel.
  Wrap,       ///< Pixels from the opposite edge.
};

/// Attribute keywords of \ref FilterEdgeMode, in the order of its enumerators.
inline constexpr std::array<std::string_view, 3> kFilterEdgeModeKeywords = {"none", "duplicate",
                                                                            "wrap"};

/// ostream output operator for \ref FilterEdgeMode, writes the attribute keyword.
inline std::ostream& operator<<(std::ostream& os, FilterEdgeMode value) {
  return os << KeywordFromEnum(kFilterEdgeModeKeywords, value);
}

}  // namespace donner::svg
