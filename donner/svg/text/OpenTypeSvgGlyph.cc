#include "donner/svg/text/OpenTypeSvgGlyph.h"

#include <algorithm>
#include <limits>
#include <span>
#include <string_view>
#include <utility>

#include "donner/base/encoding/Decompress.h"

namespace donner::svg {
namespace {

class BigEndianReader {
public:
  explicit BigEndianReader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

  [[nodiscard]] std::optional<std::uint16_t> u16(std::size_t offset) const {
    if (offset > bytes_.size() || bytes_.size() - offset < 2) {
      return std::nullopt;
    }
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes_[offset]) << 8) |
                                      bytes_[offset + 1]);
  }

  [[nodiscard]] std::optional<std::uint32_t> u32(std::size_t offset) const {
    const std::optional<std::uint16_t> high = u16(offset);
    const std::optional<std::uint16_t> low = u16(offset + 2);
    if (!high || !low) {
      return std::nullopt;
    }
    return (static_cast<std::uint32_t>(*high) << 16) | *low;
  }

private:
  std::span<const std::uint8_t> bytes_;
};

bool IsGzip(std::span<const std::uint8_t> bytes) {
  return bytes.size() >= 3 && bytes[0] == 0x1f && bytes[1] == 0x8b && bytes[2] == 0x08;
}

struct SvgDocumentRecord {
  std::uint16_t start = 0;
  std::uint16_t end = 0;
  std::uint32_t offset = 0;
  std::uint32_t length = 0;
};

struct SvgTableIndex {
  std::span<const std::uint8_t> table;
  std::uint16_t unitsPerEm = 0;
  std::uint32_t listOffset = 0;
  std::uint16_t entryCount = 0;
};

std::optional<std::uint16_t> UnitsPerEm(const FontManager& fontManager, FontHandle font) {
  const std::optional<std::span<const std::uint8_t>> head = fontManager.sfntTable(font, "head");
  if (!head || head->size() < 20) {
    return std::nullopt;
  }
  const std::optional<std::uint16_t> units = BigEndianReader(*head).u16(18);
  if (!units || *units < 16 || *units > 16384) {
    return std::nullopt;
  }
  return units;
}

bool ValidSvgTableHeader(const std::optional<std::uint16_t>& version,
                         const std::optional<std::uint32_t>& listOffset,
                         const std::optional<std::uint32_t>& reserved, std::size_t tableSize) {
  return version == 0 && listOffset && *listOffset != 0 && reserved == 0 &&
         *listOffset <= tableSize && tableSize - *listOffset >= 2;
}

bool SvgDocumentRecordsFit(const std::optional<std::uint16_t>& entryCount,
                           std::size_t recordsOffset, std::size_t tableSize) {
  constexpr std::size_t kRecordSize = 12;
  return entryCount && *entryCount != 0 && recordsOffset <= tableSize &&
         *entryCount <= (tableSize - recordsOffset) / kRecordSize;
}

std::optional<SvgTableIndex> ReadSvgTableIndex(const FontManager& fontManager, FontHandle font) {
  const std::optional<std::uint16_t> unitsPerEm = UnitsPerEm(fontManager, font);
  const std::optional<std::span<const std::uint8_t>> table = fontManager.sfntTable(font, "SVG ");
  if (!unitsPerEm || !table || table->size() < 12) {
    return std::nullopt;
  }
  const BigEndianReader reader(*table);
  const std::optional<std::uint16_t> version = reader.u16(0);
  const std::optional<std::uint32_t> listOffset = reader.u32(2);
  const std::optional<std::uint32_t> reserved = reader.u32(6);
  if (!ValidSvgTableHeader(version, listOffset, reserved, table->size())) {
    return std::nullopt;
  }
  const std::optional<std::uint16_t> entryCount = reader.u16(*listOffset);
  const std::size_t recordsOffset = static_cast<std::size_t>(*listOffset) + 2;
  if (!SvgDocumentRecordsFit(entryCount, recordsOffset, table->size())) {
    return std::nullopt;
  }
  return SvgTableIndex{*table, *unitsPerEm, *listOffset, *entryCount};
}

