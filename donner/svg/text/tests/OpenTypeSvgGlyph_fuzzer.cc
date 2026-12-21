#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/fonts/SfntUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/svg/core/FontVariant.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/OpenTypeSvgGlyph.h"
#include "donner/svg/text/TextBackendSimple.h"

namespace donner::svg {
namespace {

/// The case-scoped Twitter Color Emoji subset, whose `SVG ` table holds plain glyph documents and
/// whose GSUB `liga` feature joins emoji sequences, read once.
const std::vector<uint8_t>& SvgGlyphSeed() {
  static const std::vector<uint8_t> bytes = [] {
    const std::string path = Runfiles::instance().Rlocation(
        "third_party/resvg-test-suite/fonts/case-scoped/text/color-font/svg-font/"
        "TwitterColorEmoji.subset.ttf");
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                                std::istreambuf_iterator<char>());
  }();
  return bytes;
}

/// The seed with each three-byte group of \p mutations (a big-endian position, taken modulo the
/// table size, and an XOR mask) applied inside the table named \p tag only, so the face keeps
/// loading and every mutation reaches that table's reader.
std::vector<uint8_t> MutateTable(std::string_view tag, std::span<const uint8_t> mutations) {
  std::vector<uint8_t> bytes = SvgGlyphSeed();
  const auto table = fonts::FindSfntTable(bytes, tag);
  if (!table || table->empty()) {
    return bytes;
  }
  const size_t offset = static_cast<size_t>(table->data() - bytes.data());
  for (size_t i = 0; i + 3 <= mutations.size(); i += 3) {
    const size_t position = ((size_t{mutations[i]} << 8) | mutations[i + 1]) % table->size();
    bytes[offset + position] ^= mutations[i + 2];
  }
  return bytes;
}

}  // namespace

/// Fuzzer entry point, see https://llvm.org/docs/LibFuzzer.html
///
/// The first byte chooses the table to mutate: even bytes mutate `SVG `, odd bytes mutate GSUB.
/// The face is loaded as trusted, every glyph document it locates is decoded within a small
/// bound, and joined emoji sequences are shaped through the basic backend's ligature reader.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) {
    return 0;
  }
  const std::string_view tag = (data[0] & 1) == 0 ? "SVG " : "GSUB";
  std::vector<uint8_t> font = MutateTable(tag, std::span<const uint8_t>(data + 1, size - 1));

  Registry registry;
  FontManager manager(registry);
  const FontHandle handle = manager.loadFontData(font, FontDataTrust::Trusted);
  if (!handle) {
    return 0;
  }
  constexpr std::size_t kMaximumDecodedBytes = 64 * 1024;
  for (int glyph = 0; glyph < 24; ++glyph) {
    if (const auto metrics = QueryOpenTypeSvgGlyph(manager, handle, glyph)) {
      (void)DecodeOpenTypeSvgGlyph(manager, *metrics, kMaximumDecodedBytes);
    }
  }
  (void)QueryOpenTypeSvgGlyph(manager, handle, 65535);

  TextBackendSimple backend(manager, registry);
  for (const std::string_view text :
       {std::string_view("\xF0\x9F\x8F\xB3\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x8C\x88"),
        std::string_view("\xF0\x9F\x8F\xB3\xE2\x80\x8D\xF0\x9F\x8C\x88 a\xE2\x80\x8D\xE2\x80\x8D"),
        std::string_view("\xF0\x9F\x98\x81\xF0\x9F\x98\x80"),
        // Right-to-left text around a joined sequence takes the reversed grapheme path.
        std::string_view("\xD7\xA9\xD7\x9C\xF0\x9F\x8F\xB3\xE2\x80\x8D\xF0\x9F\x8C\x88"
                         "\xD7\x95\xD7\x9D")}) {
    (void)backend.shapeRun(handle, 32.0f, text, 0, text.size(), false, FontVariant::Normal, false);
  }
  return 0;
}

}  // namespace donner::svg
