#include "examples/svg_video_media.h"

#include <algorithm>
#include <cstring>

namespace donner::example {
namespace {

constexpr std::size_t kIvfFileHeaderBytes = 32;
constexpr std::size_t kIvfFrameHeaderBytes = 12;

std::uint16_t ReadLe16(std::span<const std::uint8_t> bytes, std::size_t offset) {
  return static_cast<std::uint16_t>(bytes[offset] | (bytes[offset + 1] << 8));
}

std::uint32_t ReadLe32(std::span<const std::uint8_t> bytes, std::size_t offset) {
  return static_cast<std::uint32_t>(bytes[offset]) |
         (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
         (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
         (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

std::uint8_t Clamp8(int value) {
  return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

/// Integer coefficients, scaled by 2^16, of one YUV to RGB conversion.
struct YuvToRgb {
  int lumaOffset;  // Subtracted from Y before scaling.
  int lumaScale;
  int crToR;
  int cbToG;
  int crToG;
  int cbToB;
};

/// Kr and Kb of each matrix give R = Y + 2(1 - Kr) Cr, B = Y + 2(1 - Kb) Cb and
/// G = Y - (2 Kb (1 - Kb) Cb + 2 Kr (1 - Kr) Cr) / Kg. Limited range scales luma by 255 / 219 and
/// chroma by 255 / 224.
YuvToRgb CoefficientsFor(YuvMatrix matrix, bool fullRange) {
  const double kr = matrix == YuvMatrix::Bt709 ? 0.2126 : 0.299;
  const double kb = matrix == YuvMatrix::Bt709 ? 0.0722 : 0.114;
  const double kg = 1.0 - kr - kb;
  const double luma = fullRange ? 1.0 : 255.0 / 219.0;
  const double chroma = fullRange ? 1.0 : 255.0 / 224.0;
  const auto fixed = [](double value) { return static_cast<int>(value * 65536.0 + 0.5); };
  return YuvToRgb{fullRange ? 0 : 16,
                  fixed(luma),
                  fixed(2.0 * (1.0 - kr) * chroma),
                  fixed(2.0 * kb * (1.0 - kb) / kg * chroma),
                  fixed(2.0 * kr * (1.0 - kr) / kg * chroma),
                  fixed(2.0 * (1.0 - kb) * chroma)};
}

}  // namespace

namespace {

bool DimensionsWithinLimits(int width, int height, const VideoLimits& limits) {
  return width > 0 && height > 0 && width <= limits.maxDimension && height <= limits.maxDimension;
}

/// Reads the file header into \p file. @return An error, or an empty string when it is valid.
std::string ReadIvfHeader(std::span<const std::uint8_t> bytes, const VideoLimits& limits,
                          IvfFile& file, std::size_t& headerBytes) {
  if (bytes.size() < kIvfFileHeaderBytes) {
    return "file is shorter than the 32-byte IVF header";
  }
  if (std::memcmp(bytes.data(), "DKIF", 4) != 0) {
    return "missing the DKIF signature";
  }
  if (ReadLe16(bytes, 4) != 0) {
    return "unsupported IVF version";
  }
  headerBytes = ReadLe16(bytes, 6);
  if (headerBytes < kIvfFileHeaderBytes || headerBytes > bytes.size()) {
    return "header length is outside the file";
  }
  file.fourcc.assign(reinterpret_cast<const char*>(bytes.data() + 8), 4);
  const int width = ReadLe16(bytes, 12);
  const int height = ReadLe16(bytes, 14);
  if (!DimensionsWithinLimits(width, height, limits)) {
    return "frame dimensions are zero or larger than the limit";
  }
  file.dimensions = Vector2i(width, height);
  file.rateNumerator = ReadLe32(bytes, 16);
  file.rateDenominator = ReadLe32(bytes, 20);
  if (file.rateNumerator == 0 || file.rateDenominator == 0) {
    return "frame rate is zero";
  }
  return {};
}

/// Reads the frames that follow the header at \p offset. @return An error, or an empty string.
std::string ReadIvfFrames(std::span<const std::uint8_t> bytes, std::size_t offset,
                          const VideoLimits& limits, IvfFile& file) {
  while (offset < bytes.size()) {
    if (bytes.size() - offset < kIvfFrameHeaderBytes) {
      return "truncated frame header";
    }
    const std::size_t frameBytes = ReadLe32(bytes, offset);
    offset += kIvfFrameHeaderBytes;
    if (frameBytes == 0 || frameBytes > limits.maxFrameBytes) {
      return "frame is empty or larger than the limit";
    }
    if (frameBytes > bytes.size() - offset) {
      return "truncated frame data";
    }
    if (file.frames.size() == limits.maxFrames) {
      return "more frames than the limit";
    }
    file.frames.push_back(bytes.subspan(offset, frameBytes));
    offset += frameBytes;
  }
  if (file.frames.empty()) {
    return "no frames";
  }
  const std::uint64_t pixels = static_cast<std::uint64_t>(file.dimensions.x) *
                               static_cast<std::uint64_t>(file.dimensions.y) * file.frames.size();
  return pixels > limits.maxDecodedPixels ? "clip would decode to more pixels than the limit"
                                          : std::string();
}

}  // namespace

IvfParseResult ParseIvf(std::span<const std::uint8_t> bytes, const VideoLimits& limits) {
  IvfFile file;
  std::size_t headerBytes = 0;
  std::string error = ReadIvfHeader(bytes, limits, file, headerBytes);
  if (error.empty()) {
    error = ReadIvfFrames(bytes, headerBytes, limits, file);
  }
  if (!error.empty()) {
    return error;
  }
  return file;
}

namespace {

/// Whether \p picture is \p dimensions large with planes of exactly the sizes it implies.
bool PictureMatches(const DecodedPicture& picture, Vector2i dimensions) {
  const std::size_t luma =
      static_cast<std::size_t>(dimensions.x) * static_cast<std::size_t>(dimensions.y);
  const std::size_t chroma = static_cast<std::size_t>((dimensions.x + 1) / 2) *
                             static_cast<std::size_t>((dimensions.y + 1) / 2);
  return picture.dimensions == dimensions && picture.y.size() == luma &&
         picture.u.size() == chroma && picture.v.size() == chroma;
}

}  // namespace

FrameStream::FrameStream(const IvfFile& file, std::unique_ptr<VideoDecoder> decoder,
                         const VideoLimits& limits)
    : file_(file), decoder_(std::move(decoder)), limits_(limits) {
  if (decoder_ == nullptr) {
    error_ = "no decoder";
  }
}

void FrameStream::fill() {
  while (pending_.empty() && error_.empty()) {
    bool ok = true;
    if (nextFrame_ < file_.frames.size()) {
      ok = decoder_->decode(file_.frames[nextFrame_++], pending_);
    } else if (!flushed_) {
      flushed_ = true;
      ok = decoder_->flush(pending_);
    } else {
      return;
    }
    if (!ok) {
      error_ = "the decoder rejected the stream";
    } else if (pending_.size() > limits_.maxPendingPictures) {
      error_ = "the decoder output more pictures than one frame allows";
    }
  }
}

std::optional<svg::RendererBitmap> FrameStream::next() {
  fill();
  if (!error_.empty() || pending_.empty()) {
    pending_.clear();
    return std::nullopt;
  }
  DecodedPicture picture = std::move(pending_.front());
  pending_.erase(pending_.begin());
  if (!PictureMatches(picture, file_.dimensions)) {
    error_ = "the decoder output a picture of another size";
    pending_.clear();
    return std::nullopt;
  }
  decodedPixels_ += static_cast<std::uint64_t>(picture.dimensions.x) *
                    static_cast<std::uint64_t>(picture.dimensions.y);
  if (decodedPixels_ > limits_.maxDecodedPixels) {
    error_ = "the clip decoded to more pixels than the limit";
    pending_.clear();
    return std::nullopt;
  }
  ++framesReturned_;
  return ConvertToRgba(picture);
}

std::size_t FrameStream::retainedPictureBytes() const {
  std::size_t bytes = 0;
  for (const DecodedPicture& picture : pending_) {
    bytes += picture.y.size() + picture.u.size() + picture.v.size();
  }
  return bytes;
}

svg::RendererBitmap ConvertToRgba(const DecodedPicture& picture) {
  const int width = picture.dimensions.x;
  const int height = picture.dimensions.y;
  const int chromaWidth = (width + 1) / 2;
  const YuvToRgb k = CoefficientsFor(picture.matrix, picture.fullRange);
  svg::RendererBitmap bitmap;
  bitmap.dimensions = picture.dimensions;
  bitmap.rowBytes = static_cast<std::size_t>(width) * 4;
  bitmap.alphaType = svg::AlphaType::Premultiplied;  // Opaque, so either interpretation holds.
  bitmap.pixels.resize(bitmap.rowBytes * height);
  for (int row = 0; row < height; ++row) {
    for (int column = 0; column < width; ++column) {
      const int chromaIndex = (row / 2) * chromaWidth + column / 2;
      const int luma = (picture.y[row * width + column] - k.lumaOffset) * k.lumaScale;
      const int cb = picture.u[chromaIndex] - 128;
      const int cr = picture.v[chromaIndex] - 128;
      const auto round = [](int value) { return (value + 32768) >> 16; };
      std::uint8_t* pixel = &bitmap.pixels[row * bitmap.rowBytes + column * 4];
      pixel[0] = Clamp8(round(luma + k.crToR * cr));
      pixel[1] = Clamp8(round(luma - k.cbToG * cb - k.crToG * cr));
      pixel[2] = Clamp8(round(luma + k.cbToB * cb));
      pixel[3] = 255;
    }
  }
  return bitmap;
}

DecodedPicture ConvertToBt709Yuv420(const svg::RendererBitmap& bitmap) {
  const int width = bitmap.dimensions.x;
  const int height = bitmap.dimensions.y;
  const int chromaWidth = (width + 1) / 2;
  const int chromaHeight = (height + 1) / 2;
  DecodedPicture picture;
  picture.dimensions = bitmap.dimensions;
  picture.y.resize(static_cast<std::size_t>(width) * height);
  picture.u.resize(static_cast<std::size_t>(chromaWidth) * chromaHeight);
  picture.v.resize(picture.u.size());
  // BT.709, limited range: Y = 16 + 219 Y', Cb = 128 + 224 (B' - Y') / 1.8556,
  // Cr = 128 + 224 (R' - Y') / 1.5748, with Y' = 0.2126 R' + 0.7152 G' + 0.0722 B'.
  const auto rgbAt = [&](int x, int y, int channel) {
    return bitmap.pixels[y * bitmap.rowBytes + x * 4 + channel] / 255.0;
  };
  const auto lumaOf = [](double r, double g, double b) {
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
  };
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const double luma = lumaOf(rgbAt(x, y, 0), rgbAt(x, y, 1), rgbAt(x, y, 2));
      picture.y[y * width + x] = Clamp8(static_cast<int>(16.0 + 219.0 * luma + 0.5));
    }
  }
  for (int cy = 0; cy < chromaHeight; ++cy) {
    for (int cx = 0; cx < chromaWidth; ++cx) {
      double cb = 0.0;
      double cr = 0.0;
      int samples = 0;
      for (int y = cy * 2; y < std::min(cy * 2 + 2, height); ++y) {
        for (int x = cx * 2; x < std::min(cx * 2 + 2, width); ++x) {
          const double r = rgbAt(x, y, 0);
          const double g = rgbAt(x, y, 1);
          const double b = rgbAt(x, y, 2);
          const double luma = lumaOf(r, g, b);
          cb += (b - luma) / 1.8556;
          cr += (r - luma) / 1.5748;
          ++samples;
        }
      }
      picture.u[cy * chromaWidth + cx] =
          Clamp8(static_cast<int>(128.0 + 224.0 * cb / samples + 0.5));
      picture.v[cy * chromaWidth + cx] =
          Clamp8(static_cast<int>(128.0 + 224.0 * cr / samples + 0.5));
    }
  }
  return picture;
}

}  // namespace donner::example
