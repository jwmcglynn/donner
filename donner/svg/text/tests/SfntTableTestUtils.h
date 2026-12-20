#pragma once
/// @file
/// Test helpers that rebuild an SFNT font with one table replaced or added.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace donner::svg::tests {

inline std::uint16_t ReadBe16(std::span<const std::uint8_t> bytes, std::size_t offset) {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[offset]) << 8u) |
                                    bytes[offset + 1u]);
}

inline std::uint32_t ReadBe32(std::span<const std::uint8_t> bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(ReadBe16(bytes, offset)) << 16u) |
         ReadBe16(bytes, offset + 2u);
}

inline void AppendBe16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
  bytes.push_back(static_cast<std::uint8_t>(value >> 8u));
  bytes.push_back(static_cast<std::uint8_t>(value));
}

inline void AppendBe32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
  AppendBe16(bytes, static_cast<std::uint16_t>(value >> 16u));
  AppendBe16(bytes, static_cast<std::uint16_t>(value));
}

struct SfntTableForTest {
  std::array<std::uint8_t, 4> tag{};
  std::vector<std::uint8_t> data;
};

inline std::vector<std::uint8_t> EncodeSfntForTest(std::span<const std::uint8_t, 4> magic,
                                                   std::vector<SfntTableForTest> tables) {
  std::ranges::sort(tables, {}, &SfntTableForTest::tag);
  std::vector<std::uint8_t> result(magic.begin(), magic.end());
  AppendBe16(result, static_cast<std::uint16_t>(tables.size()));
  result.resize(12u, 0u);
  std::size_t dataOffset = 12u + tables.size() * 16u;
  for (const SfntTableForTest& table : tables) {
    result.insert(result.end(), table.tag.begin(), table.tag.end());
    AppendBe32(result, 0u);
    AppendBe32(result, static_cast<std::uint32_t>(dataOffset));
    AppendBe32(result, static_cast<std::uint32_t>(table.data.size()));
    dataOffset += (table.data.size() + 3u) & ~std::size_t{3u};
  }
  for (const SfntTableForTest& table : tables) {
    result.insert(result.end(), table.data.begin(), table.data.end());
    while (result.size() % 4u != 0u) {
      result.push_back(0u);
    }
  }
  return result;
}

inline std::vector<std::uint8_t> WithSfntTable(std::span<const std::uint8_t> font,
                                               std::string_view tag,
                                               std::vector<std::uint8_t> replacement) {
  if (font.size() < 12u || tag.size() != 4u) {
    ADD_FAILURE() << "Invalid SFNT font or replacement tag";
    return {};
  }
  const std::size_t count = ReadBe16(font, 4u);
  if (count > (font.size() - 12u) / 16u) {
    ADD_FAILURE() << "Invalid SFNT table directory";
    return {};
  }
  std::vector<SfntTableForTest> tables;
  tables.reserve(count + 1u);
  bool replaced = false;
  for (std::size_t index = 0; index < count; ++index) {
    const std::size_t record = 12u + index * 16u;
    const std::size_t offset = ReadBe32(font, record + 8u);
    const std::size_t length = ReadBe32(font, record + 12u);
    if (offset > font.size() || length > font.size() - offset) {
      ADD_FAILURE() << "Invalid SFNT table range";
      return {};
    }
    SfntTableForTest table;
    std::copy_n(font.begin() + static_cast<std::ptrdiff_t>(record), 4u, table.tag.begin());
    table.data.assign(font.begin() + static_cast<std::ptrdiff_t>(offset),
                      font.begin() + static_cast<std::ptrdiff_t>(offset + length));
    if (std::equal(tag.begin(), tag.end(), table.tag.begin())) {
      table.data = replacement;
      replaced = true;
    }
    tables.push_back(std::move(table));
  }
  if (!replaced) {
    SfntTableForTest table;
    std::copy(tag.begin(), tag.end(), table.tag.begin());
    table.data = std::move(replacement);
    tables.push_back(std::move(table));
  }
  return EncodeSfntForTest(std::span<const std::uint8_t, 4>(font.data(), 4u), std::move(tables));
}

inline std::vector<std::uint8_t> SvgGlyphTable(std::uint16_t glyphIndex, std::string_view source) {
  std::vector<std::uint8_t> result;
  AppendBe16(result, 0u);
  AppendBe32(result, 10u);
  AppendBe32(result, 0u);
  AppendBe16(result, 1u);
  AppendBe16(result, glyphIndex);
  AppendBe16(result, glyphIndex);
  AppendBe32(result, 14u);
  AppendBe32(result, static_cast<std::uint32_t>(source.size()));
  result.insert(result.end(), source.begin(), source.end());
  return result;
}

/// An `SVG ` table whose \p recordCount records, for glyphs \p firstGlyph onward, all name the
/// one document \p source.
inline std::vector<std::uint8_t> SvgGlyphTableWithRecords(std::uint16_t firstGlyph,
                                                          std::uint16_t recordCount,
                                                          std::string_view source) {
  std::vector<std::uint8_t> result;
  AppendBe16(result, 0u);
  AppendBe32(result, 10u);
  AppendBe32(result, 0u);
  AppendBe16(result, recordCount);
  for (std::uint16_t record = 0; record < recordCount; ++record) {
    const auto glyph = static_cast<std::uint16_t>(firstGlyph + record);
    AppendBe16(result, glyph);
    AppendBe16(result, glyph);
    AppendBe32(result, 2u + 12u * recordCount);
    AppendBe32(result, static_cast<std::uint32_t>(source.size()));
  }
  result.insert(result.end(), source.begin(), source.end());
  return result;
}

