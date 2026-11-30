#pragma once
/// @file

#include <cstdint>
#include <vector>

namespace donner::svg {

/// Largest width or height, in pixels, of a raster that Donner decodes or accepts from a host.
inline constexpr int kMaxImageDimension = 16384;

/// Contains a decoded image resource in RGBA format.
struct ImageResource {
  /// Pixel data in RGBA format.
  std::vector<uint8_t> data;

  /// Width of the image, in pixels.
  int width;

  /// Height of the image, in pixels.
  int height;
};

}  // namespace donner::svg
