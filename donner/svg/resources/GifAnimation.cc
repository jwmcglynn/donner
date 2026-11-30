#include "donner/svg/resources/GifAnimation.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace donner::svg {
namespace {

constexpr std::uint8_t kExtensionIntroducer = 0x21;
constexpr std::uint8_t kImageSeparator = 0x2C;
constexpr std::uint8_t kTrailer = 0x3B;
constexpr std::uint8_t kGraphicControlLabel = 0xF9;
constexpr std::uint8_t kApplicationLabel = 0xFF;
constexpr std::uint32_t kMinimumDelayMs = 100;
constexpr std::uint32_t kClampedDelayThresholdMs = 10;
constexpr int kMaxLzwBits = 12;
constexpr int kLzwTableSize = 1 << kMaxLzwBits;

/// Bounds-checked reading of the encoded bytes.
class ByteReader {
public:
  explicit ByteReader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

  [[nodiscard]] std::size_t position() const { return position_; }
  [[nodiscard]] bool has(std::size_t count) const { return bytes_.size() - position_ >= count; }

  std::optional<std::uint8_t> u8() {
    if (!has(1)) {
      return std::nullopt;
    }
    return bytes_[position_++];
  }

  std::optional<std::uint16_t> u16() {
    if (!has(2)) {
      return std::nullopt;
    }
    const auto value = static_cast<std::uint16_t>(bytes_[position_] | (bytes_[position_ + 1] << 8));
    position_ += 2;
    return value;
  }

  bool skip(std::size_t count) {
    if (!has(count)) {
      return false;
    }
    position_ += count;
    return true;
  }

  /// Skips a sequence of data sub-blocks up to and including its zero-length terminator.
  bool skipSubBlocks() {
    while (true) {
      const std::optional<std::uint8_t> length = u8();
      if (!length) {
        return false;
      }
      if (*length == 0) {
        return true;
      }
      if (!skip(*length)) {
        return false;
      }
    }
  }

