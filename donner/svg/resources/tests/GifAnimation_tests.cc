/// @file
/// Tests for \ref donner::svg::GifAnimation and \ref donner::svg::GifFrameDecoder: frame indexing,
/// timing, loop counts, compositing with each disposal method, limits, and malformed input. The
/// fixtures are built byte by byte here or by Donner's own GIF encoder.

#include "donner/svg/resources/GifAnimation.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <stb/stb_image.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/GifEncoder.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/resources/ImageLoader.h"
#include "donner/svg/resources/ResourceLoaderInterface.h"

namespace donner::svg {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::PixelmatchIdentityParams;
using testing::ElementsAre;
using testing::Eq;
using testing::IsFalse;
using testing::IsTrue;
using testing::NotNull;
using testing::Optional;
using testing::SizeIs;

using Rgb = std::array<std::uint8_t, 3>;
using Rgba = std::array<std::uint8_t, 4>;

const Rgb kRed{255, 0, 0};
const Rgb kGreen{0, 255, 0};
const Rgb kBlue{0, 0, 255};
const Rgb kWhite{255, 255, 255};

/// One frame of a hand-built GIF.
struct FrameSpec {
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  /// Color indices in display order, row by row.
  std::vector<std::uint8_t> indices;
  std::optional<std::vector<Rgb>> localTable;
  bool interlaced = false;
  int disposal = 0;
  std::optional<std::uint8_t> transparentIndex;
  std::uint16_t delayCentiseconds = 10;
  bool graphicControl = true;
  /// Raw LZW data (minimum code size byte, then sub-blocks) replacing the encoded indices.
  std::optional<std::vector<std::uint8_t>> rawImageData;
  /// Raw blocks written after the graphic control extension and before the image descriptor.
  std::vector<std::uint8_t> beforeImage;
};

/// Packs LZW codes of the given widths, least significant bit first, into data sub-blocks after
/// the minimum code size byte.
std::vector<std::uint8_t> PackCodes(int minimumCodeSize,
                                    const std::vector<std::pair<int, int>>& codes) {
  std::vector<std::uint8_t> packed;
  std::uint32_t bits = 0;
  int bitCount = 0;
  for (const auto& [code, width] : codes) {
    bits |= static_cast<std::uint32_t>(code) << bitCount;
    bitCount += width;
    while (bitCount >= 8) {
      packed.push_back(static_cast<std::uint8_t>(bits & 0xff));
      bits >>= 8;
      bitCount -= 8;
    }
  }
  if (bitCount > 0) {
    packed.push_back(static_cast<std::uint8_t>(bits & 0xff));
  }
  std::vector<std::uint8_t> data{static_cast<std::uint8_t>(minimumCodeSize)};
  for (std::size_t offset = 0; offset < packed.size(); offset += 255) {
    const std::size_t length = std::min<std::size_t>(255, packed.size() - offset);
    data.push_back(static_cast<std::uint8_t>(length));
    data.insert(data.end(), packed.begin() + static_cast<std::ptrdiff_t>(offset),
                packed.begin() + static_cast<std::ptrdiff_t>(offset + length));
  }
  data.push_back(0);
  return data;
}

/// LZW data for \p indices that sends a clear code before every literal, so the code width never
/// grows: valid for any decoder, and simple enough to build by hand.
std::vector<std::uint8_t> EncodeIndices(const std::vector<std::uint8_t>& indices) {
  constexpr int kMinimumCodeSize = 8;
  constexpr int kClear = 1 << kMinimumCodeSize;
  std::vector<std::pair<int, int>> codes;
  for (const std::uint8_t index : indices) {
    codes.emplace_back(kClear, kMinimumCodeSize + 1);
    codes.emplace_back(index, kMinimumCodeSize + 1);
  }
  codes.emplace_back(kClear + 1, kMinimumCodeSize + 1);
  return PackCodes(kMinimumCodeSize, codes);
}

/// \p indices of a frame \p height rows high, reordered into the interlaced storage order.
std::vector<std::uint8_t> Interlace(const std::vector<std::uint8_t>& indices, int width,
                                    int height) {
  std::vector<std::uint8_t> stored;
  const std::pair<int, int> passes[] = {{0, 8}, {4, 8}, {2, 4}, {1, 2}};
  for (const auto& [start, step] : passes) {
    for (int row = start; row < height; row += step) {
      stored.insert(stored.end(), indices.begin() + row * width,
                    indices.begin() + (row + 1) * width);
    }
  }
  return stored;
}

void AppendLe16(std::vector<std::uint8_t>& out, int value) {
  out.push_back(static_cast<std::uint8_t>(value & 0xff));
  out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
}

/// Appends a color table padded to the power-of-two size its flags announce, and returns those
/// flag bits.
std::uint8_t AppendColorTable(std::vector<std::uint8_t>& out, const std::vector<Rgb>& table) {
  int sizeBits = 0;
  while ((2 << sizeBits) < static_cast<int>(table.size())) {
    ++sizeBits;
  }
  for (int i = 0; i < (2 << sizeBits); ++i) {
    const Rgb color = i < static_cast<int>(table.size()) ? table[i] : Rgb{0, 0, 0};
    out.insert(out.end(), color.begin(), color.end());
  }
  return static_cast<std::uint8_t>(0x80 | sizeBits);
}

/// Options for a hand-built GIF.
struct GifSpec {
  int width = 4;
  int height = 4;
  std::optional<std::vector<Rgb>> globalTable = std::vector<Rgb>{kRed, kGreen, kBlue, kWhite};
  std::uint8_t backgroundIndex = 0;
  std::optional<std::uint16_t> loopCount;
  std::vector<FrameSpec> frames;
};

std::vector<std::uint8_t> BuildGif(const GifSpec& spec) {
  std::vector<std::uint8_t> out = {'G', 'I', 'F', '8', '9', 'a'};
  AppendLe16(out, spec.width);
  AppendLe16(out, spec.height);
  std::vector<std::uint8_t> table;
  const std::uint8_t tableFlags = spec.globalTable ? AppendColorTable(table, *spec.globalTable) : 0;
  out.push_back(tableFlags);
  out.push_back(spec.backgroundIndex);
  out.push_back(0);
  out.insert(out.end(), table.begin(), table.end());
  if (spec.loopCount) {
    const std::string netscape = "NETSCAPE2.0";
    out.insert(out.end(), {0x21, 0xFF, 11});
    out.insert(out.end(), netscape.begin(), netscape.end());
    out.insert(out.end(), {3, 1});
    AppendLe16(out, *spec.loopCount);
    out.push_back(0);
  }
  for (const FrameSpec& frame : spec.frames) {
    if (frame.graphicControl) {
      out.insert(out.end(), {0x21, 0xF9, 4});
      out.push_back(
          static_cast<std::uint8_t>((frame.disposal << 2) | (frame.transparentIndex ? 1 : 0)));
      AppendLe16(out, frame.delayCentiseconds);
      out.push_back(frame.transparentIndex.value_or(0));
      out.push_back(0);
    }
    out.insert(out.end(), frame.beforeImage.begin(), frame.beforeImage.end());
    out.push_back(0x2C);
    AppendLe16(out, frame.left);
    AppendLe16(out, frame.top);
    AppendLe16(out, frame.width);
    AppendLe16(out, frame.height);
    std::vector<std::uint8_t> local;
    std::uint8_t flags = frame.localTable ? AppendColorTable(local, *frame.localTable) : 0;
    flags |= frame.interlaced ? 0x40 : 0;
    out.push_back(flags);
    out.insert(out.end(), local.begin(), local.end());
    const std::vector<std::uint8_t> data =
        frame.rawImageData
            ? *frame.rawImageData
            : EncodeIndices(frame.interlaced ? Interlace(frame.indices, frame.width, frame.height)
                                             : frame.indices);
    out.insert(out.end(), data.begin(), data.end());
  }
  out.push_back(0x3B);
  return out;
}

/// A frame filling the 4x4 screen with one color index.
FrameSpec Solid(std::uint8_t index, int disposal = 0) {
  return FrameSpec{.width = 4,
                   .height = 4,
                   .indices = std::vector<std::uint8_t>(16, index),
                   .disposal = disposal};
}

/// A frame of one color index over a rectangle.
FrameSpec Rect(int left, int top, int width, int height, std::uint8_t index, int disposal = 0) {
  return FrameSpec{.left = left,
                   .top = top,
                   .width = width,
                   .height = height,
                   .indices = std::vector<std::uint8_t>(std::size_t(width) * height, index),
                   .disposal = disposal};
}

/// A frame declaring \p width x \p height pixels whose image data is \p data, for rectangles too
/// large to list their indices.
FrameSpec Declared(int left, int top, int width, int height, std::vector<std::uint8_t> data) {
  return FrameSpec{.left = left,
                   .top = top,
                   .width = width,
                   .height = height,
                   .rawImageData = std::move(data)};
}

/// A straight-alpha bitmap of \p size filled with \p fill.
svg::RendererBitmap Canvas(Vector2i size, Rgba fill = {0, 0, 0, 0}) {
  svg::RendererBitmap bitmap;
  bitmap.dimensions = size;
  bitmap.rowBytes = std::size_t(size.x) * 4u;
  bitmap.alphaType = svg::AlphaType::Unpremultiplied;
  for (int i = 0; i < size.x * size.y; ++i) {
    bitmap.pixels.insert(bitmap.pixels.end(), fill.begin(), fill.end());
  }
  return bitmap;
}

/// \p bitmap with the rectangle filled with \p color.
svg::RendererBitmap Fill(svg::RendererBitmap bitmap, int left, int top, int width, int height,
                         Rgba color) {
  for (int y = top; y < top + height; ++y) {
    for (int x = left; x < left + width; ++x) {
      std::copy(color.begin(), color.end(),
                bitmap.pixels.begin() + static_cast<std::ptrdiff_t>(y * bitmap.rowBytes + x * 4));
    }
  }
  return bitmap;
}

Rgba Opaque(Rgb color) {
  return {color[0], color[1], color[2], 255};
}

/// The decoder's canvas as a bitmap.
svg::RendererBitmap Snapshot(const GifFrameDecoder& decoder, Vector2i size) {
  svg::RendererBitmap bitmap = Canvas(size);
  bitmap.pixels = decoder.canvas();
  return bitmap;
}

std::shared_ptr<const GifAnimation> Animation(const std::vector<std::uint8_t>& bytes,
                                              const GifAnimationLimits& limits = {}) {
  std::optional<GifAnimation> parsed =
      GifAnimation::Parse(std::make_shared<const std::vector<std::uint8_t>>(bytes), limits);
  return parsed ? std::make_shared<const GifAnimation>(std::move(*parsed)) : nullptr;
}

std::unique_ptr<GifFrameDecoder> Decoder(const std::vector<std::uint8_t>& bytes) {
  std::shared_ptr<const GifAnimation> animation = Animation(bytes);
  EXPECT_THAT(animation, NotNull());
  return animation ? GifFrameDecoder::Create(animation, {}) : nullptr;
}

TEST(GifAnimationTest, IndexesFramesDelaysAndLoopCount) {
  GifSpec spec;
  spec.loopCount = 3;
  spec.frames = {Solid(0), Solid(1), Solid(2), Solid(3)};
  spec.frames[0].delayCentiseconds = 0;   // Clamped to 100 ms.
  spec.frames[1].delayCentiseconds = 1;   // 10 ms, clamped to 100 ms.
  spec.frames[2].delayCentiseconds = 2;   // 20 ms, kept.
  spec.frames[3].graphicControl = false;  // No delay at all, clamped to 100 ms.
  std::shared_ptr<const GifAnimation> animation = Animation(BuildGif(spec));
  ASSERT_THAT(animation, NotNull());
  EXPECT_THAT(animation->size(), Eq(Vector2i(4, 4)));
  ASSERT_THAT(animation->frames(), SizeIs(4));
  std::vector<std::uint32_t> delays;
  for (const GifFrame& frame : animation->frames()) {
    delays.push_back(frame.delayMs);
  }
  EXPECT_THAT(delays, ElementsAre(100u, 100u, 20u, 100u));
  EXPECT_THAT(animation->totalDurationMs(), Eq(320u));
  EXPECT_THAT(animation->loopCount(), Optional(Eq(3)));
}

TEST(GifAnimationTest, LoopCountZeroMeansForeverAndAbsentMeansOnce) {
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1)};
  EXPECT_THAT(Animation(BuildGif(spec))->loopCount(), Eq(std::nullopt));
  spec.loopCount = 0;
  EXPECT_THAT(Animation(BuildGif(spec))->loopCount(), Optional(Eq(0)));
}

