#pragma once
/// @file
/// Incremental decoding of animated GIF images: \ref donner::svg::GifAnimation indexes the frames
/// of a GIF without decoding them, and \ref donner::svg::GifFrameDecoder composites them one at a
/// time onto a canvas.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"

namespace donner::svg {

/**
 * Limits on one animated GIF. Frames are admitted in file order until one of them is reached; the
 * animation then ends at the last admitted frame. An animation whose first frame cannot be admitted
 * is not an animation at all.
 */
struct GifAnimationLimits {
  /// Largest accepted width or height of the logical screen, in pixels.
  int maxDimension = 16384;
  /// Most frames admitted.
  std::size_t maxFrames = 4096;
  /// Longest admitted animation, in milliseconds after the delay clamp: ten minutes.
  std::uint64_t maxTotalDurationMs = 600'000;
  /**
   * Work bound for one pass through the animation, in canvas bytes: each frame is charged the full
   * RGBA canvas it produces. The budget is the encoded size times \ref maxDecodedBytesPerInputByte,
   * at least \ref minimumDecodedBytes, and never more than \ref maxDecodedBytesPerPass. This bounds
   * CPU work per pass, including a restart, not memory: a decoder retains at most two canvases.
   */
  std::uint64_t maxDecodedBytesPerInputByte = 4096;
  /// Floor of the per-pass work budget, so small inputs can still animate.
  std::uint64_t minimumDecodedBytes = 1024 * 1024;
  /// Absolute cap of the per-pass work budget: 4 GiB of canvas bytes.
  std::uint64_t maxDecodedBytesPerPass = std::uint64_t{4} << 30;
};

/// What happens to a frame's rectangle before the next frame is drawn.
enum class GifDisposal : std::uint8_t {
  Unspecified,        //!< Leave the frame in place, as \ref Keep does.
  Keep,               //!< Leave the frame in place.
  RestoreBackground,  //!< Clear the frame's rectangle to transparent.
  RestorePrevious,    //!< Restore the rectangle to what it was before the frame was drawn.
};

/// Prints \p disposal for diagnostics and test failure output.
inline std::ostream& operator<<(std::ostream& os, GifDisposal disposal) {
  switch (disposal) {
    case GifDisposal::Unspecified: return os << "Unspecified";
    case GifDisposal::Keep: return os << "Keep";
    case GifDisposal::RestoreBackground: return os << "RestoreBackground";
    case GifDisposal::RestorePrevious: return os << "RestorePrevious";
  }
  return os << "GifDisposal(" << static_cast<unsigned>(disposal) << ")";
}

/// One frame of a \ref GifAnimation, as indexed from the file.
struct GifFrame {
  /// Frame rectangle in the logical screen. It may extend past the screen, which clips it, but it
  /// always overlaps the screen: a frame wholly outside ends admission.
  int left = 0;
  int top = 0;              //!< See \ref left.
  int width = 0;            //!< See \ref left.
  int height = 0;           //!< See \ref left.
  bool interlaced = false;  //!< Whether the rows are stored in the four-pass interlaced order.
  GifDisposal disposal = GifDisposal::Unspecified;  //!< Disposal after the frame.
  std::optional<std::uint8_t> transparentIndex;     //!< Color index drawn as transparent.
  /// Display time after the clamp: a stored delay of 10 ms or less, zero included, becomes 100 ms.
  std::uint32_t delayMs = 0;
  std::size_t colorTableOffset = 0;  //!< Byte offset of the RGB color table this frame uses.
  std::uint16_t colorTableSize = 0;  //!< Entries in that table.
  std::size_t imageDataOffset = 0;   //!< Byte offset of the LZW minimum code size byte.
};

/**
 * Bytes a \ref GifFrameDecoder retains for a logical screen of \p screen: the RGBA canvas, a
 * second canvas when \p restorePrevious, and \p largestFramePixels color indices. Computed in 64
 * bits.
 *
 * @param screen Logical screen size.
 * @param largestFramePixels Pixels of the largest frame's part inside the screen.
 * @param restorePrevious Whether any frame restores to the previous image.
 * @param sizeMax Largest count the caller can allocate; the platform's `size_t` range by default.
 * @return The byte count, or null when it exceeds \p sizeMax.
 */
std::optional<std::size_t> GifRetainedBytes(
    Vector2i screen, std::uint64_t largestFramePixels, bool restorePrevious,
    std::uint64_t sizeMax = std::numeric_limits<std::size_t>::max());

/**
 * The frames, timing and loop count of a GIF, indexed from its blocks without decoding any pixels.
 * The encoded bytes are shared, not copied, so a \ref GifFrameDecoder can decode frames when asked.
 *
 * Immutable once parsed, so one instance can be shared between threads and decoders.
 */
class GifAnimation {
public:
  /**
   * Indexes \p bytes. Frames are admitted in order until a limit is reached or a block is
   * malformed (truncated, zero-size, wholly outside the logical screen, or without a color table).
   * Extensions other than graphic control and application blocks, plain text included, are
   * skipped; a graphic control extension applies to the next image even with such blocks between.
   *
   * @param bytes Encoded GIF, from untrusted input; shared with the result, never copied.
   * @param limits Limits for the whole animation.
   * @return The animation, or null when the file is not a GIF or its first frame is not admitted.
   */
  static std::optional<GifAnimation> Parse(std::shared_ptr<const std::vector<std::uint8_t>> bytes,
                                           const GifAnimationLimits& limits = {});