  [[nodiscard]] std::span<const std::uint8_t> view(std::size_t count) const {
    return bytes_.subspan(position_, count);
  }

private:
  std::span<const std::uint8_t> bytes_;
  std::size_t position_ = 0;
};

/// Graphic control settings that apply to the next image only.
struct GraphicControl {
  GifDisposal disposal = GifDisposal::Unspecified;
  std::optional<std::uint8_t> transparentIndex;
  std::uint16_t delayCentiseconds = 0;
};

std::uint32_t ClampedDelayMs(std::uint16_t centiseconds) {
  const std::uint32_t delayMs = std::uint32_t{centiseconds} * 10u;
  return delayMs <= kClampedDelayThresholdMs ? kMinimumDelayMs : delayMs;
}

GifDisposal DisposalFromFlags(std::uint8_t flags) {
  switch ((flags >> 2) & 0x7) {
    case 1: return GifDisposal::Keep;
    case 2: return GifDisposal::RestoreBackground;
    case 3: return GifDisposal::RestorePrevious;
    default: return GifDisposal::Unspecified;
  }
}

/// Reads a graphic control extension's body, after its label. @return False when truncated.
bool ReadGraphicControl(ByteReader& reader, GraphicControl& control) {
  const std::optional<std::uint8_t> length = reader.u8();
  if (!length) {
    return false;
  }
  if (*length == 4) {
    const std::optional<std::uint8_t> flags = reader.u8();
    const std::optional<std::uint16_t> delay = reader.u16();
    const std::optional<std::uint8_t> transparent = reader.u8();
    if (!flags || !delay || !transparent) {
      return false;
    }
    control.disposal = DisposalFromFlags(*flags);
    control.delayCentiseconds = *delay;
    control.transparentIndex =
        (*flags & 0x01) != 0 ? std::optional<std::uint8_t>(*transparent) : std::nullopt;
  } else if (!reader.skip(*length)) {
    return false;
  }
  return reader.skipSubBlocks();
}

/// Reads an application extension's body, after its label, recording a Netscape loop count.
/// @return False when truncated.
bool ReadApplication(ByteReader& reader, std::optional<std::uint16_t>& loopCount) {
  const std::optional<std::uint8_t> length = reader.u8();
  if (!length || !reader.has(*length)) {
    return false;
  }
  const std::span<const std::uint8_t> identifier = reader.view(*length);
  const bool isLoop = *length == 11 && (std::memcmp(identifier.data(), "NETSCAPE2.0", 11) == 0 ||
                                        std::memcmp(identifier.data(), "ANIMEXTS1.0", 11) == 0);
  reader.skip(*length);
  if (!isLoop) {
    return reader.skipSubBlocks();
  }
  // The loop sub-block: identifier 1, then the repetition count.
  const std::optional<std::uint8_t> subLength = reader.u8();
  if (!subLength || !reader.has(*subLength)) {
    return false;
  }
  if (*subLength == 0) {
    return true;
  }
  const std::span<const std::uint8_t> sub = reader.view(*subLength);
  if (*subLength >= 3 && sub[0] == 1) {
    loopCount = static_cast<std::uint16_t>(sub[1] | (sub[2] << 8));
  }
  reader.skip(*subLength);
  return reader.skipSubBlocks();
}

/// Reads an extension block, after its introducer. @return False when truncated.
bool ReadExtension(ByteReader& reader, GraphicControl& control,
                   std::optional<std::uint16_t>& loopCount) {
  const std::optional<std::uint8_t> label = reader.u8();
  if (!label) {
    return false;
  }
  if (*label == kGraphicControlLabel) {
    return ReadGraphicControl(reader, control);
  }
  if (*label == kApplicationLabel) {
    return ReadApplication(reader, loopCount);
  }
  return reader.skipSubBlocks();
}

/// A color table's position in the file.
struct ColorTable {
  std::size_t offset = 0;
  std::uint16_t size = 0;
};

/// Reads the color table a packed flags byte announces, if any. @return False when truncated.
bool ReadColorTable(ByteReader& reader, std::uint8_t flags, std::optional<ColorTable>& table) {
  if ((flags & 0x80) == 0) {
    table.reset();
    return true;
  }
  const auto size = static_cast<std::uint16_t>(2u << (flags & 0x7));
  table = ColorTable{reader.position(), size};
  return reader.skip(std::size_t{size} * 3u);
}

/// An image descriptor's rectangle and packed flags.
struct ImageDescriptor {
  std::uint16_t left = 0;
  std::uint16_t top = 0;
  std::uint16_t width = 0;
  std::uint16_t height = 0;
  std::uint8_t flags = 0;
};

/// Reads an image descriptor after its separator. @return Null when truncated, zero-size, or
/// wholly outside the logical screen \p screen.
std::optional<ImageDescriptor> ReadImageDescriptor(ByteReader& reader, Vector2i screen) {
  if (!reader.has(9)) {
    return std::nullopt;
  }
  ImageDescriptor descriptor{*reader.u16(), *reader.u16(), *reader.u16(), *reader.u16(),
                             *reader.u8()};
  const bool empty = descriptor.width == 0 || descriptor.height == 0;
  if (empty || descriptor.left >= screen.x || descriptor.top >= screen.y) {
    return std::nullopt;
  }
  return descriptor;
}

/// Reads an image descriptor and skips its data, after the separator. @return The frame, or null
/// when the block is malformed and admission must stop.
std::optional<GifFrame> ReadImage(ByteReader& reader, const std::optional<ColorTable>& globalTable,
                                  const GraphicControl& control, Vector2i screen) {
  const std::optional<ImageDescriptor> descriptor = ReadImageDescriptor(reader, screen);
  std::optional<ColorTable> localTable;
  if (!descriptor || !ReadColorTable(reader, descriptor->flags, localTable)) {
    return std::nullopt;
  }
  const std::optional<ColorTable> table = localTable ? localTable : globalTable;
  if (!table) {
    return std::nullopt;
  }
  GifFrame frame;
  frame.left = descriptor->left;
  frame.top = descriptor->top;
  frame.width = descriptor->width;
  frame.height = descriptor->height;
  frame.interlaced = (descriptor->flags & 0x40) != 0;
  frame.disposal = control.disposal;
  frame.transparentIndex = control.transparentIndex;
  frame.delayMs = ClampedDelayMs(control.delayCentiseconds);
  frame.colorTableOffset = table->offset;
  frame.colorTableSize = table->size;
  frame.imageDataOffset = reader.position();
  if (!reader.skip(1) || !reader.skipSubBlocks()) {
    return std::nullopt;
  }
  return frame;
}

std::uint64_t WorkBudget(std::size_t inputBytes, const GifAnimationLimits& limits) {
  const std::uint64_t ratioBudget =
      inputBytes > limits.maxDecodedBytesPerPass /
                       std::max<std::uint64_t>(limits.maxDecodedBytesPerInputByte, 1)
          ? limits.maxDecodedBytesPerPass
          : inputBytes * limits.maxDecodedBytesPerInputByte;
  return std::min(limits.maxDecodedBytesPerPass, std::max(limits.minimumDecodedBytes, ratioBudget));
}

/// Reads LZW codes of a given width from a sequence of data sub-blocks.
class SubBlockBitReader {
public:
  SubBlockBitReader(std::span<const std::uint8_t> bytes, std::size_t offset)
      : bytes_(bytes), position_(offset) {}

