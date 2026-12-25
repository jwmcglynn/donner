#pragma once
/// @file

#include <array>
#include <cstdint>
#include <ostream>
#include <string_view>

#include "donner/svg/core/EnumKeywords.h"

namespace donner::svg {

/**
 * Transfer function of one color channel in an \ref xml_feComponentTransfer filter primitive, from
 * the `type` attribute of \ref xml_feFuncR, \ref xml_feFuncG, \ref xml_feFuncB and
 * \ref xml_feFuncA. `C` is the input value of the channel.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-fecomponenttransfer-type
 */
enum class TransferFunctionType : uint8_t {
  Identity,  ///< [DEFAULT] No change.
  Table,     ///< Linear interpolation between the values of a lookup table.
  Discrete,  ///< Step function over the values of a lookup table.
  Linear,    ///< `slope * C + intercept`.
  Gamma,     ///< `amplitude * pow(C, exponent) + offset`.
};

/// Attribute keywords of \ref TransferFunctionType, in the order of its enumerators.
inline constexpr std::array<std::string_view, 5> kTransferFunctionTypeKeywords = {
    "identity", "table", "discrete", "linear", "gamma"};

/// ostream output operator for \ref TransferFunctionType, writes the attribute keyword.
inline std::ostream& operator<<(std::ostream& os, TransferFunctionType value) {
  return os << KeywordFromEnum(kTransferFunctionTypeKeywords, value);
}

}  // namespace donner::svg
