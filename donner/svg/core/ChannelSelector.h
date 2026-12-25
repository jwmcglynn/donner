#pragma once
/// @file

#include <array>
#include <cstdint>
#include <ostream>
#include <string_view>

#include "donner/svg/core/EnumKeywords.h"

namespace donner::svg {

/**
 * Color channel that an \ref xml_feDisplacementMap filter primitive reads from its second input,
 * from the `xChannelSelector` and `yChannelSelector` attributes.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-fedisplacementmap-xchannelselector
 */
enum class ChannelSelector : uint8_t {
  R,  ///< Red.
  G,  ///< Green.
  B,  ///< Blue.
  A,  ///< [DEFAULT] Alpha.
};

/// Attribute keywords of \ref ChannelSelector, in the order of its enumerators.
inline constexpr std::array<std::string_view, 4> kChannelSelectorKeywords = {"R", "G", "B", "A"};

/// ostream output operator for \ref ChannelSelector, writes the attribute keyword.
inline std::ostream& operator<<(std::ostream& os, ChannelSelector value) {
  return os << KeywordFromEnum(kChannelSelectorKeywords, value);
}

}  // namespace donner::svg