  /// The next code of \p width bits, or null at the end of the data.
  std::optional<int> read(int width) {
    while (bitCount_ < width) {
      if (!fillByte()) {
        return std::nullopt;
      }
    }
    const int code = static_cast<int>(bits_ & ((1u << width) - 1u));
    bits_ >>= width;
    bitCount_ -= width;
    return code;
  }

private:
  bool fillByte() {
    if (blockRemaining_ == 0) {
      if (ended_ || position_ >= bytes_.size() || bytes_[position_] == 0) {
        ended_ = true;
        return false;
      }
      blockRemaining_ = bytes_[position_++];
    }
    if (position_ >= bytes_.size()) {
      ended_ = true;
      return false;
    }
    bits_ |= std::uint32_t{bytes_[position_++]} << bitCount_;
    bitCount_ += 8;
    --blockRemaining_;
    return true;
  }

  std::span<const std::uint8_t> bytes_;
  std::size_t position_;
  std::size_t blockRemaining_ = 0;
  std::uint32_t bits_ = 0;
  int bitCount_ = 0;
  bool ended_ = false;
};

/// Destination row of source row \p row in a frame of \p height rows, for the interlaced order.
int InterlacedRow(int row, int height) {
  constexpr int kStart[4] = {0, 4, 2, 1};
  constexpr int kStep[4] = {8, 8, 4, 2};
  for (int pass = 0; pass < 4; ++pass) {
    const int rows =
        kStart[pass] < height ? (height - kStart[pass] + kStep[pass] - 1) / kStep[pass] : 0;
    if (row < rows) {
      return kStart[pass] + row * kStep[pass];
    }
    row -= rows;
  }
  return height;
}

/// Pixels of a frame's rectangle that lie inside the logical screen.
Vector2i VisibleExtent(const GifFrame& frame, Vector2i screen) {
  return Vector2i(std::min(frame.width, screen.x - frame.left),
                  std::min(frame.height, screen.y - frame.top));
}

/// Receives decoded color indices in storage order and keeps only those inside the logical
/// screen, so a frame never needs more than the screen's pixel count of storage.
class FrameSink {
public:
  FrameSink(const GifFrame& frame, Vector2i screen, std::vector<std::uint8_t>& indices)
      : width_(frame.width),
        height_(frame.height),
        interlaced_(frame.interlaced),
        visible_(VisibleExtent(frame, screen)),
        total_(std::uint64_t(frame.width) * std::uint64_t(frame.height)),
        indices_(indices) {
    indices_.assign(std::size_t(visible_.x) * std::size_t(visible_.y), 0);
    row_ = rowFor(0);
  }