TEST(GifAnimationTest, DecodesLazilyOneFramePerCall) {
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1), Solid(2)};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder, NotNull());
  EXPECT_THAT(decoder->currentFrame(), Eq(std::nullopt));
  EXPECT_THAT(decoder->decodedBytesForTesting(), Eq(0u)) << "nothing decodes before advance";
  ASSERT_THAT(decoder->advance(), IsTrue());
  EXPECT_THAT(decoder->currentFrame(), Optional(Eq(0u)));
  EXPECT_THAT(decoder->decodedBytesForTesting(), Eq(64u)) << "one 4x4 RGBA canvas";
  ASSERT_THAT(decoder->advance(), IsTrue());
  ASSERT_THAT(decoder->advance(), IsTrue());
  EXPECT_THAT(decoder->advance(), IsFalse()) << "the end of the frames";
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}), Canvas({4, 4}, Opaque(kBlue)), "gif_last_frame",
                        PixelmatchIdentityParams());

  decoder->restart();
  EXPECT_THAT(decoder->currentFrame(), Eq(std::nullopt));
  EXPECT_THAT(decoder->decodedBytesForTesting(), Eq(0u));
  ASSERT_THAT(decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}), Canvas({4, 4}, Opaque(kRed)), "gif_restart",
                        PixelmatchIdentityParams());
}

