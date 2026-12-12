#include "donner/base/fonts/WoffParser.h"

#include <algorithm>
#include <cstddef>
#include <limits>

#include "donner/base/encoding/Decompress.h"

namespace donner::fonts {
namespace {

constexpr size_t kWoffHeaderSize = 44;
constexpr size_t kWoffTableDirectoryEntrySize = 20;
constexpr size_t kSfntHeaderSize = 12;
constexpr size_t kSfntTableDirectoryEntrySize = 16;
constexpr size_t kMaxWoffTables = 4096;

uint32_t ReadBE32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint16_t ReadBE16(const uint8_t* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

/**
 * Converts a UTF-16BE string to UTF-8.
 *
 * Used for 'name' table records on Windows/Unicode platforms.
 *
 * @param utf16be The UTF-16BE encoded string as a byte span.
 * @return        The UTF-8 encoded string.
 */
std::string Utf16BeToUtf8(std::span<const uint8_t> utf16be) {
  std::string out;
  out.reserve(utf16be.size());  // worst-case 1 UTF-8 byte per 16-bit code unit
  for (size_t i = 0; i + 1 < utf16be.size(); i += 2) {
    uint16_t code = ReadBE16(utf16be.data() + i);
    if (code < 0x80) {
      out.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (code >> 6)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xE0 | (code >> 12)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
  }
  return out;
}

/**
 * Attempts to extract the font family name from a NAME table.
 *
 * @param nameTable Raw 'name' table bytes.
 * @return UTF-8 family name, or \c std::nullopt if not found/decodable.
 */
std::optional<std::string> ParseNameTable(std::span<const uint8_t> nameTable) {
  // The table header is 6 bytes: format, count, stringOffset.
  if (nameTable.size() < 6) {
    return std::nullopt;
  }
  const uint16_t count = ReadBE16(nameTable.data() + 2);
  const uint16_t stringOffset = ReadBE16(nameTable.data() + 4);

  // Each NameRecord is 12 bytes.
  const size_t recordsSize = static_cast<size_t>(count) * 12;
  if (6 + recordsSize > nameTable.size()) {
    return std::nullopt;
  }

  auto pickRecord = [&](uint16_t wantedNameId) -> const uint8_t* {
    const uint8_t* rec = nameTable.data() + 6;
    for (uint16_t i = 0; i < count; ++i, rec += 12) {
      const uint16_t platform = ReadBE16(rec + 0);
      const uint16_t encoding = ReadBE16(rec + 2);
      /*const uint16_t language =*/(void)ReadBE16(rec + 4);
      const uint16_t nameId = ReadBE16(rec + 6);
      if (nameId != wantedNameId) {
        continue;
      }
      // Prefer Windows Unicode (platform 3, encoding 1 or 10).
      if (platform == 3 && (encoding == 1 || encoding == 10)) {
        return rec;
      }
    }
    // Fallback: return the first record with the requested name-id.
    rec = nameTable.data() + 6;
    for (uint16_t i = 0; i < count; ++i, rec += 12) {
      if (ReadBE16(rec + 6) == wantedNameId) {
        return rec;
      }
    }
    return nullptr;
  };

  const uint8_t* record = pickRecord(/*Font Family =*/1);
  if (!record) {
    // Try Typographic Family (name-id 16) as a last resort.
    record = pickRecord(/*Typographic Family =*/16);
    if (!record) {
      return std::nullopt;
    }
  }

  const uint16_t length = ReadBE16(record + 8);
  const uint16_t offset = ReadBE16(record + 10);

  if (static_cast<std::size_t>(stringOffset) + offset + length > nameTable.size()) {
    return std::nullopt;
  }
  std::span<const uint8_t> raw(nameTable.data() + stringOffset + offset, length);
  const uint16_t platform = ReadBE16(record);
  const uint16_t encoding = ReadBE16(record + 2);

  // Windows-Unicode -> UTF-16BE
  if (platform == 3 && (encoding == 1 || encoding == 10)) {
    if (raw.size() % 2 != 0) {
      return std::nullopt;  // broken UTF-16 length
    }
    return Utf16BeToUtf8(raw);
  }

  // Macintosh Roman -> 8-bit, nearly ASCII; accept as-is.
  if (platform == 1) {
    return std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
  }

  // Unsupported encoding.
  return std::nullopt;
}

struct TableRecord {
  uint32_t tag;
  uint32_t offset;
  uint32_t compLength;
  uint32_t origLength;
  uint32_t checksum;
};

struct WoffHeader {
  uint32_t flavor = 0;
  uint16_t numTables = 0;
};

ParseResult<WoffHeader> ParseWoffHeader(std::span<const uint8_t> bytes,
                                        const WoffParser::Options& options) {
  if (bytes.size() > options.maximumInputSize) {
    return ParseDiagnostic::Error("WOFF input exceeds limit", FileOffset::Offset(0));
  }
  if (bytes.size() < kWoffHeaderSize) {
    return ParseDiagnostic::Error("WOFF data too short", FileOffset::Offset(0));
  }

  const uint8_t* p = bytes.data();
  if (ReadBE32(p) != 0x774F4646) {  // 'wOFF'
    return ParseDiagnostic::Error("Invalid WOFF signature", FileOffset::Offset(0));
  }

  WoffHeader header;
  header.flavor = ReadBE32(p + 4);
  const uint32_t length = ReadBE32(p + 8);
  header.numTables = ReadBE16(p + 12);
  if (header.numTables > std::min(kMaxWoffTables, options.maximumTableCount)) {
    return ParseDiagnostic::Error("WOFF table count exceeds limit", FileOffset::Offset(0));
  }

  const uint32_t totalSfntSize = ReadBE32(p + 16);
  if (totalSfntSize > options.maximumSfntSize) {
    return ParseDiagnostic::Error("WOFF total sfnt size exceeds limit", FileOffset::Offset(0));
  }
  if (length != bytes.size()) {
    return ParseDiagnostic::Error("WOFF length mismatch", FileOffset::Offset(0));
  }
  if (kWoffHeaderSize + static_cast<std::size_t>(header.numTables) * kWoffTableDirectoryEntrySize >
      bytes.size()) {
    return ParseDiagnostic::Error("Truncated WOFF table directory", FileOffset::Offset(0));
  }
  return header;
}

std::optional<ParseDiagnostic> ValidateTableRecord(const TableRecord& rec, size_t inputSize,
                                                   const WoffParser::Options& options,
                                                   size_t* reconstructedSize) {
  if (rec.offset > inputSize || rec.compLength > inputSize - rec.offset) {
    return ParseDiagnostic::Error("Table outside of data", FileOffset::Offset(0));
  }
  if (rec.compLength > rec.origLength) {
    return ParseDiagnostic::Error("Compressed table larger than original size",
                                  FileOffset::Offset(0));
  }
  if (rec.origLength > options.maximumTableSize ||
      static_cast<size_t>(rec.origLength) > std::numeric_limits<size_t>::max() - 3) {
    return ParseDiagnostic::Error("Table size is too large", FileOffset::Offset(0));
  }
  const size_t paddedLength = (static_cast<size_t>(rec.origLength) + 3) & ~size_t{3};
  if (paddedLength > options.maximumSfntSize - *reconstructedSize) {
    return ParseDiagnostic::Error("WOFF total sfnt size exceeds limit", FileOffset::Offset(0));
  }
  *reconstructedSize += paddedLength;
  return std::nullopt;
}

ParseResult<std::vector<TableRecord>> ParseTableDirectory(std::span<const uint8_t> bytes,
                                                          uint16_t numTables,
                                                          const WoffParser::Options& options) {
  size_t reconstructedSize =
      kSfntHeaderSize + static_cast<size_t>(numTables) * kSfntTableDirectoryEntrySize;
  if (reconstructedSize > options.maximumSfntSize) {
    return ParseDiagnostic::Error("WOFF total sfnt size exceeds limit", FileOffset::Offset(0));
  }

  std::vector<TableRecord> records;
  records.reserve(numTables);
  const uint8_t* dir = bytes.data() + kWoffHeaderSize;
  for (uint16_t i = 0; i < numTables; ++i, dir += kWoffTableDirectoryEntrySize) {
    const TableRecord rec{
        .tag = ReadBE32(dir),
        .offset = ReadBE32(dir + 4),
        .compLength = ReadBE32(dir + 8),
        .origLength = ReadBE32(dir + 12),
        .checksum = ReadBE32(dir + 16),
    };
    if (auto err = ValidateTableRecord(rec, bytes.size(), options, &reconstructedSize)) {
      return std::move(*err);
    }
    records.push_back(rec);
  }
  return records;
}

ParseResult<std::vector<uint8_t>> DecodeWoffTable(std::span<const uint8_t> bytes,
                                                  const TableRecord& rec) {
  const uint8_t* src = bytes.data() + rec.offset;
  if (rec.compLength == rec.origLength) {
    return std::vector<uint8_t>(src, src + rec.origLength);
  }
  // TODO(jwm): The error should be annotated with the table tag.
  return Decompress::Zlib(std::string_view(reinterpret_cast<const char*>(src), rec.compLength),
                          rec.origLength);
}

}  // namespace

ParseResult<WoffFont> WoffParser::Parse(std::span<const uint8_t> bytes) {
  return Parse(bytes, Options{});
}

ParseResult<WoffFont> WoffParser::Parse(std::span<const uint8_t> bytes, const Options& options) {
  auto maybeHeader = ParseWoffHeader(bytes, options);
  if (maybeHeader.hasError()) {
    return std::move(maybeHeader.error());
  }
  const WoffHeader header = maybeHeader.result();

  auto maybeRecords = ParseTableDirectory(bytes, header.numTables, options);
  if (maybeRecords.hasError()) {
    return std::move(maybeRecords.error());
  }

  WoffFont font;
  font.flavor = header.flavor;
  font.tables.reserve(header.numTables);
  for (const auto& rec : maybeRecords.result()) {
    auto maybeTable = DecodeWoffTable(bytes, rec);
    if (maybeTable.hasError()) {
      return std::move(maybeTable.error());
    }
    font.tables.push_back({rec.tag, std::move(maybeTable.result())});
  }

  // Extract family name from the 'name' table if available.
  constexpr uint32_t kNameTag = 0x6E616D65;  // 'name'
  for (const auto& t : font.tables) {
    if (t.tag == kNameTag) {
      font.familyName = ParseNameTable(t.data);
      break;
    }
  }

  return font;
}

}  // namespace donner::fonts