bool ValidSvgDocumentRange(const std::optional<std::uint32_t>& relativeOffset,
                           const std::optional<std::uint32_t>& length, std::size_t listOffset,
                           std::size_t tableSize) {
  return relativeOffset && length && *relativeOffset != 0 && *length != 0 &&
         listOffset <= tableSize && *relativeOffset <= tableSize - listOffset &&
         *length <= tableSize - listOffset - *relativeOffset;
}

/// Reads the record at \p recordIndex. A record whose glyph range is inverted or whose document
/// lies outside the table is malformed.
std::optional<SvgDocumentRecord> ReadSvgDocumentRecord(const SvgTableIndex& index,
                                                       std::size_t recordIndex) {
  constexpr std::size_t kRecordSize = 12;
  const std::size_t record =
      static_cast<std::size_t>(index.listOffset) + 2 + recordIndex * kRecordSize;
  const BigEndianReader reader(index.table);
  const std::optional<std::uint16_t> start = reader.u16(record);
  const std::optional<std::uint16_t> end = reader.u16(record + 2);
  const std::optional<std::uint32_t> relativeOffset = reader.u32(record + 4);
  const std::optional<std::uint32_t> length = reader.u32(record + 8);
  if (!start || !end || *start > *end ||
      !ValidSvgDocumentRange(relativeOffset, length, index.listOffset, index.table.size())) {
    return std::nullopt;
  }
  return SvgDocumentRecord{*start, *end, index.listOffset + *relativeOffset, *length};
}

/// Binary search of the records, which OpenType requires sorted by glyph and non-overlapping.
/// Only the records visited are read and validated; a malformed visited record ends the search.
std::optional<SvgDocumentRecord> FindSvgDocumentRecord(const SvgTableIndex& index,
                                                       std::uint16_t glyph,
                                                       OpenTypeSvgGlyphLookupStats* stats) {
  std::size_t low = 0;
  std::size_t high = index.entryCount;
  while (low < high) {
    const std::size_t middle = low + (high - low) / 2;
    if (stats != nullptr) {
      ++stats->recordsRead;
    }
    const std::optional<SvgDocumentRecord> record = ReadSvgDocumentRecord(index, middle);
    if (!record) {
      return std::nullopt;
    }
    if (glyph < record->start) {
      high = middle;
    } else if (glyph > record->end) {
      low = middle + 1;
    } else {
      return record;
    }
  }
  return std::nullopt;
}

std::optional<std::vector<std::uint8_t>> DecodeDocumentBytes(std::span<const std::uint8_t> encoded,
                                                             bool gzipEncoded,
                                                             std::size_t maximumBytes) {
  if (!gzipEncoded) {
    return std::vector<std::uint8_t>(encoded.begin(), encoded.end());
  }
  const std::string_view compressed(reinterpret_cast<const char*>(encoded.data()), encoded.size());
  auto result = Decompress::Gzip(compressed, maximumBytes);
  if (result.hasError() || IsGzip(result.result())) {
    return std::nullopt;
  }
  return std::move(result.result());
}

}  // namespace

std::optional<OpenTypeSvgGlyphMetrics> QueryOpenTypeSvgGlyph(const FontManager& fontManager,
                                                             FontHandle font, int glyphIndex,
                                                             OpenTypeSvgGlyphLookupStats* stats) {
  if (!font || !fontManager.isTrustedFont(font) || glyphIndex < 0 ||
      glyphIndex > std::numeric_limits<std::uint16_t>::max()) {
    return std::nullopt;
  }
  const std::optional<SvgTableIndex> index = ReadSvgTableIndex(fontManager, font);
  if (!index) {
    return std::nullopt;
  }
  const std::optional<SvgDocumentRecord> record =
      FindSvgDocumentRecord(*index, static_cast<std::uint16_t>(glyphIndex), stats);
  if (!record) {
    return std::nullopt;
  }
  const auto document = index->table.subspan(record->offset, record->length);
  return OpenTypeSvgGlyphMetrics{
      .font = font,
      .glyphIndex = glyphIndex,
      .unitsPerEm = index->unitsPerEm,
      .documentOffset = record->offset,
      .encodedLength = record->length,
      .gzipEncoded = IsGzip(document),
  };
}