TEST(GifAnimationTest, DisposalKeepLeavesTheFrame) {
  GifSpec spec;
  spec.frames = {Solid(0), Rect(1, 1, 2, 2, 1, /*disposal=*/1), Rect(0, 0, 1, 1, 2)};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance() && decoder->advance() && decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}),
                        Fill(Fill(Canvas({4, 4}, Opaque(kRed)), 1, 1, 2, 2, Opaque(kGreen)), 0, 0,
                             1, 1, Opaque(kBlue)),
                        "gif_dispose_keep", PixelmatchIdentityParams());
}

TEST(GifAnimationTest, DisposalRestoreBackgroundClearsToTransparent) {
  GifSpec spec;
  spec.frames = {Solid(0), Rect(1, 1, 2, 2, 1, /*disposal=*/2), Rect(0, 0, 1, 1, 2)};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance() && decoder->advance() && decoder->advance(), IsTrue());
  CompareBitmapToBitmap(
      Snapshot(*decoder, {4, 4}),
      Fill(Fill(Canvas({4, 4}, Opaque(kRed)), 1, 1, 2, 2, {0, 0, 0, 0}), 0, 0, 1, 1, Opaque(kBlue)),
      "gif_dispose_background", PixelmatchIdentityParams());
}

TEST(GifAnimationTest, DisposalRestorePreviousRestoresTheEarlierImage) {
  GifSpec spec;
  spec.frames = {Solid(0), Rect(0, 0, 2, 2, 2, /*disposal=*/1), Rect(1, 1, 2, 2, 1, /*disposal=*/3),
                 Rect(3, 3, 1, 1, 3)};
  std::shared_ptr<const GifAnimation> animation = Animation(BuildGif(spec));
  ASSERT_THAT(animation, NotNull());
  std::unique_ptr<GifFrameDecoder> decoder = GifFrameDecoder::Create(animation, {});
  ASSERT_THAT(decoder->advance() && decoder->advance() && decoder->advance(), IsTrue());
  ASSERT_THAT(decoder->advance(), IsTrue());
  // Frame 2's rectangle goes back to frame 1's image: blue at (1, 1), red elsewhere.
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}),
                        Fill(Fill(Canvas({4, 4}, Opaque(kRed)), 0, 0, 2, 2, Opaque(kBlue)), 3, 3, 1,
                             1, Opaque(kWhite)),
                        "gif_dispose_previous", PixelmatchIdentityParams());
}

TEST(GifAnimationTest, TransparentIndexIsNotDrawn) {
  GifSpec spec;
  FrameSpec overlay = Rect(0, 0, 4, 4, 3);
  overlay.indices[5] = 1;  // (1, 1) green, the rest transparent.
  overlay.transparentIndex = 3;
  spec.frames = {Solid(0), overlay};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance() && decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}),
                        Fill(Canvas({4, 4}, Opaque(kRed)), 1, 1, 1, 1, Opaque(kGreen)),
                        "gif_transparency", PixelmatchIdentityParams());
}

TEST(GifAnimationTest, InterlacedRowsLandInDisplayOrder) {
  GifSpec spec;
  spec.width = 2;
  spec.height = 9;
  FrameSpec frame{.width = 2, .height = 9};
  for (int row = 0; row < 9; ++row) {
    frame.indices.insert(frame.indices.end(), 2, static_cast<std::uint8_t>(row % 4));
  }
  FrameSpec interlaced = frame;
  interlaced.interlaced = true;
  spec.frames = {frame, interlaced};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance(), IsTrue());
  const svg::RendererBitmap progressive = Snapshot(*decoder, {2, 9});
  ASSERT_THAT(decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {2, 9}), progressive, "gif_interlace",
                        PixelmatchIdentityParams());
}