  /// Whether every pixel of the frame has been produced.
  [[nodiscard]] bool full() const { return produced_ >= total_; }

  void put(std::uint8_t index) {
    if (column_ < visible_.x && row_ < visible_.y) {
      indices_[std::size_t(row_) * std::size_t(visible_.x) + std::size_t(column_)] = index;
    }
    ++produced_;
    if (++column_ == width_) {
      column_ = 0;
      row_ = rowFor(++storedRow_);
    }
  }

private:
  [[nodiscard]] int rowFor(int storedRow) const {
    return interlaced_ ? InterlacedRow(storedRow, height_) : storedRow;
  }

  int width_;
  int height_;
  bool interlaced_;
  Vector2i visible_;
  std::uint64_t total_;
  std::uint64_t produced_ = 0;
  int column_ = 0;
  int storedRow_ = 0;
  int row_ = 0;
  std::vector<std::uint8_t>& indices_;
};

/// GIF variant of LZW: variable code width from the minimum code size plus one up to 12 bits, a
/// clear code that resets the table, and an end-of-information code. Decoding stops as soon as the
/// frame has all of its pixels; any data after that is ignored.
class LzwDecoder {
public:
  LzwDecoder(int minimumCodeSize, FrameSink& sink)
      : minimumCodeSize_(minimumCodeSize), clear_(1 << minimumCodeSize), sink_(sink) {
    for (int code = 0; code < clear_; ++code) {
      suffix_[code] = static_cast<std::uint8_t>(code);
      first_[code] = static_cast<std::uint8_t>(code);
      prefix_[code] = -1;
    }
    reset();
  }

  /// Decodes until the end-of-information code or the end of the data.
  /// @return False on a code that refers to an entry not yet defined.
  bool run(SubBlockBitReader& reader) {
    while (!sink_.full()) {
      const std::optional<int> code = reader.read(codeWidth_);
      if (!code || *code == clear_ + 1) {
        return true;
      }
      if (*code == clear_) {
        reset();
      } else if (!decode(*code)) {
        return false;
      }
    }
    return true;
  }

  /// Table entries walked plus pixels produced.
  [[nodiscard]] std::uint64_t steps() const { return steps_; }

private:
  void reset() {
    codeWidth_ = minimumCodeSize_ + 1;
    next_ = clear_ + 2;
    previous_ = -1;
  }

  bool decode(int code) {
    if (previous_ < 0) {
      if (code >= clear_) {
        return false;
      }
      emit(code);
      previous_ = code;
      return true;
    }
    if (code > next_) {
      return false;
    }
    if (next_ < kLzwTableSize) {
      prefix_[next_] = static_cast<std::int16_t>(previous_);
      suffix_[next_] = code < next_ ? first_[code] : first_[previous_];
      first_[next_] = first_[previous_];
      ++next_;
      if (next_ == (1 << codeWidth_) && codeWidth_ < kMaxLzwBits) {
        ++codeWidth_;
      }
    } else if (code == next_) {
      return false;
    }
    emit(code);
    previous_ = code;
    return true;
  }

  void emit(int code) {
    int depth = 0;
    for (int current = code; current >= 0; current = prefix_[current]) {
      stack_[depth++] = suffix_[current];
    }
    steps_ += std::uint64_t(depth);
    while (depth > 0 && !sink_.full()) {
      sink_.put(stack_[--depth]);
      ++steps_;
    }
  }

