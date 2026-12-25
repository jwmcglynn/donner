#include "donner/editor/tests/BitmapCompareCommon.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace donner::editor::tests::detail {

namespace {

constexpr std::size_t kMaxFlattenedLength = 128u;
constexpr std::size_t kHashHexLength = 8u;

bool IsSafeArtifactChar(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
         c == '_' || c == '-';
}

uint32_t HashFnv1a32(std::string_view input) {
  uint32_t hash = 2166136261u;
  for (unsigned char c : input) {
    hash ^= static_cast<uint32_t>(c);
    hash *= 16777619u;
  }
  return hash;
}

std::string ToHex8(uint32_t value) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string out(kHashHexLength, '0');
  for (std::size_t i = kHashHexLength; i > 0; --i) {
    out[i - 1] = kHex[value & 0xfu];
    value >>= 4u;
  }
  return out;
}

}  // namespace

std::string Flatten(std::string_view path) {
  std::string out;
  if (path.size() > kMaxFlattenedLength) {
    // Preserve the tail so callers passing full paths keep the filename and extension (e.g. .png),
    // while hashing the full original string so distinct prefixes produce distinct names.
    constexpr std::size_t kTailLength = kMaxFlattenedLength - kHashHexLength - 1u;
    out.reserve(kMaxFlattenedLength);
    out.append(ToHex8(HashFnv1a32(path)));
    out.push_back('_');
    for (char raw : path.substr(path.size() - kTailLength)) {
      const unsigned char c = static_cast<unsigned char>(raw);
      out.push_back(IsSafeArtifactChar(c) ? static_cast<char>(c) : '_');
    }
    return out;
  }
  out.reserve(path.size());
  for (char raw : path) {
    const unsigned char c = static_cast<unsigned char>(raw);
    out.push_back(IsSafeArtifactChar(c) ? static_cast<char>(c) : '_');
  }
  return out;
}

std::filesystem::path DiffOutputDir() {
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR"); dir != nullptr) {
    return std::filesystem::path(dir);
  }
  return std::filesystem::temp_directory_path();
}

std::vector<uint8_t> BuildSideBySide(const std::vector<uint8_t>& expected, int expectedWidth,
                                     int expectedHeight, std::size_t expectedStrideInPixels,
                                     const std::vector<uint8_t>& actual, int actualWidth,
                                     int actualHeight, std::size_t actualStrideInPixels) {
  const int combinedWidth = expectedWidth + actualWidth;
  const int combinedHeight = std::max(expectedHeight, actualHeight);
  const std::size_t combinedStride = static_cast<std::size_t>(combinedWidth);
  std::vector<uint8_t> combined(combinedStride * static_cast<std::size_t>(combinedHeight) * 4u, 0u);

  for (int y = 0; y < expectedHeight; ++y) {
    const std::size_t srcOffset = static_cast<std::size_t>(y) * expectedStrideInPixels * 4u;
    uint8_t* dst = combined.data() + static_cast<std::size_t>(y) * combinedStride * 4u;
    std::memcpy(dst, expected.data() + srcOffset, static_cast<std::size_t>(expectedWidth) * 4u);
  }
  for (int y = 0; y < actualHeight; ++y) {
    const std::size_t srcOffset = static_cast<std::size_t>(y) * actualStrideInPixels * 4u;
    uint8_t* dst = combined.data() + static_cast<std::size_t>(y) * combinedStride * 4u +
                   static_cast<std::size_t>(expectedWidth) * 4u;
    std::memcpy(dst, actual.data() + srcOffset, static_cast<std::size_t>(actualWidth) * 4u);
  }
  return combined;
}

}  // namespace donner::editor::tests::detail