TEST(GifAnimationTest, LocalColorTableOverridesTheGlobalOne) {
  GifSpec spec;
  FrameSpec local = Solid(0);
  local.localTable = std::vector<Rgb>{kWhite, kBlue};
  spec.frames = {Solid(0), local};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance() && decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}), Canvas({4, 4}, Opaque(kWhite)),
                        "gif_local_table", PixelmatchIdentityParams());
}

TEST(GifAnimationTest, FramesPastTheScreenAreClipped) {
  GifSpec spec;
  // Partly outside (bottom right), then wholly outside.
  spec.frames = {Solid(0), Rect(2, 3, 4, 3, 1), Rect(10, 10, 2, 2, 2), Solid(3)};
  std::shared_ptr<const GifAnimation> animation = Animation(BuildGif(spec));
  ASSERT_THAT(animation, NotNull());
  EXPECT_THAT(animation->frames(), SizeIs(2)) << "a frame wholly outside ends admission";
  std::unique_ptr<GifFrameDecoder> decoder = GifFrameDecoder::Create(animation, {});
  ASSERT_THAT(decoder->advance() && decoder->advance(), IsTrue());
  const svg::RendererBitmap clipped =
      Fill(Canvas({4, 4}, Opaque(kRed)), 2, 3, 2, 1, Opaque(kGreen));
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}), clipped, "gif_clip_partial",
                        PixelmatchIdentityParams());
  EXPECT_THAT(decoder->advance(), IsFalse());
}

/// LZW data for a frame of \p pixels pixels of index 1 at minimum code size 2, each code one
/// longer than the last (1, 11, 111, ...), so a run of n codes yields n(n+1)/2 pixels with chains
/// as deep as the table allows. Clears when the table is full.
std::vector<std::uint8_t> LongRuns(std::uint64_t pixels, bool endOfInformation = true) {
  std::vector<std::pair<int, int>> codes{{4, 3}, {1, 3}};
  int next = 6;
  int width = 3;
  std::uint64_t produced = 1;
  while (produced < pixels) {
    if (next == 4095) {
      codes.emplace_back(4, width);
      codes.emplace_back(1, 3);
      next = 6;
      width = 3;
      ++produced;
      continue;
    }
    // Always the entry being defined (the "KwKwK" case): the previous run plus one more 1.
    codes.emplace_back(next, width);
    produced += std::uint64_t(next - 6 + 2);
    ++next;
    if (next == (1 << width) && width < 12) {
      ++width;
    }
  }
  if (endOfInformation) {
    codes.emplace_back(5, width);
  }
  return PackCodes(2, codes);
}

TEST(GifAnimationTest, OversizeFrameDescriptorsAllocateOnlyTheVisiblePart) {
  // A 4x4 screen and a second frame declaring 0xFFFF x 0xFFFF pixels with one short sub-block:
  // the frame needs 4 GiB of indices if sized from its declared rectangle.
  // Its data is clear, literal 1, end of information, as 3-bit codes.
  GifSpec spec;
  spec.frames = {Solid(0), Declared(0, 0, 0xFFFF, 0xFFFF, {2, 2, 0x4C, 0x01, 0})};
  std::shared_ptr<const GifAnimation> animation = Animation(BuildGif(spec));
  ASSERT_THAT(animation, NotNull());
  ASSERT_THAT(animation->frames(), SizeIs(2));
  EXPECT_THAT(animation->retainedBytes(), Optional(Eq(64u + 16u)))
      << "one 4x4 canvas and the 16 visible indices";
  // The admission refuses anything near the declared size, so a regression fails here rather
  // than attempting the allocation.
  std::size_t charged = 0;
  std::unique_ptr<GifFrameDecoder> decoder =
      GifFrameDecoder::Create(animation, [&](std::size_t bytes) {
        charged = bytes;
        return bytes <= 4096u;
      });
  ASSERT_THAT(decoder, NotNull());
  EXPECT_THAT(charged, Eq(64u + 16u));
  ASSERT_THAT(decoder->advance(), IsTrue());
  EXPECT_THAT(decoder->advance(), IsFalse()) << "the short data does not supply every pixel";
}

TEST(GifAnimationTest, OversizeFramesPartlyOutsideTheScreenAreClipped) {
  // A frame at (1, 2) declaring 0xFFFF x 0xFFFF pixels: only its visible 3x2 corner is stored.
  // Its data supplies 4 rows of 0xFFFF pixels in an exponentially growing run, then stops: the
  // decode stops on the data, keeping memory to the visible part either way.
  GifSpec spec;
  spec.frames = {Rect(0, 0, 1, 1, 0), Declared(1, 2, 0xFFFF, 0xFFFF, LongRuns(4u * 0xFFFF))};
  std::shared_ptr<const GifAnimation> animation = Animation(BuildGif(spec));
  ASSERT_THAT(animation, NotNull());
  ASSERT_THAT(animation->frames(), SizeIs(2));
  EXPECT_THAT(animation->retainedBytes(), Optional(Eq(64u + 6u)))
      << "one 4x4 canvas and the 3x2 visible corner";
  std::unique_ptr<GifFrameDecoder> decoder =
      GifFrameDecoder::Create(animation, [](std::size_t bytes) { return bytes <= 4096u; });
  ASSERT_THAT(decoder, NotNull());
  ASSERT_THAT(decoder->advance(), IsTrue());
  EXPECT_THAT(decoder->advance(), IsFalse()) << "the frame is incomplete";
}