  int minimumCodeSize_;
  int clear_;
  int codeWidth_ = 0;
  int next_ = 0;
  int previous_ = -1;
  std::uint64_t steps_ = 0;
  FrameSink& sink_;
  std::array<std::int16_t, kLzwTableSize> prefix_{};
  std::array<std::uint8_t, kLzwTableSize> suffix_{};
  std::array<std::uint8_t, kLzwTableSize> first_{};
  std::array<std::uint8_t, kLzwTableSize> stack_{};
};

/// The part of a frame's rectangle inside the logical screen.
struct ClippedRect {
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
};

ClippedRect Clip(const GifFrame& frame, Vector2i size) {
  return ClippedRect{std::min(frame.left, size.x), std::min(frame.top, size.y),
                     std::min(frame.left + frame.width, size.x),
                     std::min(frame.top + frame.height, size.y)};
}

void FillRect(std::vector<std::uint8_t>& canvas, Vector2i size, const ClippedRect& rect,
              const std::array<std::uint8_t, 4>& color) {
  for (int y = rect.top; y < rect.bottom; ++y) {
    for (int x = rect.left; x < rect.right; ++x) {
      std::copy(color.begin(), color.end(),
                canvas.begin() + (static_cast<std::ptrdiff_t>(y) * size.x + x) * 4);
    }
  }
}

}  // namespace

namespace {

/// The logical screen descriptor.
struct Screen {
  Vector2i size;
  std::uint8_t flags = 0;
  std::uint8_t backgroundIndex = 0;
};

/// Reads the signature and logical screen descriptor. @return Null for a file that is not a GIF or
/// whose screen is empty or larger than the limit.
std::optional<Screen> ReadScreen(ByteReader& reader, std::span<const std::uint8_t> bytes,
                                 const GifAnimationLimits& limits) {
  if (!reader.has(13) || (std::memcmp(bytes.data(), "GIF87a", 6) != 0 &&
                          std::memcmp(bytes.data(), "GIF89a", 6) != 0)) {
    return std::nullopt;
  }
  reader.skip(6);
  Screen screen;
  screen.size.x = *reader.u16();
  screen.size.y = *reader.u16();
  screen.flags = *reader.u8();
  screen.backgroundIndex = *reader.u8();
  reader.skip(1);
  const bool empty = screen.size.x == 0 || screen.size.y == 0;
  if (empty || std::max(screen.size.x, screen.size.y) > limits.maxDimension) {
    return std::nullopt;
  }
  return screen;
}

/// The color the single-image decode gives pixels the first frame leaves uncovered: the global
/// table entry of the background index, opaque, with red and blue exchanged as that decoder
/// draws it. The first frame reproduces it so a host switching from the static image sees no
/// change.
std::optional<std::array<std::uint8_t, 4>> FirstFrameFill(std::span<const std::uint8_t> bytes,
                                                          const std::optional<ColorTable>& table,
                                                          std::uint8_t backgroundIndex) {
  if (!table || backgroundIndex == 0 || backgroundIndex >= table->size) {
    return std::nullopt;
  }
  const std::size_t entry = table->offset + std::size_t{backgroundIndex} * 3u;
  return std::array<std::uint8_t, 4>{bytes[entry + 2], bytes[entry + 1], bytes[entry], 255};
}

/// Running totals of the admitted frames.
struct Totals {
  std::size_t frames = 0;
  std::uint64_t durationMs = 0;
  std::uint64_t decodedBytes = 0;
};

/// Whether one more frame of \p delayMs fits the limits.
bool Admits(const Totals& totals, std::uint32_t delayMs, std::uint64_t canvasBytes,
            std::uint64_t workBudget, const GifAnimationLimits& limits) {
  return totals.frames < limits.maxFrames &&
         totals.durationMs + delayMs <= limits.maxTotalDurationMs &&
         totals.decodedBytes + canvasBytes <= workBudget;
}

}  // namespace

