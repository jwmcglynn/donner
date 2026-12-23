#pragma once
/// @file

#include <array>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string_view>

#include "donner/base/Utils.h"

namespace donner::svg {

/**
 * CSS `mix-blend-mode` property values for compositing blend modes.
 *
 * Maps to tiny_skia::BlendMode values at the renderer level.
 */
enum class MixBlendMode : uint8_t {
  Normal = 0,        ///< [DEFAULT] Source over destination (no blending effect).
  Multiply = 1,      ///< Component-wise multiply.
  Screen = 2,        ///< Inverse multiply.
  Overlay = 3,       ///< Multiply or screen based on destination.
  Darken = 4,        ///< Minimum of source and destination.
  Lighten = 5,       ///< Maximum of source and destination.
  ColorDodge = 6,    ///< Brighten destination toward source.
  ColorBurn = 7,     ///< Darken destination toward source.
  HardLight = 8,     ///< Multiply or screen based on source.
  SoftLight = 9,     ///< Soft version of hard light.
  Difference = 10,   ///< Absolute difference.
  Exclusion = 11,    ///< Similar to Difference but lower contrast.
  Hue = 12,          ///< Source hue, destination saturation and luminosity.
  Saturation = 13,   ///< Source saturation, destination hue and luminosity.
  Color = 14,        ///< Source hue and saturation, destination luminosity.
  Luminosity = 15,   ///< Source luminosity, destination hue and saturation.
  PlusLighter = 16,  ///< Clamped sum of premultiplied source and destination.
};

/// ostream output operator for \ref MixBlendMode.
/// @param os Output stream to write to.
/// @param value Blend mode enum value to format.
inline std::ostream& operator<<(std::ostream& os, MixBlendMode value) {
  static constexpr auto kNames = [] {
    std::array<std::string_view, static_cast<std::size_t>(MixBlendMode::PlusLighter) + 1> names{};
    names[static_cast<std::size_t>(MixBlendMode::Normal)] = "normal";
    names[static_cast<std::size_t>(MixBlendMode::Multiply)] = "multiply";
    names[static_cast<std::size_t>(MixBlendMode::Screen)] = "screen";
    names[static_cast<std::size_t>(MixBlendMode::Overlay)] = "overlay";
    names[static_cast<std::size_t>(MixBlendMode::Darken)] = "darken";
    names[static_cast<std::size_t>(MixBlendMode::Lighten)] = "lighten";
    names[static_cast<std::size_t>(MixBlendMode::ColorDodge)] = "color-dodge";
    names[static_cast<std::size_t>(MixBlendMode::ColorBurn)] = "color-burn";
    names[static_cast<std::size_t>(MixBlendMode::HardLight)] = "hard-light";
    names[static_cast<std::size_t>(MixBlendMode::SoftLight)] = "soft-light";
    names[static_cast<std::size_t>(MixBlendMode::Difference)] = "difference";
    names[static_cast<std::size_t>(MixBlendMode::Exclusion)] = "exclusion";
    names[static_cast<std::size_t>(MixBlendMode::Hue)] = "hue";
    names[static_cast<std::size_t>(MixBlendMode::Saturation)] = "saturation";
    names[static_cast<std::size_t>(MixBlendMode::Color)] = "color";
    names[static_cast<std::size_t>(MixBlendMode::Luminosity)] = "luminosity";
    names[static_cast<std::size_t>(MixBlendMode::PlusLighter)] = "plus-lighter";
    return names;
  }();
  const auto index = static_cast<std::size_t>(value);
  if (index < kNames.size()) {
    return os << kNames[index];
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

}  // namespace donner::svg