TEST(GifAnimationTest, RetainedBytesNarrowOnlyWhenTheyFit) {
  // At the largest screen the format allows, with restore-to-previous: 2 * 0xFFFF^2 * 4 bytes of
  // canvas, which does not fit a 32-bit size; it fits a 64-bit one.
  const Vector2i screen(0xFFFF, 0xFFFF);
  const std::uint64_t pixels = std::uint64_t{0xFFFF} * 0xFFFF;
  EXPECT_THAT(GifRetainedBytes(screen, pixels, true, std::numeric_limits<std::uint32_t>::max()),
              Eq(std::nullopt));
  EXPECT_THAT(GifRetainedBytes(screen, pixels, true, std::numeric_limits<std::uint64_t>::max()),
              Optional(Eq(std::size_t(pixels * 9u))));
  // Exactly at the limit, and one byte past it.
  EXPECT_THAT(GifRetainedBytes(Vector2i(2, 2), 4, false, 20), Optional(Eq(20u)));
  EXPECT_THAT(GifRetainedBytes(Vector2i(2, 2), 4, false, 19), Eq(std::nullopt));
}

TEST(GifAnimationTest, LzwStopsAtTheLastPixel) {
  // A 1x1 second frame whose data could produce millions of pixels through long chains: the
  // decode stops after the first code supplies the pixel.
  GifSpec spec;
  spec.width = 1;
  spec.height = 1;
  FrameSpec tiny = Rect(0, 0, 1, 1, 1);
  tiny.rawImageData = LongRuns(4'000'000);
  spec.frames = {Rect(0, 0, 1, 1, 0), tiny};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance() && decoder->advance(), IsTrue());
  EXPECT_THAT(decoder->lzwStepsForTesting(), Eq(2u)) << "one table entry walked, one pixel";
  EXPECT_THAT(decoder->canvas(), ElementsAre(0, 255, 0, 255));
}

TEST(GifAnimationTest, LzwWorkIsPixelsPlusOneChain) {
  // A 64x64 frame fed by codes whose chains grow to thousands of entries: the work is at most
  // twice the pixel count plus one chain, however long the data.
  GifSpec spec;
  spec.width = 64;
  spec.height = 64;
  FrameSpec frame = Rect(0, 0, 64, 64, 1);
  frame.rawImageData = LongRuns(4'000'000);
  spec.frames = {Rect(0, 0, 1, 1, 0), frame};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance() && decoder->advance(), IsTrue());
  EXPECT_THAT(decoder->lzwStepsForTesting(), testing::Le(2u * 64u * 64u + 4096u));
}

TEST(GifAnimationTest, IndicesPastTheColorTableAreNotDrawn) {
  // A two-entry local table and indices 0 and 3: index 3 has no entry, so it leaves the canvas as
  // it was.
  GifSpec spec;
  FrameSpec second = Rect(0, 0, 4, 4, 3);
  second.localTable = std::vector<Rgb>{kBlue, kWhite};
  for (std::size_t i = 0; i < 8; ++i) {
    second.indices[i] = 0;
  }
  spec.frames = {Solid(0), second};
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(BuildGif(spec));
  ASSERT_THAT(decoder->advance() && decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}),
                        Fill(Canvas({4, 4}, Opaque(kRed)), 0, 0, 4, 2, Opaque(kBlue)),
                        "gif_index_past_table", PixelmatchIdentityParams());
}

TEST(GifAnimationTest, PlainTextExtensionsAreSkippedAndKeepTheGraphicControl) {
  // A graphic control extension, then a plain-text extension, then the image: browsers draw no
  // plain text and apply the graphic control to the image that follows. So does this decoder.
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1)};
  spec.frames[1].delayCentiseconds = 50;
  spec.frames[1].transparentIndex = 1;
  // Label 1, a 12-byte header (text grid, cell size, colors), then the text "hi".
  spec.frames[1].beforeImage = {0x21, 0x01, 12, 0, 0, 0, 0, 4, 0, 4, 0, 1, 1, 0, 1, 2, 'h', 'i', 0};
  std::shared_ptr<const GifAnimation> animation = Animation(BuildGif(spec));
  ASSERT_THAT(animation, NotNull());
  ASSERT_THAT(animation->frames(), SizeIs(2));
  EXPECT_THAT(animation->frames()[1].delayMs, Eq(500u));
  EXPECT_THAT(animation->frames()[1].transparentIndex, Optional(Eq(1)));
  std::unique_ptr<GifFrameDecoder> decoder = GifFrameDecoder::Create(animation, {});
  ASSERT_THAT(decoder->advance() && decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {4, 4}), Canvas({4, 4}, Opaque(kRed)),
                        "gif_plain_text_skipped", PixelmatchIdentityParams());
}

TEST(GifAnimationTest, FirstFrameMatchesTheSingleImageDecode) {
  // A partial first frame with a background index, transparency, interlace and a local table:
  // frame 0 must equal what the single-image decoder produces for <image> today.
  GifSpec spec;
  spec.width = 6;
  spec.height = 9;
  spec.backgroundIndex = 2;
  FrameSpec first = Rect(1, 0, 4, 9, 1);
  first.interlaced = true;
  first.transparentIndex = 0;
  for (std::size_t i = 0; i < first.indices.size(); i += 3) {
    first.indices[i] = 0;
  }
  first.localTable = std::vector<Rgb>{kRed, kWhite, kGreen, kBlue};
  spec.frames = {first, Solid(0)};
  const std::vector<std::uint8_t> bytes = BuildGif(spec);

  int width = 0;
  int height = 0;
  int channels = 0;
  stbi_uc* reference = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width,
                                             &height, &channels, 4);
  ASSERT_THAT(reference, NotNull());
  svg::RendererBitmap expected = Canvas({width, height});
  expected.pixels.assign(reference, reference + std::size_t(width) * height * 4);
  stbi_image_free(reference);

  std::unique_ptr<GifFrameDecoder> decoder = Decoder(bytes);
  ASSERT_THAT(decoder->advance(), IsTrue());
  CompareBitmapToBitmap(Snapshot(*decoder, {6, 9}), expected, "gif_first_frame_matches_stb",
                        PixelmatchIdentityParams());
}