std::optional<GifAnimation> GifAnimation::Parse(
    std::shared_ptr<const std::vector<std::uint8_t>> bytes, const GifAnimationLimits& limits) {
  if (bytes == nullptr) {
    return std::nullopt;
  }
  GifAnimation animation;
  animation.bytes_ = std::move(bytes);
  ByteReader reader(*animation.bytes_);
  const std::optional<Screen> screen = ReadScreen(reader, *animation.bytes_, limits);
  std::optional<ColorTable> globalTable;
  if (!screen || !ReadColorTable(reader, screen->flags, globalTable)) {
    return std::nullopt;
  }
  animation.size_ = screen->size;
  animation.firstFrameFill_ =
      FirstFrameFill(*animation.bytes_, globalTable, screen->backgroundIndex);

  const std::uint64_t canvasBytes =
      std::uint64_t(screen->size.x) * std::uint64_t(screen->size.y) * 4u;
  const std::uint64_t workBudget = WorkBudget(animation.bytes_->size(), limits);
  GraphicControl control;
  Totals totals;
  while (const std::optional<std::uint8_t> tag = reader.u8()) {
    if (*tag == kExtensionIntroducer) {
      if (!ReadExtension(reader, control, animation.loopCount_)) {
        break;
      }
      continue;
    }
    if (*tag != kImageSeparator) {
      break;  // The trailer, or an unknown block.
    }
    const std::optional<GifFrame> frame = ReadImage(reader, globalTable, control, screen->size);
    control = GraphicControl();
    if (!frame || !Admits(totals, frame->delayMs, canvasBytes, workBudget, limits)) {
      break;
    }
    animation.usesRestorePrevious_ |= frame->disposal == GifDisposal::RestorePrevious;
    const Vector2i visible = VisibleExtent(*frame, screen->size);
    animation.largestFramePixels_ = std::max(animation.largestFramePixels_,
                                             std::uint64_t(visible.x) * std::uint64_t(visible.y));
    totals = Totals{totals.frames + 1, totals.durationMs + frame->delayMs,
                    totals.decodedBytes + canvasBytes};
    animation.frames_.push_back(*frame);
  }
  animation.totalDurationMs_ = totals.durationMs;
  animation.decodedBytesPerPass_ = totals.decodedBytes;
  if (animation.frames_.empty()) {
    return std::nullopt;
  }
  return animation;
}

std::optional<std::size_t> GifRetainedBytes(Vector2i screen, std::uint64_t largestFramePixels,
                                            bool restorePrevious, std::uint64_t sizeMax) {
  // The screen's sides are 16-bit fields and the frame pixels lie within it, so these products
  // and sums fit in 64 bits; only the narrowing to the caller's size range can fail.
  const std::uint64_t canvas = std::uint64_t(std::max(screen.x, 0)) *
                               std::uint64_t(std::max(screen.y, 0)) * 4u;
  const std::uint64_t total = canvas * (restorePrevious ? 2u : 1u) + largestFramePixels;
  if (total > sizeMax) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(total);
}

std::optional<std::size_t> GifAnimation::retainedBytes() const {
  return GifRetainedBytes(size_, largestFramePixels_, usesRestorePrevious_);
}

std::size_t GifAnimation::heldBytes() const {
  return bytes_->size() + frames_.size() * sizeof(GifFrame);
}

GifFrameDecoder::GifFrameDecoder(std::shared_ptr<const GifAnimation> animation)
    : animation_(std::move(animation)), playableFrameCount_(animation_->frames().size()) {}

std::unique_ptr<GifFrameDecoder> GifFrameDecoder::Create(
    std::shared_ptr<const GifAnimation> animation,
    const std::function<bool(std::size_t)>& admission) {
  const std::optional<std::size_t> retained =
      animation != nullptr ? animation->retainedBytes() : std::nullopt;
  if (!retained || (admission && !admission(*retained))) {
    return nullptr;
  }
  auto decoder = std::unique_ptr<GifFrameDecoder>(new GifFrameDecoder(std::move(animation)));
  decoder->restart();
  return decoder;
}

