/// @file
/// Fuzzes the `svg_video` example's decoder wrapper: parsed IVF frames go through the AV1 decoder
/// and the YUV to RGBA conversion under small limits, covering the wrapper's size, stride and
/// picture-count handling.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>

#include "examples/svg_video_media.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  donner::example::VideoLimits limits;
  limits.maxDimension = 512;
  limits.maxFrameBytes = 1u << 16;
  limits.maxFrames = 64;
  limits.maxDecodedPixels = 4u << 20;
  const donner::example::IvfParseResult parsed =
      donner::example::ParseIvf(std::span<const std::uint8_t>(data, size), limits);
  const auto* file = std::get_if<donner::example::IvfFile>(&parsed);
  if (file == nullptr) {
    return 0;
  }
  donner::example::FrameStream stream(*file, donner::example::CreateAv1Decoder(file->dimensions),
                                      limits);
  while (std::optional<donner::svg::RendererBitmap> frame = stream.next()) {
    // Every returned frame is the declared size, fully populated and opaque.
    const std::size_t expected = static_cast<std::size_t>(file->dimensions.x) *
                                 static_cast<std::size_t>(file->dimensions.y) * 4u;
    if (frame->dimensions != file->dimensions || frame->pixels.size() != expected ||
        frame->pixels[3] != 255) {
      __builtin_trap();
    }
  }
  // Each compressed frame and the final flush may each yield up to maxPendingPictures pictures.
  const std::size_t maxPictures =
      limits.maxFrames * limits.maxPendingPictures + limits.maxPendingPictures;
  if (stream.retainedPictureBytes() != 0 || stream.framesReturned() > maxPictures) {
    __builtin_trap();
  }
  return 0;
}
