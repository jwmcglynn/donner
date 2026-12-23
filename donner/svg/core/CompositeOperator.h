#pragma once
/// @file

#include <cstdint>
#include <ostream>

#include "donner/base/Utils.h"

namespace donner::svg {

/**
 * Compositing operation of an \ref xml_feComposite filter primitive, from its `operator` attribute.
 * The `in` input is the source and `in2` is the destination.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-fecomposite-operator
 */
enum class CompositeOperator : uint8_t {
  Over,        ///< [DEFAULT] Source over destination.
  In,          ///< Source where the destination is opaque.
  Out,         ///< Source where the destination is transparent.
  Atop,        ///< Source over destination, kept only where the destination is opaque.
  Xor,         ///< Source and destination where they do not overlap.
  Lighter,     ///< Sum of source and destination.
  Arithmetic,  ///< `k1*in*in2 + k2*in + k3*in2 + k4`.
};

/// ostream output operator for \ref CompositeOperator, writes the attribute keyword.
inline std::ostream& operator<<(std::ostream& os, CompositeOperator value) {
  switch (value) {
    case CompositeOperator::Over: return os << "over";
    case CompositeOperator::In: return os << "in";
    case CompositeOperator::Out: return os << "out";
    case CompositeOperator::Atop: return os << "atop";
    case CompositeOperator::Xor: return os << "xor";
    case CompositeOperator::Lighter: return os << "lighter";
    case CompositeOperator::Arithmetic: return os << "arithmetic";
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

}  // namespace donner::svg