void GifFrameDecoder::restart() {
  const Vector2i size = animation_->size();
  canvas_.assign(std::size_t(size.x) * std::size_t(size.y) * 4u, 0);
  currentFrame_.reset();
  decodedBytes_ = 0;
}

bool GifFrameDecoder::advance() {
  const std::size_t next = currentFrame_ ? *currentFrame_ + 1 : 0;
  if (next >= playableFrameCount_) {
    return false;
  }
  const GifFrame& frame = animation_->frames()[next];
  if (!decodeIndices(frame)) {
    playableFrameCount_ = next;
    return false;
  }
  if (currentFrame_) {
    disposeCurrent();
  }
  if (frame.disposal == GifDisposal::RestorePrevious) {
    previous_ = canvas_;
  }
  drawIndices(frame, next == 0);
  decodedBytes_ += canvas_.size();
  currentFrame_ = next;
  return true;
}

void GifFrameDecoder::disposeCurrent() {
  const GifFrame& frame = animation_->frames()[*currentFrame_];
  const Vector2i size = animation_->size();
  const ClippedRect rect = Clip(frame, size);
  if (frame.disposal == GifDisposal::RestoreBackground) {
    FillRect(canvas_, size, rect, {0, 0, 0, 0});
  } else if (frame.disposal == GifDisposal::RestorePrevious && !previous_.empty()) {
    for (int y = rect.top; y < rect.bottom; ++y) {
      const std::ptrdiff_t start = (static_cast<std::ptrdiff_t>(y) * size.x + rect.left) * 4;
      std::copy(previous_.begin() + start, previous_.begin() + start + (rect.right - rect.left) * 4,
                canvas_.begin() + start);
    }
  }
}

bool GifFrameDecoder::decodeIndices(const GifFrame& frame) {
  const std::span<const std::uint8_t> bytes = animation_->bytes();
  const int minimumCodeSize = bytes[frame.imageDataOffset];
  if (minimumCodeSize < 2 || minimumCodeSize > 8) {
    return false;
  }
  FrameSink sink(frame, animation_->size(), indices_);
  SubBlockBitReader reader(bytes, frame.imageDataOffset + 1);
  LzwDecoder lzw(minimumCodeSize, sink);
  const bool valid = lzw.run(reader);
  lzwSteps_ = lzw.steps();
  // A frame is shown only when its data supplies every pixel; data that ends early, with or
  // without the end-of-information code, ends the animation before the frame.
  return valid && sink.full();
}

void GifFrameDecoder::drawIndices(const GifFrame& frame, bool firstFrame) {
  const Vector2i size = animation_->size();
  const std::span<const std::uint8_t> bytes = animation_->bytes();
  if (firstFrame && animation_->firstFrameFill()) {
    FillRect(canvas_, size, ClippedRect{0, 0, size.x, size.y}, *animation_->firstFrameFill());
    FillRect(canvas_, size, Clip(frame, size), {0, 0, 0, 0});
  }
  const Vector2i visible = VisibleExtent(frame, size);
  for (int row = 0; row < visible.y; ++row) {
    const int y = frame.top + row;
    for (int column = 0; column < visible.x; ++column) {
      const std::uint8_t index = indices_[std::size_t(row) * std::size_t(visible.x) + column];
      if (index == frame.transparentIndex || index >= frame.colorTableSize) {
        continue;
      }
      const std::size_t color = frame.colorTableOffset + std::size_t{index} * 3u;
      std::uint8_t* pixel =
          &canvas_[(static_cast<std::size_t>(y) * size.x + frame.left + column) * 4u];
      pixel[0] = bytes[color];
      pixel[1] = bytes[color + 1];
      pixel[2] = bytes[color + 2];
      pixel[3] = 255;
    }
  }
}

}  // namespace donner::svg
