/// @file
/// PNG files with palette indices past the end of their palette, which stb_image still decodes. The
/// pixels with such an index must have a fixed value.
///
/// This file compiles the decoder a second time. The build rule of this test sets a compiler flag
/// that fills local variables without an initial value with a known byte. The decoder itself is the
/// one that Donner uses.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <ostream>
#include <vector>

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

struct Pixel {
  std::uint8_t r = 0;
  std::uint8_t g = 0;
  std::uint8_t b = 0;
  std::uint8_t a = 0;

  bool operator==(const Pixel&) const = default;

  friend std::ostream& operator<<(std::ostream& os, const Pixel& pixel) {
    return os << "(" << int{pixel.r} << ", " << int{pixel.g} << ", " << int{pixel.b} << ", "
              << int{pixel.a} << ")";
  }
};

constexpr Pixel kTransparentBlack = {0, 0, 0, 0};

/// Decodes to RGBA like ImageLoader.
std::optional<std::vector<Pixel>> Decode(const Bytes& file) {
  int width = 0;
  int height = 0;
  int channels = 0;
  stbi_uc* data = stbi_load_from_memory(file.data(), static_cast<int>(file.size()), &width, &height,
                                        &channels, 4);
  if (data == nullptr) {
    return std::nullopt;
  }
  std::vector<Pixel> result;
  for (int i = 0; i < width * height; ++i) {
    result.push_back({data[i * 4], data[i * 4 + 1], data[i * 4 + 2], data[i * 4 + 3]});
  }
  stbi_image_free(data);
  return result;
}

TEST(PngShortPaletteTest, IndicesPastTheEndAreTransparentBlack) {
  EXPECT_THAT(Decode(Join({kStart, kPalette, kPixels, kEnd})),
              testing::Optional(testing::ElementsAre(Pixel{0, 255, 0, 255}, kTransparentBlack,
                                                     kTransparentBlack, kTransparentBlack)));
}

TEST(PngShortPaletteTest, IndicesPastTheEndAreTransparentBlackWithPaletteAlpha) {
  EXPECT_THAT(Decode(Join({kStart, kPalette, kPaletteAlpha, kPixels, kEnd})),
              testing::Optional(testing::ElementsAre(Pixel{0, 255, 0, 128}, kTransparentBlack,
                                                     kTransparentBlack, kTransparentBlack)));
}

}  // namespace
}  // namespace donner::svg