  /// Logical screen size in pixels.
  [[nodiscard]] Vector2i size() const { return size_; }
  /// Admitted frames, in display order.
  [[nodiscard]] const std::vector<GifFrame>& frames() const UTILS_LIFETIME_BOUND { return frames_; }
  /// Repetitions after the first play from the Netscape loop extension: 0 means forever. Absent
  /// when the file has no loop extension, in which case the animation plays once.
  [[nodiscard]] std::optional<std::uint16_t> loopCount() const { return loopCount_; }
  /// Sum of the admitted frames' delays, in milliseconds.
  [[nodiscard]] std::uint64_t totalDurationMs() const { return totalDurationMs_; }
  /// Canvas bytes one pass through the admitted frames decodes, within the work budget.
  [[nodiscard]] std::uint64_t decodedBytesPerPass() const { return decodedBytesPerPass_; }
  /**
   * Bytes a \ref GifFrameDecoder retains: the RGBA canvas, a second canvas when any admitted frame
   * restores to the previous image, and the color indices of the largest frame's part inside the
   * screen (see \ref GifRetainedBytes). Null when that does not fit in `size_t`.
   */
  [[nodiscard]] std::optional<std::size_t> retainedBytes() const;
  /// Bytes this index holds: the shared encoded file and the frame entries.
  [[nodiscard]] std::size_t heldBytes() const;
  /// The encoded bytes the frame offsets refer to.
  [[nodiscard]] std::span<const std::uint8_t> bytes() const UTILS_LIFETIME_BOUND { return *bytes_; }
  /**
   * Color of logical-screen pixels the first frame does not cover. It reproduces the single-image
   * decode, which fills them with the background entry of the global color table with red and
   * blue exchanged; set only when the file has a global color table and a nonzero background
   * index.
   */
  [[nodiscard]] std::optional<std::array<std::uint8_t, 4>> firstFrameFill() const {
    return firstFrameFill_;
  }

private:
  GifAnimation() = default;

  std::shared_ptr<const std::vector<std::uint8_t>> bytes_;
  Vector2i size_;
  std::vector<GifFrame> frames_;
  std::optional<std::uint16_t> loopCount_;
  std::uint64_t totalDurationMs_ = 0;
  std::uint64_t decodedBytesPerPass_ = 0;
  bool usesRestorePrevious_ = false;
  std::uint64_t largestFramePixels_ = 0;
  std::optional<std::array<std::uint8_t, 4>> firstFrameFill_;
};

/**
 * Composites the frames of a \ref GifAnimation onto an RGBA canvas, one frame per call. Nothing is
 * decoded until \ref advance is called, and going back means \ref restart followed by advancing
 * again, so a caller can bound the work it does per call and continue later.
 *
 * Not thread-safe: use one decoder from one thread at a time.
 */
class GifFrameDecoder {
public:
  /**
   * Creates a decoder after charging \ref GifAnimation::retainedBytes to \p admission, before any
   * buffer is allocated.
   *
   * @param animation Animation to decode.
   * @param admission Called once with the retained bytes; returning false refuses the decoder.
   *   Empty admits.
   * @return The decoder, or null when refused.
   */
  static std::unique_ptr<GifFrameDecoder> Create(std::shared_ptr<const GifAnimation> animation,
                                                 const std::function<bool(std::size_t)>& admission);

  /**
   * Disposes of the current frame and draws the next one. Returns false, changing nothing, at the
   * end of the playable frames. A frame whose pixel data is malformed or ends before all of its
   * pixels ends the animation at the frame before it: it returns false and \ref playableFrameCount
   * drops to the frames before it. Decoding stops at the frame's last pixel, so its LZW work is at
   * most twice the frame's pixels plus one 4096-entry chain. Pixels whose index has no entry in the
   * frame's color table are not drawn.
   */
  bool advance();

  /// Returns to before the first frame: the next \ref advance draws frame 0 on a clear canvas.
  void restart();

  /// Index of the frame on the canvas, or null before the first \ref advance.
  [[nodiscard]] std::optional<std::size_t> currentFrame() const { return currentFrame_; }

  /// The composited canvas, straight-alpha RGBA, `size().x * size().y * 4` bytes.
  [[nodiscard]] const std::vector<std::uint8_t>& canvas() const UTILS_LIFETIME_BOUND {
    return canvas_;
  }

  /// Frames that can be shown: the admitted frames, fewer once one failed to decode.
  [[nodiscard]] std::size_t playableFrameCount() const { return playableFrameCount_; }

  /// Canvas bytes decoded since the last \ref restart or creation. Test accessor.
  [[nodiscard]] std::uint64_t decodedBytesForTesting() const { return decodedBytes_; }

  /// LZW work of the last frame decoded: table entries walked plus pixels produced. Test accessor.
  [[nodiscard]] std::uint64_t lzwStepsForTesting() const { return lzwSteps_; }

private:
  explicit GifFrameDecoder(std::shared_ptr<const GifAnimation> animation);

  /// Applies the disposal of the frame now on the canvas.
  void disposeCurrent();
  /// Decodes \p frame's color indices into the scratch buffer. @return False on malformed data.
  bool decodeIndices(const GifFrame& frame);
  /// Draws the decoded indices of \p frame onto the canvas.
  void drawIndices(const GifFrame& frame, bool firstFrame);

  std::shared_ptr<const GifAnimation> animation_;
  std::vector<std::uint8_t> canvas_;
  std::vector<std::uint8_t> previous_;
  std::vector<std::uint8_t> indices_;
  std::optional<std::size_t> currentFrame_;
  std::size_t playableFrameCount_ = 0;
  std::uint64_t decodedBytes_ = 0;
  std::uint64_t lzwSteps_ = 0;
};

}  // namespace donner::svg
