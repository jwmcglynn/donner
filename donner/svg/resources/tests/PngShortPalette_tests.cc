/// @file
/// PNG files with palette indices past the end of their palette, which stb_image still decodes. The
/// pixels with such an index must have a fixed value.
///
/// This file compiles the decoder a second time. The build rule of this test sets a compiler flag
/// that fills local variables without an initial value with a known byte. The decoder itself is the
/// one that Donner uses.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/RendererImage.h"

// The same decoders as in third_party/BUILD.stb.
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wself-assign"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include <stb/stb_image.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace donner::svg {
namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes Join(std::initializer_list<Bytes> parts) {
  Bytes result;
  for (const Bytes& part : parts) {
    result.insert(result.end(), part.begin(), part.end());
  }
  return result;
}

/// The signature and the header: 4 x 1 pixels with 8-bit palette indices.
const Bytes kStart = {0x89, 'P',  'N',  'G',  0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00,
                      0x0D, 'I',  'H',  'D',  'R',  0x00, 0x00, 0x00, 0x04, 0x00, 0x00,
                      0x00, 0x01, 0x08, 0x03, 0x00, 0x00, 0x00, 0xCE, 0xE2, 0xFF, 0xFF};
/// A palette with one entry, which is green.
const Bytes kPalette = {0x00, 0x00, 0x00, 0x03, 'P',  'L',  'T', 'E',
                        0x00, 0xFF, 0x00, 0x34, 0x5E, 0xC0, 0xA8};
/// Gives the palette entry an alpha of 128.
const Bytes kPaletteAlpha = {0x00, 0x00, 0x00, 0x01, 't',  'R', 'N',
                             'S',  0x80, 0xAD, 0x5E, 0x5B, 0x46};
/// The palette indices 0, 1, 128 and 255.
const Bytes kPixels = {0x00, 0x00, 0x00, 0x10, 'I',  'D',  'A',  'T',  0x78, 0x01,
                       0x01, 0x05, 0x00, 0xFA, 0xFF, 0x00, 0x00, 0x01, 0x80, 0xFF,
                       0x02, 0x07, 0x01, 0x81, 0x4B, 0xF5, 0xE3, 0x5C};
const Bytes kEnd = {0x00, 0x00, 0x00, 0x00, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};

RendererBitmap MakeBitmap(Vector2i size, Bytes pixels) {
  return RendererBitmap{.dimensions = size,
                        .pixels = std::move(pixels),
                        .rowBytes = static_cast<std::size_t>(size.x) * 4u,
                        .alphaType = AlphaType::Unpremultiplied};
}

/// Decodes to RGBA like ImageLoader.
std::optional<RendererBitmap> Decode(const Bytes& file) {
  int width = 0;
  int height = 0;
  int channels = 0;
  stbi_uc* data = stbi_load_from_memory(file.data(), static_cast<int>(file.size()), &width, &height,
                                        &channels, 4);
  if (data == nullptr) {
    return std::nullopt;
  }
  RendererBitmap result = MakeBitmap(
      Vector2i(width, height), Bytes(data, data + static_cast<std::size_t>(width) * height * 4));
  stbi_image_free(data);
  return result;
}

/// Decodes to RGB, so that the palette's alpha is ignored and all pixels are opaque.
std::optional<RendererBitmap> DecodeOpaque(const Bytes& file) {
  int width = 0;
  int height = 0;
  int channels = 0;
  stbi_uc* data = stbi_load_from_memory(file.data(), static_cast<int>(file.size()), &width, &height,
                                        &channels, 3);
  if (data == nullptr) {
    return std::nullopt;
  }
  Bytes pixels;
  for (std::size_t i = 0; i < static_cast<std::size_t>(width) * height; ++i) {
    pixels.insert(pixels.end(), {data[i * 3], data[i * 3 + 1], data[i * 3 + 2], 255});
  }
  stbi_image_free(data);
  return MakeBitmap(Vector2i(width, height), std::move(pixels));
}

struct PngCase {
  std::string_view name;  ///< Refers to a string literal.
  Bytes file;
  std::uint8_t entryAlpha;  ///< The alpha of the only palette entry.

  friend std::ostream& operator<<(std::ostream& os, const PngCase& test) { return os << test.name; }
};

class PngShortPaletteTest : public testing::TestWithParam<PngCase> {};

TEST_P(PngShortPaletteTest, IndicesPastTheEndAreTransparentBlack) {
  const std::string label = "png_short_palette_" + std::string(GetParam().name);
  const std::optional<RendererBitmap> actual = Decode(GetParam().file);
  ASSERT_THAT(actual, testing::Ne(std::nullopt));
  EXPECT_THAT(actual->dimensions, testing::Eq(Vector2i(4, 1)));
  editor::tests::CompareBitmapToBitmap(
      *actual,
      MakeBitmap(Vector2i(4, 1),
                 {0, 255, 0, GetParam().entryAlpha, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}),
      label, editor::tests::PixelmatchIdentityParams());

  // The comparison above does not see the color of a transparent pixel, so compare the colors of
  // the palette without its alpha too.
  const std::optional<RendererBitmap> opaque = DecodeOpaque(GetParam().file);
  ASSERT_THAT(opaque, testing::Ne(std::nullopt));
  EXPECT_THAT(opaque->dimensions, testing::Eq(Vector2i(4, 1)));
  editor::tests::CompareBitmapToBitmap(
      *opaque,
      MakeBitmap(Vector2i(4, 1), {0, 255, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255}),
      label + "_colors", editor::tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    Files, PngShortPaletteTest,
    testing::Values(PngCase{"OpaquePalette", Join({kStart, kPalette, kPixels, kEnd}), 255},
                    PngCase{"PaletteAlpha", Join({kStart, kPalette, kPaletteAlpha, kPixels, kEnd}),
                            128}),
    [](const testing::TestParamInfo<PngCase>& info) { return std::string(info.param.name); });

}  // namespace
}  // namespace donner::svg
