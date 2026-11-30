#pragma once
/// @file
/// Video input for the `svg_video` example: a bounds-checked IVF reader, a small decoder seam, and
/// the YUV to RGBA conversion that turns decoded pictures into `foreignObject` frames.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"
#include "donner/svg/renderer/RendererImage.h"

namespace donner::example {

/// Limits on untrusted input. Every allocation the reader and decoder make is bounded by one of
/// these, never by an unchecked header field.
///
/// Memory: \ref FrameStream holds at most `maxPendingPictures` decoded pictures between calls,
/// each `1.5 * width * height` bytes, plus the RGBA frame it returns (`4 * width * height`); the
/// decoder itself holds its reference pictures, which dav1d bounds by the declared size. Work: a
/// clip whose frames could decode to more than `maxDecodedPixels` pixels in total is refused when
/// it is parsed, and decoding stops at that total whatever the stream claims.
struct VideoLimits {
  /// Largest accepted width or height, in pixels.
  int maxDimension = 4096;
  /// Largest accepted compressed frame, in bytes.
  std::size_t maxFrameBytes = 8u * 1024u * 1024u;
  /// Most frames read from one file; a file with more is rejected.
  std::size_t maxFrames = 10000;
  /// Most decoded pictures held between calls; a decoder that outputs more for one compressed
  /// frame is treated as failed.
  std::size_t maxPendingPictures = 2;
  /// Most pixels decoded from one clip, summed over its frames: 2^30, for example 64 frames of
  /// 4096x4096 or about 18,600 frames of 320x180.
  std::uint64_t maxDecodedPixels = std::uint64_t{1} << 30;
};

/// An IVF file: a 32-byte header followed by frames that each carry a 12-byte header.
struct IvfFile {
  /// Four-character codec code from the header, for example `AV01`.
  std::string fourcc;
  /// Frame size the header declares, in pixels.
  Vector2i dimensions;
  /// Frame rate as a rational, `rateNumerator / rateDenominator` frames per second.
  std::uint32_t rateNumerator = 0;
  /// See \ref rateNumerator.
  std::uint32_t rateDenominator = 0;
  /// Compressed frames, in file order, as views into the bytes passed to \ref ParseIvf.
  std::vector<std::span<const std::uint8_t>> frames;
};

/// Parse result: the file, or a description of why it was rejected.
using IvfParseResult = std::variant<IvfFile, std::string>;

/**
 * Parses an IVF container from untrusted bytes. Rejects a short or malformed file header, a header
 * length outside the file, zero or oversized dimensions, an empty or truncated frame, a frame
 * larger than \p limits allows, more frames than \p limits allows, and a clip whose frames could
 * decode to more than \ref VideoLimits::maxDecodedPixels. The header's frame count is not trusted
 * and not used.
 *
 * @param bytes File contents; the frames of the result point into it.
 * @param limits Bounds on dimensions, frame size and frame count.
 */
IvfParseResult ParseIvf(std::span<const std::uint8_t> bytes, const VideoLimits& limits = {});

/// YUV to RGB matrix of a decoded picture.
enum class YuvMatrix {
  Bt709,  //!< ITU-R BT.709, also used when the stream leaves the matrix unspecified.
  Bt601,  //!< ITU-R BT.601.
};

/// An 8-bit 4:2:0 picture, copied out of the decoder with tightly packed planes.
struct DecodedPicture {
  /// Size in pixels.
  Vector2i dimensions;
  /// Luma plane, `dimensions.x * dimensions.y` bytes.
  std::vector<std::uint8_t> y;
  /// Blue-difference chroma plane, `ceil(x / 2) * ceil(y / 2)` bytes.
  std::vector<std::uint8_t> u;
  /// Red-difference chroma plane, the same size as \ref u.
  std::vector<std::uint8_t> v;
  /// Matrix the stream signals.
  YuvMatrix matrix = YuvMatrix::Bt709;
  /// True for full-range samples (0 to 255), false for limited range (16 to 235 luma).
  bool fullRange = false;
};

/// Decodes the compressed frames of one stream. This is the example's only decoder seam: swapping
/// the codec means implementing this interface and \ref CreateAv1Decoder's counterpart.
class VideoDecoder {
public:
  virtual ~VideoDecoder() = default;

  /**
   * Decodes one compressed frame and appends every picture it completes to \p pictures.
   * @return False when the decoder rejects the data or outputs a picture this example cannot
   *   convert (not 8-bit 4:2:0, or not the expected size).
   */
  virtual bool decode(std::span<const std::uint8_t> frame,
                      std::vector<DecodedPicture>& pictures) = 0;

  /// Appends pictures still held by the decoder at the end of the stream. @return False on error.
  virtual bool flush(std::vector<DecodedPicture>& pictures) = 0;
};

/**
 * Creates an AV1 decoder for pictures of exactly \p dimensions. It runs on one thread with one
 * frame of delay, and it refuses frames larger than \p dimensions.
 *
 * @param dimensions Picture size the IVF header declared, already checked against the limits.
 * @return The decoder, or null when it could not be created.
 */
std::unique_ptr<VideoDecoder> CreateAv1Decoder(Vector2i dimensions);

/**
 * Decodes the frames of a parsed IVF file one at a time, so a player holds only the frame it shows.
 * It enforces \ref VideoLimits::maxPendingPictures and \ref VideoLimits::maxDecodedPixels.
 */
class FrameStream {
public:
  /**
   * @param file Parsed file; it and the bytes it views must outlive the stream.
   * @param decoder Decoder for `file.dimensions`, or null, which fails the first \ref next.
   * @param limits Limits to enforce; pass the ones the file was parsed with.
   */
  FrameStream(const IvfFile& file UTILS_LIFETIME_BOUND, std::unique_ptr<VideoDecoder> decoder,
              const VideoLimits& limits = {});

  /// The next frame as an opaque RGBA bitmap, or null at the end of the clip or on an error.
  std::optional<svg::RendererBitmap> next();

  /// Why decoding stopped early, or empty while it has not.
  [[nodiscard]] const std::string& error() const { return error_; }

  /// Frames returned so far.
  [[nodiscard]] std::size_t framesReturned() const { return framesReturned_; }

  /// Bytes of decoded pictures the stream holds between calls, not counting the decoder's own.
  [[nodiscard]] std::size_t retainedPictureBytes() const;

private:
  /// Feeds the decoder until it has a picture, the clip ends, or it fails.
  void fill();

  const IvfFile& file_;
  std::unique_ptr<VideoDecoder> decoder_;
  VideoLimits limits_;
  std::size_t nextFrame_ = 0;
  bool flushed_ = false;
  std::vector<DecodedPicture> pending_;
  std::uint64_t decodedPixels_ = 0;
  std::size_t framesReturned_ = 0;
  std::string error_;
};

/**
 * Converts a decoded picture to an opaque RGBA bitmap, using the picture's matrix and range, with
 * each chroma sample shared by its 2x2 block of luma samples.
 */
svg::RendererBitmap ConvertToRgba(const DecodedPicture& picture);

/**
 * Converts an opaque RGBA bitmap to an 8-bit 4:2:0 picture with the BT.709 matrix in limited
 * range, averaging each 2x2 block for chroma. Used to prepare encoder input.
 */
DecodedPicture ConvertToBt709Yuv420(const svg::RendererBitmap& bitmap);

}  // namespace donner::example
