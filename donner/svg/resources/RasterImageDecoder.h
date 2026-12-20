#pragma once
/// @file
/// Internal bounded raster-byte inspection and decoding shared by image and font resources.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "donner/svg/resources/ImageResource.h"

namespace donner::svg::details {

/// Dimensions and exact tightly packed RGBA cost accepted by the raster decoder.
struct RasterImageInfo {
  int width = 0;
  int height = 0;
  std::size_t rgbaBytes = 0;

  bool operator==(const RasterImageInfo&) const = default;
};

/// Inspect supported raster bytes without materializing pixels.
[[nodiscard]] std::optional<RasterImageInfo> InspectRasterImage(
    std::span<const std::uint8_t> encoded, std::size_t maximumDecodedBytes);

/// Decode only when current inspection still equals \p admitted and stays within \p maximum.
[[nodiscard]] std::optional<ImageResource> DecodeRasterImage(std::span<const std::uint8_t> encoded,
                                                             const RasterImageInfo& admitted,
                                                             std::size_t maximumDecodedBytes);

}  // namespace donner::svg::details