TEST(GifAnimationTest, RoundTripsDonnerEncodedFrames) {
  constexpr int kWidth = 8;
  constexpr int kHeight = 6;
  std::vector<std::vector<std::uint8_t>> frames;
  for (int i = 0; i < 3; ++i) {
    std::vector<std::uint8_t> frame;
    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        const bool lit = (x + i * 2) % kWidth < 3;
        frame.insert(frame.end(), {static_cast<std::uint8_t>(lit ? 250 : 20),
                                   static_cast<std::uint8_t>(40 * i), 90, 255});
      }
    }
    frames.push_back(std::move(frame));
  }
  svg::GifEncoder encoder({.width = kWidth, .height = kHeight, .loopCount = 0});
  for (const std::vector<std::uint8_t>& frame : frames) {
    ASSERT_THAT(encoder.addFrame(frame, 0, 4), IsTrue());
  }
  const std::vector<std::uint8_t> bytes = encoder.finish();
  std::shared_ptr<const GifAnimation> animation = Animation(bytes);
  ASSERT_THAT(animation, NotNull());
  EXPECT_THAT(animation->loopCount(), Optional(Eq(0)));
  std::unique_ptr<GifFrameDecoder> decoder = GifFrameDecoder::Create(animation, {});
  for (std::size_t i = 0; i < frames.size(); ++i) {
    SCOPED_TRACE(i);
    ASSERT_THAT(decoder->advance(), IsTrue());
    svg::RendererBitmap expected = Canvas({kWidth, kHeight});
    expected.pixels = frames[i];
    CompareBitmapToBitmap(Snapshot(*decoder, {kWidth, kHeight}), expected, "gif_round_trip",
                          PixelmatchIdentityParams());
  }
  EXPECT_THAT(decoder->advance(), IsFalse());
}

TEST(GifAnimationTest, RetainedBytesAreChargedBeforeAllocation) {
  GifSpec spec;
  spec.frames = {Solid(0), Rect(0, 0, 2, 3, 1, /*disposal=*/3)};
  std::shared_ptr<const GifAnimation> animation = Animation(BuildGif(spec));
  ASSERT_THAT(animation, NotNull());
  // Two 4x4 canvases for restore-to-previous, and the 16 indices of the largest frame.
  EXPECT_THAT(animation->retainedBytes(), Optional(Eq(2u * 64u + 16u)));
  std::size_t charged = 0;
  EXPECT_THAT(GifFrameDecoder::Create(animation,
                                      [&](std::size_t bytes) {
                                        charged = bytes;
                                        return false;
                                      }),
              testing::IsNull());
  EXPECT_THAT(charged, Eq(2u * 64u + 16u));
}

TEST(GifAnimationTest, ParseSharesTheEncodedBytes) {
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1)};
  const auto bytes = std::make_shared<const std::vector<std::uint8_t>>(BuildGif(spec));
  std::optional<GifAnimation> animation = GifAnimation::Parse(bytes);
  ASSERT_THAT(animation.has_value(), IsTrue());
  EXPECT_THAT(animation->bytes().data(), Eq(bytes->data())) << "no copy of the encoded file";
  EXPECT_THAT(animation->heldBytes(), Eq(bytes->size() + 2u * sizeof(GifFrame)));
}

TEST(GifAnimationLimitsTest, EachLimitEndsAdmission) {
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1), Solid(2), Solid(3)};
  const std::vector<std::uint8_t> bytes = BuildGif(spec);

  GifAnimationLimits frames;
  frames.maxFrames = 2;
  EXPECT_THAT(Animation(bytes, frames)->frames(), SizeIs(2));

  GifAnimationLimits duration;
  duration.maxTotalDurationMs = 250;  // Each frame lasts 100 ms.
  EXPECT_THAT(Animation(bytes, duration)->frames(), SizeIs(2));

  // Amplification against the whole input, on a 16x16 screen whose one-pixel frames each cost a
  // full 1024-byte canvas: 20 decoded bytes per input byte pays for two of them.
  GifSpec tiny;
  tiny.width = 16;
  tiny.height = 16;
  tiny.frames = {Rect(0, 0, 1, 1, 0), Rect(0, 0, 1, 1, 1), Rect(0, 0, 1, 1, 2),
                 Rect(0, 0, 1, 1, 3)};
  const std::vector<std::uint8_t> tinyBytes = BuildGif(tiny);
  GifAnimationLimits amplification;
  amplification.minimumDecodedBytes = 0;
  amplification.maxDecodedBytesPerInputByte = 20;
  ASSERT_THAT(tinyBytes.size() * 20 / 1024, Eq(2u)) << "the fixture pays for exactly two frames";
  EXPECT_THAT(Animation(tinyBytes, amplification)->frames(), SizeIs(2));
  EXPECT_THAT(Animation(tinyBytes, amplification)->decodedBytesPerPass(), Eq(2u * 1024u));

  // The absolute cap per pass, with the default amplification allowance.
  GifAnimationLimits absolute;
  absolute.maxDecodedBytesPerPass = 3 * 1024;
  EXPECT_THAT(Animation(tinyBytes, absolute)->frames(), SizeIs(3));

  GifAnimationLimits dimension;
  dimension.maxDimension = 3;
  EXPECT_THAT(Animation(bytes, dimension), testing::IsNull()) << "the screen is too large";

  GifAnimationLimits firstFrame;
  firstFrame.maxDecodedBytesPerPass = 1023;
  EXPECT_THAT(Animation(tinyBytes, firstFrame), testing::IsNull())
      << "an animation whose first frame is not admitted is not an animation";
}

