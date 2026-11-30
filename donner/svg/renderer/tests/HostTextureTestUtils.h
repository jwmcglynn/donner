#pragma once
/// @file
/// Host-side helpers for tests that lend GPU textures to `<foreignObject>` frames on Geode.

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/gpu/Descriptors.h"
#include "donner/gpu/Device.h"
#include "donner/gpu/Handles.h"
#include "donner/svg/renderer/RendererImage.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"

namespace donner::svg::test {

/// One RGBA8 texel.
using Texel = std::array<std::uint8_t, 4>;

/// Options for \ref MakeHostTexture.
struct HostTextureOptions {
  /// Texture format.
  gpu::TextureFormat format = gpu::TextureFormat::RGBA8Unorm;
  /// Texture usage; the host writes the texture, so it carries CopyDst too.
  gpu::TextureUsage usage = gpu::TextureUsage::Sampled | gpu::TextureUsage::CopyDst;
};

/**
 * Creates a texture of \p size on \p device and writes \p texel(x, y) into every texel, as a host
 * does before binding a frame: through the device's own queue.
 *
 * @param device Device the texture belongs to.
 * @param size Texture size.
 * @param texel Premultiplied RGBA of each texel.
 * @param options Format and usage.
 */
template <typename TexelFunction>
gpu::Texture MakeHostTexture(geode::GeodeDevice& device, Vector2i size, TexelFunction texel,
                             HostTextureOptions options = {}) {
  gpu::Device& runtime = device.runtimeDevice();
  gpu::Result<gpu::Texture> created = runtime.createTexture(gpu::TextureDescriptor{
      "host texture",
      gpu::Extent2d{static_cast<std::uint32_t>(size.x), static_cast<std::uint32_t>(size.y)},
      options.format, options.usage});
  if (created.hasError()) {
    ADD_FAILURE() << "createTexture failed";
    return gpu::Texture();
  }
  gpu::Texture texture = std::move(created).result();
  // Rows of a texture write start on 256-byte boundaries.
  const std::uint32_t bytesPerRow =
      256u * ((static_cast<std::uint32_t>(size.x) * 4u + 255u) / 256u);
  std::vector<std::uint8_t> data(static_cast<std::size_t>(bytesPerRow) * size.y, 0);
  for (int y = 0; y < size.y; ++y) {
    for (int x = 0; x < size.x; ++x) {
      const Texel value = texel(x, y);
      std::copy(value.begin(), value.end(), data.begin() + y * bytesPerRow + x * 4);
    }
  }
  if (!gpu::HasAllFlags(options.usage, gpu::TextureUsage::CopyDst)) {
    return texture;
  }
  const gpu::Status written = runtime.writeTexture(
      texture, data,
      gpu::TexelCopyBufferLayout{.bytesPerRow = bytesPerRow,
                                 .rowsPerImage = static_cast<std::uint32_t>(size.y)},
      gpu::Extent2d{static_cast<std::uint32_t>(size.x), static_cast<std::uint32_t>(size.y)});
  EXPECT_FALSE(written.hasError()) << "writeTexture failed";
  return texture;
}

}  // namespace donner::svg::test
