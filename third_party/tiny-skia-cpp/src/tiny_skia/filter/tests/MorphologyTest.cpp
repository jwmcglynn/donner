/// Direct parity tests for separable van Herk/Gil-Werman morphology across block boundaries.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "tiny_skia/filter/Morphology.h"

namespace tiny_skia::filter {
namespace {

std::array<std::uint8_t, 4> patternPixelU8(int x, int y) {
  const auto v = static_cast<std::uint32_t>((x + 1) * 37 + (y + 1) * 91);
  return {
      static_cast<std::uint8_t>((v * 17u + 13u) & 0xFFu),
      static_cast<std::uint8_t>((v * 53u + 71u) & 0xFFu),
      static_cast<std::uint8_t>((v * 97u + 199u) & 0xFFu),
      static_cast<std::uint8_t>((v * 131u + 29u) & 0xFFu),
  };
}

template <typename T>
std::vector<T> naiveMorphology2d(const std::vector<T>& src, int w, int h, MorphologyOp op,
                                 int radiusX, int radiusY) {
  const int rx = std::clamp(radiusX, 0, w);
  const int ry = std::clamp(radiusY, 0, h);
  const auto combine = [op](T a, T b) {
    return op == MorphologyOp::Dilate ? std::max(a, b) : std::min(a, b);
  };

  std::vector<T> horiz(src.size());
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const int x0 = std::max(0, x - rx);
      const int x1 = std::min(w - 1, x + rx);
      for (int c = 0; c < 4; ++c) {
        T acc = src[static_cast<std::size_t>((y * w + x0) * 4 + c)];
        for (int kx = x0 + 1; kx <= x1; ++kx) {
          acc = combine(acc, src[static_cast<std::size_t>((y * w + kx) * 4 + c)]);
        }
        horiz[static_cast<std::size_t>((y * w + x) * 4 + c)] = acc;
      }
    }
  }

  std::vector<T> dst(src.size());
  for (int y = 0; y < h; ++y) {
    const int y0 = std::max(0, y - ry);
    const int y1 = std::min(h - 1, y + ry);
    for (int x = 0; x < w; ++x) {
      for (int c = 0; c < 4; ++c) {
        T acc = horiz[static_cast<std::size_t>((y0 * w + x) * 4 + c)];
        for (int ky = y0 + 1; ky <= y1; ++ky) {
          acc = combine(acc, horiz[static_cast<std::size_t>((ky * w + x) * 4 + c)]);
        }
        dst[static_cast<std::size_t>((y * w + x) * 4 + c)] = acc;
      }
    }
  }
  return dst;
}

void verifyCase(int w, int h, MorphologyOp op, int radiusX, int radiusY) {
  auto srcU8 = Pixmap::fromSize(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
  auto dstU8 = Pixmap::fromSize(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
  auto srcF = FloatPixmap::fromSize(w, h);
  auto dstF = FloatPixmap::fromSize(w, h);
  ASSERT_TRUE(srcU8 && dstU8 && srcF && dstF);

  std::vector<std::uint8_t> rawU8(static_cast<std::size_t>(w * h * 4));
  std::vector<float> rawF(static_cast<std::size_t>(w * h * 4));
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const auto px = patternPixelU8(x, y);
      const std::size_t off = static_cast<std::size_t>((y * w + x) * 4);
      for (int c = 0; c < 4; ++c) {
        rawU8[off + c] = px[c];
        rawF[off + c] = static_cast<float>(px[c]) / 255.0f;
      }
    }
  }
  std::copy(rawU8.begin(), rawU8.end(), srcU8->data().begin());
  std::copy(rawF.begin(), rawF.end(), srcF->data().begin());

  morphology(*srcU8, *dstU8, op, radiusX, radiusY);
  morphology(*srcF, *dstF, op, radiusX, radiusY);

  const std::vector<std::uint8_t> expectedU8 = naiveMorphology2d(rawU8, w, h, op, radiusX, radiusY);
  const std::vector<float> expectedF = naiveMorphology2d(rawF, w, h, op, radiusX, radiusY);

  for (std::size_t i = 0; i < expectedU8.size(); ++i) {
    EXPECT_EQ(dstU8->data()[i], expectedU8[i])
        << "uint8 mismatch at index=" << i << " size=" << w << "x" << h
        << " op=" << static_cast<int>(op) << " r=(" << radiusX << "," << radiusY << ")";
    EXPECT_FLOAT_EQ(dstF->data()[i], expectedF[i])
        << "float mismatch at index=" << i << " size=" << w << "x" << h
        << " op=" << static_cast<int>(op) << " r=(" << radiusX << "," << radiusY << ")";
  }
}

TEST(MorphologyTest, MatchesSlidingWindowReferenceAcrossLengthsAndRadii) {
  for (const MorphologyOp op : {MorphologyOp::Erode, MorphologyOp::Dilate}) {
    for (int length = 1; length <= 15; ++length) {
      for (int radius = 0; radius <= 6; ++radius) {
        verifyCase(length, 1, op, radius, 0);
        verifyCase(1, length, op, 0, radius);
      }
    }
    verifyCase(12, 11, op, 3, 2);
  }
}

}  // namespace
}  // namespace tiny_skia::filter
