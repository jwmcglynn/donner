#pragma once
/// @file

#include <cstdint>
#include <memory>
#include <vector>

namespace donner::svg {

class GifAnimation;

/// Contains a decoded image resource in RGBA format.
struct ImageResource {
  /// Pixel data in RGBA format.
  std::vector<uint8_t> data;

  /// Width of the image, in pixels.
  int width;

  /// Height of the image, in pixels.
  int height;

  /// For a GIF with more than one admitted frame, its frames, timing and loop count; \ref data
  /// is its first frame. Null for every other image.
  std::shared_ptr<const GifAnimation> animation = nullptr;
};

}  // namespace donner::svg
