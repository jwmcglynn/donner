/// @file
/// JPEG files that lack some of their image data, but which stb_image still decodes. The pixels
/// without data must have a fixed value.
///
/// This file compiles the decoder a second time, with an allocator that fills new memory with a
/// known byte. The decoder itself is the one that Donner uses.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace donner::svg {
namespace {

std::uint8_t gFillByte = 0;

void* AllocateFilled(std::size_t size) {
  void* memory = std::malloc(size);
  if (memory != nullptr) {
    std::memset(memory, gFillByte, size);
  }
  return memory;
}

void* ReallocateFilled(void* memory, std::size_t oldSize, std::size_t newSize) {
  void* replacement = AllocateFilled(newSize);
  if (replacement != nullptr && memory != nullptr) {
    std::memcpy(replacement, memory, std::min(oldSize, newSize));
    std::free(memory);
  }
  return replacement;
}

}  // namespace
}  // namespace donner::svg

// The same decoders as in third_party/BUILD.stb.
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_MALLOC(size) donner::svg::AllocateFilled(size)
#define STBI_REALLOC_SIZED(memory, oldSize, newSize) \
  donner::svg::ReallocateFilled(memory, oldSize, newSize)
#define STBI_FREE(memory) std::free(memory)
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

const Bytes kStart = {0xFF, 0xD8};
const Bytes kEnd = {0xFF, 0xD9};

/// One gray component, 16 x 8 pixels: two blocks.
const Bytes kGrayFrame = {0xFF, 0xC0, 0x00, 0x0B, 8, 0, 8, 0, 16, 1, 1, 0x11, 0};
const Bytes kProgressiveGrayFrame = {0xFF, 0xC2, 0x00, 0x0B, 8, 0, 8, 0, 16, 1, 1, 0x11, 0};
/// Components named R, G and B, which are not converted. Also 16 x 8 pixels.
const Bytes kRgbFrame = {0xFF, 0xC0, 0x00, 0x11, 8,    0, 8,   0,    16, 3,
                         'R',  0x11, 0,    'G',  0x11, 0, 'B', 0x11, 0};

/// Huffman tables with one code, the bit 0. It means "no difference" in the first table, and "no
/// more coefficients in this block" in the second.
const Bytes kHuffmanTables = {
    0xFF, 0xC4, 0x00, 0x26,                                            //
    0x00, 1,    0,    0,    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  //
    0x10, 1,    0,    0,    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

/// A quantization table of ones, so that every coefficient counts.
Bytes QuantizationTable() {
  Bytes result = {0xFF, 0xDB, 0x00, 0x43, 0x00};
  result.insert(result.end(), 64, 1);
  return result;
}

/// The start of a scan with the first component, whose name is \p component.
Bytes ScanHeader(std::uint8_t component) {
  return {0xFF, 0xDA, 0x00, 0x08, 1, component, 0x00, 0, 63, 0};
}

/// The first two bits are a block without coefficients, which is gray (128).
const Bytes kOneOrTwoGrayBlocks = {0x0F};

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

constexpr Pixel kBlack = {0, 0, 0, 255};
constexpr Pixel kGray = {128, 128, 128, 255};

/// The pixels of the left and of the right block.
std::vector<Pixel> Blocks(Pixel left, Pixel right) {
  std::vector<Pixel> result;
  for (int y = 0; y < 8; ++y) {
    result.insert(result.end(), 8, left);
    result.insert(result.end(), 8, right);
  }
  return result;
}

struct JpegCase {
  std::string name;
  Bytes file;
  std::vector<Pixel> expected;

  friend std::ostream& operator<<(std::ostream& os, const JpegCase& test) {
    return os << test.name;
  }
};

/// Decodes to RGBA like ImageLoader. New memory is filled with \p fillByte.
std::optional<std::vector<Pixel>> Decode(const Bytes& file, std::uint8_t fillByte) {
  gFillByte = fillByte;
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

class JpegMissingDataTest : public testing::TestWithParam<JpegCase> {};

TEST_P(JpegMissingDataTest, PixelsDoNotDependOnTheMemory) {
  for (const std::uint8_t fillByte : {0x00, 0x5A, 0xC3}) {
    SCOPED_TRACE(int{fillByte});
    EXPECT_THAT(Decode(GetParam().file, fillByte), testing::Optional(GetParam().expected));
  }
}

INSTANTIATE_TEST_SUITE_P(
    Files, JpegMissingDataTest,
    testing::Values(
        // This one lacks nothing. It shows that the parts of the other files are valid.
        JpegCase{"Complete",
                 Join({kStart, QuantizationTable(), kHuffmanTables, kGrayFrame, ScanHeader(1),
                       kOneOrTwoGrayBlocks, kEnd}),
                 Blocks(kGray, kGray)},
        JpegCase{"NoScan", Join({kStart, kGrayFrame, kEnd}), Blocks(kBlack, kBlack)},
        JpegCase{"UnknownMarkerAfterTheFrame", Join({kStart, kGrayFrame, {0xFF, 0xC8}}),
                 Blocks(kBlack, kBlack)},
        // Starts with the second scan, which has all coefficients but the first.
        JpegCase{"ProgressiveWithoutTheFirstScan",
                 Join({kStart,
                       QuantizationTable(),
                       kHuffmanTables,
                       kProgressiveGrayFrame,
                       {0xFF, 0xDA, 0x00, 0x08, 1, 1, 0x00, 1, 63, 0},
                       kOneOrTwoGrayBlocks,
                       kEnd}),
                 Blocks(kGray, kGray)},
        JpegCase{"ProgressiveWithoutScan",
                 Join({kStart, QuantizationTable(), kProgressiveGrayFrame, kEnd}),
                 Blocks(kGray, kGray)},
        JpegCase{"ProgressiveWithAnUnknownMarker",
                 Join({kStart, kProgressiveGrayFrame, {0xFF, 0xC8}}), Blocks(kBlack, kBlack)},
        JpegCase{"ColorWithAScanForOneComponent",
                 Join({kStart, QuantizationTable(), kHuffmanTables, kRgbFrame, ScanHeader('R'),
                       kOneOrTwoGrayBlocks, kEnd}),
                 Blocks({128, 0, 0, 255}, {128, 0, 0, 255})},
        // Says that a restart marker follows each block, but ends after the first.
        JpegCase{"StopsAtARestartInterval",
                 Join({kStart,
                       QuantizationTable(),
                       kHuffmanTables,
                       kGrayFrame,
                       {0xFF, 0xDD, 0x00, 0x04, 0x00, 0x01},
                       ScanHeader(1),
                       {0x3F},
                       kEnd}),
                 Blocks(kGray, kBlack)}),
    [](const testing::TestParamInfo<JpegCase>& info) { return info.param.name; });

}  // namespace
}  // namespace donner::svg