std::optional<OpenTypeSvgGlyphDocument> DecodeOpenTypeSvgGlyph(
    const FontManager& fontManager, const OpenTypeSvgGlyphMetrics& admitted,
    std::size_t maximumBytes) {
  const std::optional<OpenTypeSvgGlyphMetrics> current =
      QueryOpenTypeSvgGlyph(fontManager, admitted.font, admitted.glyphIndex);
  if (maximumBytes == 0 || admitted.encodedLength > maximumBytes || !current ||
      *current != admitted) {
    return std::nullopt;
  }
  const auto table = fontManager.sfntTable(admitted.font, "SVG ");
  if (!table || admitted.documentOffset > table->size() ||
      admitted.encodedLength > table->size() - admitted.documentOffset) {
    return std::nullopt;
  }
  const std::span<const std::uint8_t> encoded =
      table->subspan(admitted.documentOffset, admitted.encodedLength);
  std::optional<std::vector<std::uint8_t>> decoded =
      DecodeDocumentBytes(encoded, admitted.gzipEncoded, maximumBytes);
  if (!decoded || decoded->empty() || decoded->size() > maximumBytes) {
    return std::nullopt;
  }
  return OpenTypeSvgGlyphDocument{
      .bytes = std::move(*decoded),
      .unitsPerEm = admitted.unitsPerEm,
      .glyphIndex = admitted.glyphIndex,
  };
}

namespace {

// Written during static initialization and by tests; read afterwards.
OpenTypeSvgGlyphResolverFn gResolver = nullptr;

}  // namespace

OpenTypeSvgGlyphResolverFn SetDefaultOpenTypeSvgGlyphResolver(OpenTypeSvgGlyphResolverFn resolver) {
  return std::exchange(gResolver, resolver);
}

const OpenTypeSvgGlyphResolution* OpenTypeSvgGlyphSelector::select(Registry& registry,
                                                                   const FontManager& fontManager,
                                                                   FontHandle font,
                                                                   int glyphIndex) {
  if (gResolver == nullptr || !font || glyphIndex < 0 || !fontHasDocuments(fontManager, font)) {
    return nullptr;
  }
  const std::uint64_t key =
      (static_cast<std::uint64_t>(static_cast<std::uint32_t>(font.entity())) << 32u) |
      static_cast<std::uint32_t>(glyphIndex);
  const auto [entry, inserted] = seen_.try_emplace(key);
  if (inserted) {
    order_.emplace_back(font, glyphIndex);
    entry->second = resolveWithinAllowance(registry, fontManager, font, glyphIndex);
  }
  return entry->second ? &*entry->second : nullptr;
}

bool OpenTypeSvgGlyphSelector::fontHasDocuments(const FontManager& fontManager, FontHandle font) {
  if (font != tableFont_) {
    tableFont_ = font;
    tableFontHasDocuments_ =
        fontManager.isTrustedFont(font) && fontManager.sfntTable(font, "SVG ").has_value();
  }
  return tableFontHasDocuments_;
}

std::optional<OpenTypeSvgGlyphResolution> OpenTypeSvgGlyphSelector::resolveWithinAllowance(
    Registry& registry, const FontManager& fontManager, FontHandle font, int glyphIndex) {
  const std::optional<OpenTypeSvgGlyphMetrics> metrics =
      QueryOpenTypeSvgGlyph(fontManager, font, glyphIndex);
  if (!metrics || distinctLeft_ == 0 || metrics->encodedLength > workBytesLeft_) {
    return std::nullopt;
  }
  --distinctLeft_;
  OpenTypeSvgGlyphResolution resolution = gResolver(registry, fontManager, *metrics);
  workBytesLeft_ -= std::min(workBytesLeft_, resolution.workBytes);
  if (!resolution.eligible || resolution.unitsPerEm == 0) {
    return std::nullopt;
  }
  return resolution;
}

}  // namespace donner::svg