/// An `SVG ` table with one record for each of \p documents, for glyphs \p firstGlyph onward.
inline std::vector<std::uint8_t> SvgGlyphTableWithDocuments(
    std::uint16_t firstGlyph, std::span<const std::string> documents) {
  std::vector<std::uint8_t> result;
  AppendBe16(result, 0u);
  AppendBe32(result, 10u);
  AppendBe32(result, 0u);
  const auto count = static_cast<std::uint16_t>(documents.size());
  AppendBe16(result, count);
  std::uint32_t offset = 2u + 12u * count;
  for (std::uint16_t record = 0; record < count; ++record) {
    const auto glyph = static_cast<std::uint16_t>(firstGlyph + record);
    AppendBe16(result, glyph);
    AppendBe16(result, glyph);
    AppendBe32(result, offset);
    AppendBe32(result, static_cast<std::uint32_t>(documents[record].size()));
    offset += static_cast<std::uint32_t>(documents[record].size());
  }
  for (const std::string& document : documents) {
    result.insert(result.end(), document.begin(), document.end());
  }
  return result;
}

/// Writes the bit stream of a deflate member.
class DeflateBitWriterForTest {
public:
  explicit DeflateBitWriterForTest(std::vector<std::uint8_t>& out) : out_(out) {}

  /// Append \p count bits of \p value, least significant first, as deflate packs plain fields.
  void field(std::uint32_t value, int count) {
    for (int bit = 0; bit < count; ++bit) {
      put((value >> bit) & 1u);
    }
  }

  /// Append a \p count bit Huffman code, most significant bit first.
  void code(std::uint32_t value, int count) {
    for (int bit = count - 1; bit >= 0; --bit) {
      put((value >> bit) & 1u);
    }
  }

  /// Append \p data as stored blocks, the last one final when \p final.
  void stored(std::string_view data, bool final) {
    std::size_t offset = 0;
    do {
      const std::size_t length = std::min<std::size_t>(data.size() - offset, 0xffffu);
      field(final && offset + length == data.size() ? 1u : 0u, 1);
      field(0u, 2);
      if (used_ != 0) {
        out_.push_back(pending_);
        pending_ = 0;
        used_ = 0;
      }
      out_.push_back(static_cast<std::uint8_t>(length));
      out_.push_back(static_cast<std::uint8_t>(length >> 8u));
      out_.push_back(static_cast<std::uint8_t>(~length));
      out_.push_back(static_cast<std::uint8_t>(~length >> 8u));
      out_.insert(out_.end(), data.begin() + static_cast<std::ptrdiff_t>(offset),
                  data.begin() + static_cast<std::ptrdiff_t>(offset + length));
      offset += length;
    } while (offset < data.size());
  }

private:
  void put(std::uint32_t bit) {
    pending_ = static_cast<std::uint8_t>(pending_ | (bit << used_));
    if (++used_ == 8) {
      out_.push_back(pending_);
      pending_ = 0;
      used_ = 0;
    }
  }

  std::vector<std::uint8_t>& out_;
  std::uint8_t pending_ = 0;
  int used_ = 0;
};

/// A gzip member that decodes to \p head, then \p spaces space characters, then \p tail. The
/// spaces are one fixed-Huffman block of back references, so a megabyte of them encodes in a few
/// kilobytes.
inline std::vector<std::uint8_t> GzipWithSpaceRun(std::string_view head, std::size_t spaces,
                                                  std::string_view tail) {
  std::vector<std::uint8_t> result = {0x1f, 0x8b, 0x08, 0, 0, 0, 0, 0, 0, 0xff};
  DeflateBitWriterForTest writer(result);
  writer.stored(head, /*final=*/false);
  if (spaces > 0) {
    writer.field(0u, 1);
    writer.field(1u, 2);
    constexpr std::size_t kLongestMatch = 258;
    const std::size_t literals = 1u + (spaces - 1u) % kLongestMatch;
    for (std::size_t literal = 0; literal < literals; ++literal) {
      writer.code(0x30u + ' ', 8);
    }
    for (std::size_t match = 0; match < (spaces - literals) / kLongestMatch; ++match) {
      writer.code(0xc5u, 8);  // Length 258.
      writer.code(0u, 5);     // Distance 1.
    }
    writer.code(0u, 7);  // End of block.
  }
  writer.stored(tail, /*final=*/true);

  std::uint32_t crc = 0xffffffffu;
  const auto addByte = [&crc](std::uint8_t value) {
    crc ^= value;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1u) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
  };
  std::ranges::for_each(head, addByte);
  for (std::size_t space = 0; space < spaces; ++space) {
    addByte(' ');
  }
  std::ranges::for_each(tail, addByte);
  const std::size_t decodedSize = head.size() + spaces + tail.size();
  for (const std::uint32_t trailer : {~crc, static_cast<std::uint32_t>(decodedSize)}) {
    for (unsigned shift = 0; shift < 32u; shift += 8u) {
      result.push_back(static_cast<std::uint8_t>(trailer >> shift));
    }
  }
  return result;
}

}  // namespace donner::svg::tests
