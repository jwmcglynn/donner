/// @file
/// Fuzzes the `svg_video` example's IVF reader, which parses untrusted files.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <variant>

#include "examples/svg_video_media.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const donner::example::VideoLimits limits{
      .maxDimension = 4096, .maxFrameBytes = 1u << 16, .maxFrames = 256};
  const donner::example::IvfParseResult parsed =
      donner::example::ParseIvf(std::span<const std::uint8_t>(data, size), limits);
  if (const auto* file = std::get_if<donner::example::IvfFile>(&parsed)) {
    // Every frame view lies inside the input and within the limits.
    std::size_t total = 0;
    for (const std::span<const std::uint8_t> frame : file->frames) {
      if (frame.empty() || frame.size() > limits.maxFrameBytes || frame.data() < data ||
          frame.data() + frame.size() > data + size) {
        __builtin_trap();
      }
      total += frame.size();
    }
    if (total > size || file->frames.size() > limits.maxFrames) {
      __builtin_trap();
    }
  }
  return 0;
}