TEST(GifAnimationMalformedTest, TruncatedBlocksEndAdmission) {
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1), Solid(2)};
  const std::vector<std::uint8_t> bytes = BuildGif(spec);
  // Cut inside the last frame's data: the first two frames remain.
  const std::vector<std::uint8_t> truncated(bytes.begin(), bytes.end() - 20);
  EXPECT_THAT(Animation(truncated)->frames(), SizeIs(2));
  // Cut inside the header: not a GIF at all.
  EXPECT_THAT(Animation(std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + 10)),
              testing::IsNull());
}

TEST(GifAnimationMalformedTest, ZeroSizeFramesAndMissingColorTablesEndAdmission) {
  GifSpec spec;
  spec.frames = {Solid(0), Rect(0, 0, 0, 2, 1), Solid(2)};
  EXPECT_THAT(Animation(BuildGif(spec))->frames(), SizeIs(1));
  spec.globalTable.reset();
  spec.frames = {Solid(0)};
  spec.frames[0].localTable = std::vector<Rgb>{kRed, kGreen};
  spec.frames.push_back(Solid(1));  // No local table, and no global one.
  EXPECT_THAT(Animation(BuildGif(spec))->frames(), SizeIs(1));
}

/// A two-frame 2x2 GIF whose second frame carries \p data.
std::vector<std::uint8_t> SecondFrameData(std::vector<std::uint8_t> data) {
  GifSpec spec;
  spec.width = 2;
  spec.height = 2;
  FrameSpec second = Rect(0, 0, 2, 2, 1);
  second.rawImageData = std::move(data);
  spec.frames = {Rect(0, 0, 2, 2, 0), second};
  return BuildGif(spec);
}

/// Decodes both frames of \p bytes; returns whether the second decoded.
bool SecondFrameDecodes(const std::vector<std::uint8_t>& bytes) {
  std::unique_ptr<GifFrameDecoder> decoder = Decoder(bytes);
  EXPECT_THAT(decoder->advance(), IsTrue());
  const bool decoded = decoder->advance();
  EXPECT_THAT(decoder->playableFrameCount(), Eq(decoded ? 2u : 1u));
  return decoded;
}

/// A valid second frame: clear, then four literal 1s. Code width grows from 3 to 4 bits once the
/// table reaches entry 8, after the third literal.
std::vector<std::pair<int, int>> ValidCodes() {
  return {{4, 3}, {1, 3}, {1, 3}, {1, 3}, {1, 4}, {5, 4}};
}

TEST(GifAnimationMalformedTest, LzwStreamsFollowTheStatedRules) {
  // Minimum code size 2: clear is 4, end of information is 5, codes start 3 bits wide.
  EXPECT_THAT(SecondFrameDecodes(SecondFrameData(PackCodes(2, ValidCodes()))), IsTrue());
  // No leading clear code: accepted, as browsers do.
  EXPECT_THAT(
      SecondFrameDecodes(SecondFrameData(PackCodes(2, {{1, 3}, {1, 3}, {1, 3}, {1, 4}, {5, 4}}))),
      IsTrue());
  // Code 6 is the entry being defined (the "KwKwK" case): 1, then 6 = "1 1", then 1.
  EXPECT_THAT(
      SecondFrameDecodes(SecondFrameData(PackCodes(2, {{4, 3}, {1, 3}, {6, 3}, {1, 3}, {5, 4}}))),
      IsTrue());
  // Code 7 refers to an entry not yet defined: rejected, even though the codes after it would
  // supply every pixel.
  EXPECT_THAT(SecondFrameDecodes(SecondFrameData(
                  PackCodes(2, {{4, 3}, {1, 3}, {7, 3}, {1, 3}, {1, 4}, {1, 4}, {5, 4}}))),
              IsFalse());
  // A first code that is not a literal: rejected.
  EXPECT_THAT(SecondFrameDecodes(SecondFrameData(PackCodes(2, {{4, 3}, {6, 3}, {5, 3}}))),
              IsFalse());
  // End of information before every pixel: rejected.
  EXPECT_THAT(SecondFrameDecodes(SecondFrameData(PackCodes(2, {{4, 3}, {1, 3}, {5, 3}}))),
              IsFalse());
  // Data that ends before the end-of-information code, with pixels missing (minimum code size 3,
  // so two 4-bit codes fill exactly one byte): rejected.
  EXPECT_THAT(SecondFrameDecodes(SecondFrameData(PackCodes(3, {{8, 4}, {1, 4}}))), IsFalse());
  // Every pixel present but no end-of-information code: accepted.
  EXPECT_THAT(
      SecondFrameDecodes(SecondFrameData(PackCodes(2, {{4, 3}, {1, 3}, {1, 3}, {1, 3}, {1, 4}}))),
      IsTrue());
}

TEST(GifAnimationMalformedTest, BadMinimumCodeSizesAreRejected) {
  for (const int size : {0, 1, 9, 12}) {
    SCOPED_TRACE(size);
    std::vector<std::uint8_t> data = PackCodes(2, ValidCodes());
    data[0] = static_cast<std::uint8_t>(size);
    EXPECT_THAT(SecondFrameDecodes(SecondFrameData(data)), IsFalse());
  }
}

TEST(GifAnimationMalformedTest, AFailedFrameEndsTheAnimationBeforeIt) {
  std::unique_ptr<GifFrameDecoder> decoder =
      Decoder(SecondFrameData(PackCodes(2, {{4, 3}, {7, 3}, {5, 3}})));
  ASSERT_THAT(decoder->advance(), IsTrue());
  const svg::RendererBitmap first = Snapshot(*decoder, {2, 2});
  EXPECT_THAT(decoder->advance(), IsFalse());
  CompareBitmapToBitmap(Snapshot(*decoder, {2, 2}), first, "gif_failed_frame_keeps_canvas",
                        PixelmatchIdentityParams());
  decoder->restart();
  ASSERT_THAT(decoder->advance(), IsTrue());
  EXPECT_THAT(decoder->advance(), IsFalse()) << "the failure is remembered across a restart";
}

