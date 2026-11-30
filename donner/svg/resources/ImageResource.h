#pragma once
/// @file

#include <cstddef>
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

  /// Bytes \ref animation keeps (its shared encoded file and frame index), charged to the decoded
  /// image admission with \ref data. Zero without an animation.
  std::size_t retainedAnimationBytes = 0;
};

}  // namespace donner::svg
