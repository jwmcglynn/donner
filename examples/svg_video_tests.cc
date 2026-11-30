/// @file
/// Tests for the `svg_video` example: the committed clip decodes to the frames it was encoded
/// from, a bound frame renders into the player exactly where the expected bitmap puts it, and
/// malformed IVF input is rejected.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/FileUtils.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/editor/tests/ExpectedBitmap.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGForeignObjectElement.h"
#include "donner/svg/renderer/Renderer.h"
#include "examples/svg_video_media.h"

namespace donner::example {
namespace {

using editor::tests::CompareBitmapToBitmap;
using editor::tests::ComposeExpectedFrame;
using editor::tests::PixelmatchIdentityParams;
using svg::RendererBitmap;
using testing::Eq;
using testing::HasSubstr;
using testing::IsFalse;
using testing::IsTrue;
using testing::SizeIs;

constexpr int kClipFrames = 48;
const Vector2i kClipSize(320, 180);
/// Where player.svg places `#video`, in device pixels at its natural 400x240 size.
const Vector2i kVideoOrigin(40, 30);

std::string ReadRunfile(const std::string& path) {
  FileReadResult file = ReadFileBounded(Runfiles::instance().Rlocation(path), 64u * 1024u * 1024u);
  const auto* contents = std::get_if<std::string>(&file);
  EXPECT_THAT(contents, testing::NotNull()) << path;
  return contents != nullptr ? *contents : std::string();
}

std::span<const std::uint8_t> Bytes(const std::string& data) {
  return {reinterpret_cast<const std::uint8_t*>(data.data()), data.size()};
}

/// The committed clip, decoded one frame at a time and converted to RGBA.
std::vector<RendererBitmap> DecodeCommittedClip() {
  static const std::string data = ReadRunfile("examples/video/clip.ivf");
  IvfParseResult parsed = ParseIvf(Bytes(data));
  if (const auto* error = std::get_if<std::string>(&parsed)) {
    ADD_FAILURE() << *error;
    return {};
  }
  const IvfFile& ivf = std::get<IvfFile>(parsed);
  FrameStream stream(ivf, CreateAv1Decoder(ivf.dimensions));
  std::vector<RendererBitmap> frames;
  while (std::optional<RendererBitmap> frame = stream.next()) {
    EXPECT_THAT(stream.retainedPictureBytes(), Eq(0u))
        << "one picture per compressed frame, handed out at once";
    frames.push_back(std::move(*frame));
  }
  EXPECT_THAT(stream.error(), Eq(""));
  return frames;
}

std::optional<svg::SVGDocument> LoadPlayer() {
  const std::string source = ReadRunfile("examples/video/player.svg");
  ParseWarningSink warnings;
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

TEST(SvgVideoTest, CommittedClipDecodesToItsFrames) {
  const std::string data = ReadRunfile("examples/video/clip.ivf");
  IvfParseResult parsed = ParseIvf(Bytes(data));
  ASSERT_THAT(std::holds_alternative<IvfFile>(parsed), IsTrue());
  const IvfFile& ivf = std::get<IvfFile>(parsed);
  EXPECT_THAT(ivf.fourcc, Eq("AV01"));
  EXPECT_THAT(ivf.dimensions, Eq(kClipSize));
  EXPECT_THAT(ivf.rateNumerator, Eq(24u));
  EXPECT_THAT(ivf.rateDenominator, Eq(1u));
  EXPECT_THAT(ivf.frames, SizeIs(kClipFrames));

  const std::vector<RendererBitmap> frames = DecodeCommittedClip();
  ASSERT_THAT(frames, SizeIs(kClipFrames));
  for (const RendererBitmap& frame : frames) {
    EXPECT_THAT(frame.dimensions, Eq(kClipSize));
    EXPECT_THAT(frame.pixels, SizeIs(320u * 180u * 4u));
  }
}

TEST(SvgVideoTest, BoundFramesRenderInsideThePlayer) {
  const std::vector<RendererBitmap> frames = DecodeCommittedClip();
  ASSERT_THAT(frames, SizeIs(kClipFrames));
  std::optional<svg::SVGDocument> document = LoadPlayer();
  ASSERT_THAT(document.has_value(), IsTrue());
  document->setSupportedExtensions({RcString(svg::kRenderTargetExtension)});
  svg::SVGForeignObjectElement video =
      document->querySelector("#video")->cast<svg::SVGForeignObjectElement>();

  // With nothing bound the element draws nothing, leaving the player's frame and screen.
  svg::Renderer renderer;
  renderer.draw(*document);
  const RendererBitmap backdrop = renderer.takeSnapshot();
  ASSERT_THAT(backdrop.dimensions, Eq(Vector2i(400, 240)));

  for (const int index : {0, 24, kClipFrames - 1}) {
    SCOPED_TRACE(index);
    ASSERT_THAT(video.setRenderTarget(svg::RendererImage(frames[index])), IsTrue());
    renderer.draw(*document);
    CompareBitmapToBitmap(renderer.takeSnapshot(),
                          ComposeExpectedFrame(backdrop, frames[index], kVideoOrigin),
                          "svg_video_frame_" + std::to_string(index), PixelmatchIdentityParams());
  }
}

TEST(SvgVideoTest, FallbackDrawsWithoutTheDeclaredExtension) {
  // The player's fallback, as the switch draws it once #video is gone.
  std::optional<svg::SVGDocument> fallbackOnly = LoadPlayer();
  ASSERT_THAT(fallbackOnly.has_value(), IsTrue());
  fallbackOnly->querySelector("#video")->remove();
  svg::Renderer renderer;
  renderer.draw(*fallbackOnly);
  const RendererBitmap fallback = renderer.takeSnapshot();

  // A viewer that does not declare the extension draws the fallback even with a frame bound.
  const std::vector<RendererBitmap> frames = DecodeCommittedClip();
  ASSERT_THAT(frames, SizeIs(kClipFrames));
  std::optional<svg::SVGDocument> undeclared = LoadPlayer();
  ASSERT_THAT(undeclared.has_value(), IsTrue());
  ASSERT_THAT(undeclared->querySelector("#video")
                  ->cast<svg::SVGForeignObjectElement>()
                  .setRenderTarget(svg::RendererImage(frames[0])),
              IsTrue());
  renderer.draw(*undeclared);
  CompareBitmapToBitmap(renderer.takeSnapshot(), fallback, "svg_video_fallback",
                        PixelmatchIdentityParams());

  // Declaring it selects the element instead, which draws the bound frame.
  undeclared->setSupportedExtensions({RcString(svg::kRenderTargetExtension)});
  renderer.draw(*undeclared);
  std::optional<svg::SVGDocument> empty = LoadPlayer();
  ASSERT_THAT(empty.has_value(), IsTrue());
  empty->setSupportedExtensions({RcString(svg::kRenderTargetExtension)});
  svg::Renderer emptyRenderer;
  emptyRenderer.draw(*empty);
  CompareBitmapToBitmap(renderer.takeSnapshot(),
                        ComposeExpectedFrame(emptyRenderer.takeSnapshot(), frames[0], kVideoOrigin),
                        "svg_video_declared", PixelmatchIdentityParams());
}

TEST(SvgVideoTest, YuvConversionUsesTheStatedMatrix) {
  DecodedPicture picture;
  picture.dimensions = Vector2i(2, 2);
  picture.u = {128};
  picture.v = {128};
  picture.y = {16, 16, 235, 235};
  RendererBitmap rgba = ConvertToRgba(picture);
  EXPECT_THAT(std::vector<std::uint8_t>(rgba.pixels.begin(), rgba.pixels.begin() + 4),
              testing::ElementsAre(0, 0, 0, 255));
  EXPECT_THAT(std::vector<std::uint8_t>(rgba.pixels.begin() + 8, rgba.pixels.begin() + 12),
              testing::ElementsAre(255, 255, 255, 255));

  // BT.709 limited range red: Y 63, Cb 102, Cr 240.
  picture.y = {63, 63, 63, 63};
  picture.u = {102};
  picture.v = {240};
  rgba = ConvertToRgba(picture);
  EXPECT_THAT(static_cast<int>(rgba.pixels[0]), testing::Ge(253));
  EXPECT_THAT(static_cast<int>(rgba.pixels[1]), testing::Le(2));
  EXPECT_THAT(static_cast<int>(rgba.pixels[2]), testing::Le(2));

  // The encoder-side conversion is its inverse to within rounding.
  RendererBitmap red;
  red.dimensions = Vector2i(2, 2);
  red.rowBytes = 8;
  red.pixels = {255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255};
  const DecodedPicture encoded = ConvertToBt709Yuv420(red);
  EXPECT_THAT(encoded.y[0], Eq(63));
  EXPECT_THAT(encoded.u[0], Eq(102));
  EXPECT_THAT(encoded.v[0], Eq(240));
}

TEST(SvgVideoTest, UnsaturatedColorsRoundTrip) {
  // Colors away from the gamut edges, where every coefficient changes the result.
  for (const std::array<std::uint8_t, 3> color : {std::array<std::uint8_t, 3>{180, 90, 40},
                                                  {40, 160, 200},
                                                  {128, 128, 128},
                                                  {90, 200, 120}}) {
    SCOPED_TRACE(testing::PrintToString(color));
    RendererBitmap bitmap;
    bitmap.dimensions = Vector2i(2, 2);
    bitmap.rowBytes = 8;
    for (int i = 0; i < 4; ++i) {
      bitmap.pixels.insert(bitmap.pixels.end(), {color[0], color[1], color[2], 255});
    }
    const RendererBitmap decoded = ConvertToRgba(ConvertToBt709Yuv420(bitmap));
    for (int channel = 0; channel < 3; ++channel) {
      EXPECT_THAT(std::abs(decoded.pixels[channel] - color[channel]), testing::Le(2))
          << "channel " << channel;
    }
  }
}

/// A well-formed IVF file of \p frames, each \p frameBytes long, with the given header fields.
std::string IvfBytes(int frames, std::uint32_t frameBytes, std::uint16_t width = 320,
                     std::uint16_t height = 180) {
  std::string data = "DKIF";
  const auto le16 = [&](std::uint16_t value) {
    data.push_back(static_cast<char>(value & 0xff));
    data.push_back(static_cast<char>(value >> 8));
  };
  const auto le32 = [&](std::uint32_t value) {
    le16(static_cast<std::uint16_t>(value & 0xffff));
    le16(static_cast<std::uint16_t>(value >> 16));
  };
  le16(0);   // Version.
  le16(32);  // Header length.
  data += "AV01";
  le16(width);
  le16(height);
  le32(24);  // Rate.
  le32(1);   // Scale.
  le32(static_cast<std::uint32_t>(frames));
  le32(0);
  for (int i = 0; i < frames; ++i) {
    le32(frameBytes);
    le32(static_cast<std::uint32_t>(i));  // Timestamp, low half.
    le32(0);
    data.append(frameBytes, static_cast<char>(i));
  }
  return data;
}

TEST(SvgVideoIvfTest, ParsesWellFormedFile) {
  const std::string data = IvfBytes(2, 5);
  IvfParseResult parsed = ParseIvf(Bytes(data));
  ASSERT_THAT(std::holds_alternative<IvfFile>(parsed), IsTrue());
  const IvfFile& ivf = std::get<IvfFile>(parsed);
  ASSERT_THAT(ivf.frames, SizeIs(2));
  EXPECT_THAT(ivf.frames[1].size(), Eq(5u));
  EXPECT_THAT(ivf.frames[1][0], Eq(1));
  EXPECT_THAT(ivf.frames[1].data(), Eq(Bytes(data).data() + 32 + 12 + 5 + 12));
}

TEST(SvgVideoIvfTest, RejectsMalformedFiles) {
  const auto patched = [](std::string data, std::size_t offset, std::string_view bytes) {
    data.replace(offset, bytes.size(), bytes);
    return data;
  };
  const std::string valid = IvfBytes(2, 5);
  struct Case {
    std::string_view name;
    std::string data;
    std::string_view error;
    VideoLimits limits = {};
  };
  const Case cases[] = {
      {"empty", "", "shorter than"},
      {"short header", valid.substr(0, 31), "shorter than"},
      {"signature", patched(valid, 0, "RIFF"), "signature"},
      {"version", patched(valid, 4, std::string("\x01\x00", 2)), "version"},
      {"header length below 32", patched(valid, 6, std::string("\x10\x00", 2)), "header length"},
      {"header length past the file", patched(valid, 6, std::string("\xff\xff", 2)),
       "header length"},
      {"zero width", IvfBytes(1, 5, 0, 180), "dimensions"},
      {"zero height", IvfBytes(1, 5, 320, 0), "dimensions"},
      {"width over the limit", IvfBytes(1, 5, 5000, 180), "dimensions"},
      {"zero rate", patched(valid, 16, std::string(4, '\0')), "frame rate"},
      {"truncated frame header", valid.substr(0, 32 + 6), "truncated frame header"},
      {"truncated frame data", valid.substr(0, valid.size() - 1), "truncated frame data"},
      {"empty frame", IvfBytes(1, 0), "empty or larger"},
      {"frame over the limit", IvfBytes(1, 64), "empty or larger",
       VideoLimits{.maxFrameBytes = 63}},
      {"frame size past the file", patched(valid, 32, std::string("\xe8\x03\x00\x00", 4)),
       "truncated frame data"},
      {"too many frames", IvfBytes(3, 1), "more frames", VideoLimits{.maxFrames = 2}},
      {"no frames", IvfBytes(0, 0), "no frames"},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    IvfParseResult parsed = ParseIvf(Bytes(c.data), c.limits);
    ASSERT_THAT(std::holds_alternative<std::string>(parsed), IsTrue());
    EXPECT_THAT(std::get<std::string>(parsed), HasSubstr(c.error));
  }
}

TEST(SvgVideoIvfTest, DecoderRejectsCorruptAndOversizedFrames) {
  // Bytes that are not an AV1 temporal unit.
  std::unique_ptr<VideoDecoder> decoder = CreateAv1Decoder(kClipSize);
  ASSERT_THAT(decoder, testing::NotNull());
  std::vector<DecodedPicture> pictures;
  const std::vector<std::uint8_t> garbage(4096, 0xa5);
  EXPECT_THAT(decoder->decode(garbage, pictures) && decoder->flush(pictures) && !pictures.empty(),
              IsFalse());

  // A real frame larger than the size the container declared.
  const std::string data = ReadRunfile("examples/video/clip.ivf");
  IvfParseResult parsed = ParseIvf(Bytes(data));
  ASSERT_THAT(std::holds_alternative<IvfFile>(parsed), IsTrue());
  std::unique_ptr<VideoDecoder> small = CreateAv1Decoder(Vector2i(64, 36));
  ASSERT_THAT(small, testing::NotNull());
  pictures.clear();
  const bool decoded =
      small->decode(std::get<IvfFile>(parsed).frames[0], pictures) && small->flush(pictures);
  EXPECT_THAT(decoded, IsFalse());
  EXPECT_THAT(pictures, SizeIs(0));
}

/// A decoder that outputs \p picturesPerFrame blank pictures of \p size for every compressed
/// frame, standing in for any decoder behind the seam.
class FakeDecoder final : public VideoDecoder {
public:
  FakeDecoder(Vector2i size, int picturesPerFrame)
      : size_(size), picturesPerFrame_(picturesPerFrame) {}

  bool decode(std::span<const std::uint8_t>, std::vector<DecodedPicture>& pictures) override {
    for (int i = 0; i < picturesPerFrame_; ++i) {
      DecodedPicture picture;
      picture.dimensions = size_;
      picture.y.assign(static_cast<std::size_t>(size_.x) * size_.y, 16);
      const std::size_t chroma =
          static_cast<std::size_t>((size_.x + 1) / 2) * static_cast<std::size_t>((size_.y + 1) / 2);
      picture.u.assign(chroma, 128);
      picture.v.assign(chroma, 128);
      pictures.push_back(std::move(picture));
    }
    return true;
  }

  bool flush(std::vector<DecodedPicture>&) override { return true; }

private:
  Vector2i size_;
  int picturesPerFrame_;
};

constexpr std::uint16_t kMaxDimension = 4096;

TEST(SvgVideoMemoryTest, LargestClipThatFitsTheWorkLimitHoldsOneFrame) {
  // 4096x4096 frames: the 2^30 pixel limit allows 64 of them.
  const VideoLimits limits;
  const std::string data = IvfBytes(64, 1, kMaxDimension, kMaxDimension);
  IvfParseResult parsed = ParseIvf(Bytes(data), limits);
  ASSERT_THAT(std::holds_alternative<IvfFile>(parsed), IsTrue());
  const IvfFile& ivf = std::get<IvfFile>(parsed);
  FrameStream stream(ivf, std::make_unique<FakeDecoder>(ivf.dimensions, 1), limits);
  // Stated bound between calls: no retained picture beyond what one compressed frame yields, at
  // most maxPendingPictures of 1.5 bytes per pixel.
  const std::size_t pictureBytes = std::size_t{kMaxDimension} * kMaxDimension * 3 / 2;
  std::size_t frames = 0;
  while (std::optional<RendererBitmap> frame = stream.next()) {
    ++frames;
    EXPECT_THAT(frame->pixels.size(), Eq(std::size_t{kMaxDimension} * kMaxDimension * 4));
    EXPECT_THAT(stream.retainedPictureBytes(),
                testing::Le(limits.maxPendingPictures * pictureBytes));
    if (frames == 2) {
      break;  // Each frame is the same work; two show the bound holds from frame to frame.
    }
  }
  EXPECT_THAT(stream.error(), Eq(""));
  EXPECT_THAT(frames, Eq(2u));
}

TEST(SvgVideoMemoryTest, ClipBeyondTheWorkLimitIsRefused) {
  // Thousands of one-byte frames declaring 4096x4096 fit the file and frame limits, but would
  // decode to far more than 2^30 pixels.
  const std::string data = IvfBytes(5000, 1, kMaxDimension, kMaxDimension);
  IvfParseResult parsed = ParseIvf(Bytes(data));
  ASSERT_THAT(std::holds_alternative<std::string>(parsed), IsTrue());
  EXPECT_THAT(std::get<std::string>(parsed), HasSubstr("more pixels than the limit"));
}

TEST(SvgVideoMemoryTest, DecoderOutputIsBoundedWhateverItClaims) {
  // A decoder that emits more pictures per frame than allowed, and one whose total output would
  // pass the work limit, are both stopped.
  const std::string data = IvfBytes(4, 1, 64, 64);
  IvfParseResult parsed = ParseIvf(Bytes(data));
  ASSERT_THAT(std::holds_alternative<IvfFile>(parsed), IsTrue());
  const IvfFile& ivf = std::get<IvfFile>(parsed);

  FrameStream flood(ivf, std::make_unique<FakeDecoder>(ivf.dimensions, 3));
  EXPECT_THAT(flood.next().has_value(), IsFalse());
  EXPECT_THAT(flood.error(), HasSubstr("more pictures"));
  EXPECT_THAT(flood.retainedPictureBytes(), Eq(0u));

  VideoLimits limits;
  limits.maxDecodedPixels = 64 * 64 * 2;
  FrameStream capped(ivf, std::make_unique<FakeDecoder>(ivf.dimensions, 1), limits);
  EXPECT_THAT(capped.next().has_value(), IsTrue());
  EXPECT_THAT(capped.next().has_value(), IsTrue());
  EXPECT_THAT(capped.next().has_value(), IsFalse());
  EXPECT_THAT(capped.error(), HasSubstr("more pixels than the limit"));

  FrameStream wrongSize(ivf, std::make_unique<FakeDecoder>(Vector2i(128, 64), 1));
  EXPECT_THAT(wrongSize.next().has_value(), IsFalse());
  EXPECT_THAT(wrongSize.error(), HasSubstr("another size"));
}

}  // namespace
}  // namespace donner::example