TEST(GifAnimationMalformedTest, AbsurdDeclaredCountsAreBounded) {
  // A 16384x16384 screen with many one-pixel frames: within the dimension cap, but every frame is
  // charged a full canvas, so the work budget admits none past what the input pays for.
  GifSpec spec;
  spec.width = 16384;
  spec.height = 16384;
  for (int i = 0; i < 8; ++i) {
    spec.frames.push_back(Rect(0, 0, 1, 1, 0));
  }
  EXPECT_THAT(Animation(BuildGif(spec)), testing::IsNull())
      << "even the first 1 GiB canvas exceeds what a tiny input pays for";
}

/// Returns the same bytes for every URL.
class BytesResourceLoader : public ResourceLoaderInterface {
public:
  explicit BytesResourceLoader(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}

  std::variant<std::vector<std::uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view /*url*/) override {
    return bytes_;
  }

private:
  std::vector<std::uint8_t> bytes_;
};

TEST(GifAnimationLoaderTest, AnimatedGifKeepsItsFirstFrameAndIndexesTheRest) {
  GifSpec spec;
  spec.loopCount = 0;
  spec.frames = {Rect(1, 1, 2, 2, 1), Solid(2), Solid(3)};
  const std::vector<std::uint8_t> bytes = BuildGif(spec);
  BytesResourceLoader resources(bytes);
  ImageLoader loader(resources);
  ImageLoader::Result result = loader.fromUri("animated.gif");
  ASSERT_THAT(std::holds_alternative<ImageResource>(result), IsTrue());
  const ImageResource& image = std::get<ImageResource>(result);
  ASSERT_THAT(image.animation, NotNull());
  EXPECT_THAT(image.animation->frames(), SizeIs(3));
  EXPECT_THAT(image.animation->loopCount(), Optional(Eq(0)));

  // The image's pixels are still exactly the single-image decode of the first frame.
  int width = 0;
  int height = 0;
  int channels = 0;
  stbi_uc* reference = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width,
                                             &height, &channels, 4);
  ASSERT_THAT(reference, NotNull());
  svg::RendererBitmap expected = Canvas({width, height});
  expected.pixels.assign(reference, reference + std::size_t(width) * height * 4);
  stbi_image_free(reference);
  svg::RendererBitmap actual = Canvas({image.width, image.height});
  actual.pixels = image.data;
  CompareBitmapToBitmap(actual, expected, "gif_loader_first_frame", PixelmatchIdentityParams());
}

TEST(GifAnimationLoaderTest, SingleFrameGifHasNoAnimation) {
  GifSpec spec;
  spec.frames = {Solid(1)};
  BytesResourceLoader resources(BuildGif(spec));
  std::vector<std::size_t> charges;
  ImageLoader loader(resources, UrlLoader::kDefaultMaximumResourceSize, nullptr,
                     ImageLoader::kDefaultMaximumDecodedImageSize, [&](std::size_t bytes) {
                       charges.push_back(bytes);
                       return true;
                     });
  ImageLoader::Result result = loader.fromUri("still.gif");
  ASSERT_THAT(std::holds_alternative<ImageResource>(result), IsTrue());
  EXPECT_THAT(std::get<ImageResource>(result).animation, testing::IsNull());
  EXPECT_THAT(std::get<ImageResource>(result).retainedAnimationBytes, Eq(0u));
  EXPECT_THAT(charges, ElementsAre(64u)) << "the pixels alone";
}

TEST(GifAnimationLoaderTest, AnimationKeepsTheLoadedBytesWithoutACopyAndChargesThem) {
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1), Solid(2)};
  const std::vector<std::uint8_t> bytes = BuildGif(spec);
  BytesResourceLoader resources(bytes);
  std::vector<std::size_t> charges;
  ImageLoader loader(resources, UrlLoader::kDefaultMaximumResourceSize, nullptr,
                     ImageLoader::kDefaultMaximumDecodedImageSize, [&](std::size_t bytes) {
                       charges.push_back(bytes);
                       return true;
                     });
  ImageLoader::Result result = loader.fromUri("animated.gif");
  ASSERT_THAT(std::holds_alternative<ImageResource>(result), IsTrue());
  const ImageResource& image = std::get<ImageResource>(result);
  ASSERT_THAT(image.animation, NotNull());
  const std::size_t held = bytes.size() + 3u * sizeof(GifFrame);
  EXPECT_THAT(image.animation->heldBytes(), Eq(held));
  EXPECT_THAT(image.retainedAnimationBytes, Eq(held));
  EXPECT_THAT(charges, ElementsAre(64u + held)) << "pixels and the animation, charged once";
  EXPECT_THAT(image.animation->bytes().size(), Eq(bytes.size()));
}

TEST(GifAnimationLoaderTest, RefusedAnimationChargeKeepsTheStaticImage) {
  GifSpec spec;
  spec.frames = {Solid(0), Solid(1)};
  BytesResourceLoader resources(BuildGif(spec));
  std::vector<std::size_t> charges;
  ImageLoader loader(resources, UrlLoader::kDefaultMaximumResourceSize, nullptr,
                     ImageLoader::kDefaultMaximumDecodedImageSize, [&](std::size_t bytes) {
                       charges.push_back(bytes);
                       return bytes <= 64u;
                     });
  ImageLoader::Result result = loader.fromUri("animated.gif");
  ASSERT_THAT(std::holds_alternative<ImageResource>(result), IsTrue());
  const ImageResource& image = std::get<ImageResource>(result);
  EXPECT_THAT(image.animation, testing::IsNull());
  EXPECT_THAT(image.retainedAnimationBytes, Eq(0u));
  EXPECT_THAT(image.data, SizeIs(64u));
  ASSERT_THAT(charges, SizeIs(2));
  EXPECT_THAT(charges[1], Eq(64u)) << "asked again for the pixels alone";
  EXPECT_THAT(loader.decodedImageAdmissionRefused(), IsFalse());
}

}  // namespace
}  // namespace donner::svg
