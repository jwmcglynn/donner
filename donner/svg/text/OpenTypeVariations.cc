#include "donner/svg/text/OpenTypeVariations.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/Vector2.h"
#include "donner/base/fonts/SfntUtils.h"

namespace donner::svg {
namespace {

template <typename... Values>
bool AnyTrue(Values... values) {
  return (... || static_cast<bool>(values));
}

class Reader {
public:
  explicit Reader(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  std::optional<uint8_t> u8(std::size_t offset) const {
    return offset < bytes_.size() ? std::optional(bytes_[offset]) : std::nullopt;
  }
  std::optional<int8_t> i8(std::size_t offset) const {
    const auto value = u8(offset);
    return value ? std::optional(static_cast<int8_t>(*value)) : std::nullopt;
  }
  std::optional<uint16_t> u16(std::size_t offset) const {
    if (offset > bytes_.size() || bytes_.size() - offset < 2) {
      return std::nullopt;
    }
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes_[offset]) << 8) | bytes_[offset + 1]);
  }
  std::optional<int16_t> i16(std::size_t offset) const {
    const auto value = u16(offset);
    return value ? std::optional(static_cast<int16_t>(*value)) : std::nullopt;
  }
  std::optional<uint32_t> u32(std::size_t offset) const {
    if (offset > bytes_.size() || bytes_.size() - offset < 4) {
      return std::nullopt;
    }
    return (static_cast<uint32_t>(bytes_[offset]) << 24) |
           (static_cast<uint32_t>(bytes_[offset + 1]) << 16) |
           (static_cast<uint32_t>(bytes_[offset + 2]) << 8) | bytes_[offset + 3];
  }
  std::optional<int32_t> i32(std::size_t offset) const {
    const auto value = u32(offset);
    return value ? std::optional(static_cast<int32_t>(*value)) : std::nullopt;
  }
  std::optional<double> f2dot14(std::size_t offset) const {
    const auto value = i16(offset);
    return value ? std::optional(static_cast<double>(*value) / 16384.0) : std::nullopt;
  }
  std::optional<double> fixed(std::size_t offset) const {
    const auto value = i32(offset);
    return value ? std::optional(static_cast<double>(*value) / 65536.0) : std::nullopt;
  }
  std::optional<std::span<const uint8_t>> span(std::size_t offset, std::size_t length) const {
    return offset <= bytes_.size() && length <= bytes_.size() - offset
               ? std::optional(bytes_.subspan(offset, length))
               : std::nullopt;
  }
  std::size_t size() const { return bytes_.size(); }

private:
  std::span<const uint8_t> bytes_;
};

struct VariationInstance {
  static constexpr std::size_t kMaximumAxes = FontVariationSettings::kMaximumAxes;
  std::vector<int32_t> fixed;
  std::vector<double> normalized;
};

std::optional<int32_t> ToFixed16(double value) {
  const double scaled = std::floor(value * 65536.0 + 0.5);
  if (!std::isfinite(scaled) || scaled < std::numeric_limits<int32_t>::min() ||
      scaled > std::numeric_limits<int32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<int32_t>(scaled);
}

int32_t NormalizeAxisFixed(int32_t value, int32_t minimum, int32_t defaultValue, int32_t maximum) {
  value = std::clamp(value, minimum, maximum);
  if (value < defaultValue && defaultValue > minimum) {
    const int64_t delta = static_cast<int64_t>(defaultValue) - value;
    const int64_t range = static_cast<int64_t>(defaultValue) - minimum;
    return static_cast<int32_t>(-((delta << 16) / range));
  }
  if (value > defaultValue && maximum > defaultValue) {
    const int64_t delta = static_cast<int64_t>(value) - defaultValue;
    const int64_t range = static_cast<int64_t>(maximum) - defaultValue;
    return static_cast<int32_t>((delta << 16) / range);
  }
  return 0;
}

std::optional<std::vector<std::pair<int32_t, int32_t>>> ReadAvarMappings(const Reader& avar,
                                                                         std::size_t& cursor,
                                                                         uint16_t count) {
  std::vector<std::pair<int32_t, int32_t>> mappings;
  mappings.reserve(count);
  for (uint16_t index = 0; index < count; ++index) {
    const auto from = avar.i16(cursor);
    const auto to = avar.i16(cursor + 2);
    cursor += 4;
    if (!from || !to) {
      return std::nullopt;
    }
    const int32_t fromFixed = static_cast<int32_t>(*from) * 4;
    const int32_t toFixed = static_cast<int32_t>(*to) * 4;
    if (!mappings.empty() &&
        AnyTrue(fromFixed <= mappings.back().first, toFixed < mappings.back().second)) {
      return std::nullopt;
    }
    mappings.emplace_back(fromFixed, toFixed);
  }
  return mappings;
}

std::optional<int32_t> MapAvarAxis(const Reader& avar, std::size_t& cursor, int32_t coordinate) {
  const auto count = avar.u16(cursor);
  const bool missingHeader = !count || cursor > avar.size() || avar.size() - cursor < 2;
  if (missingHeader) {
    return std::nullopt;
  }
  if (*count == 0) {
    cursor += 2;
    return coordinate;
  }
  if (AnyTrue(*count < 3, *count > 64,
              static_cast<std::size_t>(*count) * 4 > avar.size() - cursor - 2)) {
    return std::nullopt;
  }
  cursor += 2;
  const auto mappings = ReadAvarMappings(avar, cursor, *count);
  if (!mappings) {
    return std::nullopt;
  }
  if (AnyTrue(mappings->front() != std::pair{-65536, -65536},
              mappings->back() != std::pair{65536, 65536},
              std::find(mappings->begin(), mappings->end(), std::pair{0, 0}) == mappings->end())) {
    return std::nullopt;
  }
  const auto upper =
      std::upper_bound(mappings->begin(), mappings->end(), coordinate,
                       [](double value, const auto& mapping) { return value < mapping.first; });
  if (upper == mappings->begin()) {
    return upper->second;
  }
  if (upper == mappings->end()) {
    return mappings->back().second;
  }
  const auto lower = std::prev(upper);
  const int64_t ratio =
      (static_cast<int64_t>(coordinate - lower->first) << 16) / (upper->first - lower->first);
  return lower->second + static_cast<int32_t>((ratio * (upper->second - lower->second)) >> 16);
}

bool ApplyAvar(std::span<const uint8_t> table, VariationInstance& instance) {
  Reader avar(table);
  const auto major = avar.u16(0);
  const auto axisCount = avar.u16(6);
  if (AnyTrue(!major, major && *major != 1, !axisCount,
              axisCount && *axisCount != instance.fixed.size())) {
    return false;
  }
  std::size_t cursor = 8;
  std::vector<int32_t> mapped;
  mapped.reserve(instance.fixed.size());
  for (int32_t coordinate : instance.fixed) {
    const auto value = MapAvarAxis(avar, cursor, coordinate);
    if (!value) {
      return false;
    }
    mapped.push_back(*value);
  }
  instance.fixed = std::move(mapped);
  return true;
}

void FinalizeNormalizedCoordinates(VariationInstance& instance) {
  instance.normalized.reserve(instance.fixed.size());
  for (int32_t coordinate : instance.fixed) {
    const int64_t fixed14 = static_cast<int64_t>(std::floor((coordinate + 2) / 4.0));
    instance.normalized.push_back(static_cast<double>(std::clamp<int64_t>(fixed14, -16384, 16384)) /
                                  16384.0);
  }
}

struct VariationAxis {
  uint32_t tag = 0;
  int32_t minimum = 0;
  int32_t defaultValue = 0;
  int32_t maximum = 0;
};

std::optional<VariationAxis> ReadVariationAxis(const Reader& fvar, std::size_t record) {
  const auto tag = fvar.u32(record);
  const auto minimum = fvar.i32(record + 4);
  const auto defaultValue = fvar.i32(record + 8);
  const auto maximum = fvar.i32(record + 12);
  if (AnyTrue(!tag, !minimum, !defaultValue, !maximum)) {
    return std::nullopt;
  }
  if (AnyTrue(*minimum > *defaultValue, *defaultValue > *maximum)) {
    return std::nullopt;
  }
  return VariationAxis{*tag, *minimum, *defaultValue, *maximum};
}

/// Reads the face's axes, or nullopt when it has none or its `fvar` table is unsupported.
std::optional<std::vector<VariationAxis>> ReadVariationAxes(const FontManager& manager,
                                                            FontHandle font) {
  const auto fvarTable = manager.sfntTable(font, "fvar");
  if (AnyTrue(!font, !manager.isValidatedFont(font), !fvarTable)) {
    return std::nullopt;
  }
  Reader fvar(*fvarTable);
  const auto major = fvar.u16(0);
  const auto axesOffset = fvar.u16(4);
  const auto axisCount = fvar.u16(8);
  const auto axisSize = fvar.u16(10);
  if (AnyTrue(!major, !axesOffset, !axisCount, !axisSize)) {
    return std::nullopt;
  }
  if (AnyTrue(*major != 1, *axisCount == 0, *axisCount > VariationInstance::kMaximumAxes,
              *axisSize<20, *axesOffset> fvar.size())) {
    return std::nullopt;
  }
  if (static_cast<std::size_t>(*axisCount) * *axisSize > fvar.size() - *axesOffset) {
    return std::nullopt;
  }
  std::vector<VariationAxis> axes;
  axes.reserve(*axisCount);
  for (uint16_t index = 0; index < *axisCount; ++index) {
    const auto axis =
        ReadVariationAxis(fvar, *axesOffset + static_cast<std::size_t>(index) * *axisSize);
    if (!axis) {
      return std::nullopt;
    }
    axes.push_back(*axis);
  }
  return axes;
}

/// The requested coordinate limited to the face's declared range and then to the axis range, or the
/// default when none was requested.
std::optional<int32_t> RequestedFixedCoordinate(const FontVariationSettings& settings,
                                                const DeclaredAxisRanges& declared,
                                                const VariationAxis& axis) {
  const FontVariationAxis* requested = settings.find(axis.tag);
  return requested ? ToFixed16(std::clamp(declared.resolve(*requested), axis.minimum / 65536.0,
                                          axis.maximum / 65536.0))
                   : std::optional(axis.defaultValue);
}

std::optional<VariationInstance> ReadVariationInstance(const FontManager& manager, FontHandle font,
                                                       const FontVariationSettings& settings) {
  const auto axes = ReadVariationAxes(manager, font);
  if (!axes) {
    return std::nullopt;
  }
  const DeclaredAxisRanges declared = manager.declaredAxisRanges(font);
  VariationInstance instance;
  instance.fixed.reserve(axes->size());
  for (const VariationAxis& axis : *axes) {
    const auto requested = RequestedFixedCoordinate(settings, declared, axis);
    if (!requested) {
      return std::nullopt;
    }
    instance.fixed.push_back(
        NormalizeAxisFixed(*requested, axis.minimum, axis.defaultValue, axis.maximum));
  }
  if (const auto avar = manager.sfntTable(font, "avar")) {
    VariationInstance mapped = instance;
    if (ApplyAvar(*avar, mapped)) {
      instance = std::move(mapped);
    }
  }
  FinalizeNormalizedCoordinates(instance);
  return instance;
}

double AxisScalar(double coordinate, double start, double peak, double end) {
  // OpenType ignores an axis whose region is out of order or crosses zero.
  const bool invalid = start > peak || peak > end || (start < 0.0 && end > 0.0);
  if (AnyTrue(peak == 0.0, coordinate == peak, invalid)) {
    return 1.0;
  }
  if (AnyTrue(coordinate<start, coordinate> end)) {
    return 0.0;
  }
  return coordinate < peak ? (coordinate - start) / (peak - start)
                           : (end - coordinate) / (end - peak);
}

std::optional<double> RegionScalar(const Reader& regions, std::size_t offset,
                                   const VariationInstance& instance) {
  double scalar = 1.0;
  for (std::size_t axis = 0; axis < instance.normalized.size(); ++axis) {
    const auto start = regions.f2dot14(offset + axis * 6);
    const auto peak = regions.f2dot14(offset + axis * 6 + 2);
    const auto end = regions.f2dot14(offset + axis * 6 + 4);
    if (!start || !peak || !end) {
      return std::nullopt;
    }
    scalar *= AxisScalar(instance.normalized[axis], *start, *peak, *end);
  }
  return scalar;
}

struct DeltaSetIndex {
  uint32_t outer = 0;
  uint32_t inner = 0;
};

struct DeltaSetIndexMapHeader {
  uint32_t count = 0;
  uint8_t entryFormat = 0;
  std::size_t headerSize = 0;
  std::size_t entrySize = 0;
};

std::optional<std::size_t> AddOffset(std::size_t base, std::size_t offset) {
  return offset <= std::numeric_limits<std::size_t>::max() - base ? std::optional(base + offset)
                                                                  : std::nullopt;
}

std::optional<DeltaSetIndexMapHeader> ReadDeltaSetIndexMapHeader(const Reader& hvar,
                                                                 std::size_t mapOffset) {
  const auto format = hvar.u8(mapOffset);
  const auto entryFormat = hvar.u8(mapOffset + 1);
  if (AnyTrue(!format, !entryFormat)) {
    return std::nullopt;
  }
  std::optional<uint32_t> count;
  std::size_t headerSize = 0;
  if (*format == 0) {
    count = hvar.u16(mapOffset + 2);
    headerSize = 4;
  } else if (*format == 1) {
    count = hvar.u32(mapOffset + 2);
    headerSize = 6;
  }
  if (AnyTrue(!count, (*entryFormat & 0xc0) != 0, count && *count == 0)) {
    return std::nullopt;
  }
  return DeltaSetIndexMapHeader{*count, *entryFormat, headerSize,
                                static_cast<std::size_t>(((*entryFormat & 0x30) >> 4) + 1)};
}

std::optional<uint32_t> ReadPackedDeltaSetIndex(const Reader& hvar, std::size_t entry,
                                                std::size_t size) {
  uint32_t packed = 0;
  for (std::size_t byte = 0; byte < size; ++byte) {
    const auto value = hvar.u8(entry + byte);
    if (!value) {
      return std::nullopt;
    }
    packed = (packed << 8) | *value;
  }
  return packed;
}

std::optional<DeltaSetIndex> ReadDeltaSetIndex(const Reader& hvar, std::size_t mapOffset,
                                               uint32_t glyphIndex) {
  if (mapOffset == 0) {
    return DeltaSetIndex{0, glyphIndex};
  }
  if (!hvar.span(mapOffset, 2)) {
    return std::nullopt;
  }
  const auto header = ReadDeltaSetIndexMapHeader(hvar, mapOffset);
  if (!header) {
    return std::nullopt;
  }
  const uint32_t index = std::min<uint32_t>(glyphIndex, header->count - 1);
  if (index > (std::numeric_limits<std::size_t>::max() - header->headerSize) / header->entrySize) {
    return std::nullopt;
  }
  const auto entry = AddOffset(
      mapOffset, header->headerSize + static_cast<std::size_t>(index) * header->entrySize);
  if (!entry || !hvar.span(*entry, header->entrySize)) {
    return std::nullopt;
  }
  const auto packed = ReadPackedDeltaSetIndex(hvar, *entry, header->entrySize);
  if (!packed) {
    return std::nullopt;
  }
  const uint32_t innerBits = (header->entryFormat & 0x0f) + 1;
  return DeltaSetIndex{*packed >> innerBits, *packed & ((1u << innerBits) - 1u)};
}

std::optional<double> ReadItemDelta(const Reader& reader, std::size_t& cursor, bool longWords,
                                    bool wide) {
  const std::size_t width = longWords ? (wide ? 4u : 2u) : (wide ? 2u : 1u);
  std::optional<double> result;
  if (width == 4) {
    if (const auto value = reader.i32(cursor)) {
      result = *value;
    }
  } else if (width == 2) {
    if (const auto value = reader.i16(cursor)) {
      result = *value;
    }
  } else if (const auto value = reader.i8(cursor)) {
    result = *value;
  }
  if (!result) {
    return std::nullopt;
  }
  cursor += width;
  return result;
}

std::optional<double> AccumulateItemVariationRow(
    const Reader& hvar, std::size_t row, std::size_t wordCount, std::size_t regionIndexCount,
    std::size_t regionIndexes, std::size_t regionList, std::size_t axisCount,
    std::size_t regionCount, const VariationInstance& instance, bool longWords) {
  double result = 0.0;
  std::size_t deltaCursor = row;
  for (std::size_t column = 0; column < regionIndexCount; ++column) {
    const auto regionIndex = hvar.u16(regionIndexes + column * 2);
    const auto delta = ReadItemDelta(hvar, deltaCursor, longWords, column < wordCount);
    if (AnyTrue(!regionIndex, regionIndex && *regionIndex >= regionCount, !delta)) {
      return std::nullopt;
    }
    const auto region = AddOffset(regionList, 4 + *regionIndex * axisCount * 6);
    if (!region) {
      return std::nullopt;
    }
    const auto scalar = RegionScalar(hvar, *region, instance);
    if (!scalar) {
      return std::nullopt;
    }
    result += *scalar * *delta;
  }
  return result;
}

struct ItemVariationDataHeader {
  std::size_t data = 0;
  uint32_t regionListOffset = 0;
  std::size_t wordCount = 0;
  std::size_t regionIndexCount = 0;
  std::size_t rowSize = 0;
  bool longWords = false;
};

struct ItemVariationStoreEntry {
  std::size_t data = 0;
  uint32_t regionListOffset = 0;
};

/// Whether \p index names a row of the store. Every other index, including the reserved
/// 0xFFFF/0xFFFF, means that the item has no variation data. Returns nullopt for a malformed store.
std::optional<bool> HasItemVariationRow(const Reader& table, std::size_t storeOffset,
                                        DeltaSetIndex index) {
  const auto dataCount = table.u16(storeOffset + 6);
  if (!dataCount) {
    return std::nullopt;
  }
  if (index.outer >= *dataCount) {
    return false;
  }
  const auto dataOffset = table.u32(storeOffset + 8 + index.outer * 4);
  if (!dataOffset) {
    return std::nullopt;
  }
  if (*dataOffset == 0) {
    return false;
  }
  const auto itemCount = table.u16(storeOffset + *dataOffset);
  return itemCount ? std::optional(index.inner < *itemCount) : std::nullopt;
}

std::optional<ItemVariationStoreEntry> ResolveItemVariationStoreEntry(const Reader& hvar,
                                                                      std::size_t storeOffset,
                                                                      uint32_t outerIndex) {
  if (!hvar.span(storeOffset, 8)) {
    return std::nullopt;
  }
  const auto format = hvar.u16(storeOffset);
  const auto regionListOffset = hvar.u32(storeOffset + 2);
  const auto dataCount = hvar.u16(storeOffset + 6);
  if (AnyTrue(!format, !regionListOffset, !dataCount)) {
    return std::nullopt;
  }
  if (AnyTrue(*format != 1, outerIndex >= *dataCount)) {
    return std::nullopt;
  }
  const auto dataOffsetLocation = AddOffset(storeOffset, 8 + outerIndex * 4);
  if (!dataOffsetLocation) {
    return std::nullopt;
  }
  const auto dataOffset = hvar.u32(*dataOffsetLocation);
  if (AnyTrue(!dataOffset, dataOffset && *dataOffset == 0)) {
    return std::nullopt;
  }
  const auto data = AddOffset(storeOffset, *dataOffset);
  return data ? std::optional(ItemVariationStoreEntry{*data, *regionListOffset}) : std::nullopt;
}

std::optional<ItemVariationDataHeader> ReadItemVariationDataHeader(const Reader& hvar,
                                                                   std::size_t storeOffset,
                                                                   DeltaSetIndex index) {
  const auto store = ResolveItemVariationStoreEntry(hvar, storeOffset, index.outer);
  if (!store || !hvar.span(store->data, 6)) {
    return std::nullopt;
  }
  const auto itemCount = hvar.u16(store->data);
  const auto wordCountField = hvar.u16(store->data + 2);
  const auto regionIndexCount = hvar.u16(store->data + 4);
  if (AnyTrue(!itemCount, !wordCountField, !regionIndexCount)) {
    return std::nullopt;
  }
  if (AnyTrue(index.inner >= *itemCount, (*wordCountField & 0x7fff) > *regionIndexCount,
              *regionIndexCount > 256)) {
    return std::nullopt;
  }
  const bool longWords = (*wordCountField & 0x8000) != 0;
  const std::size_t wordCount = *wordCountField & 0x7fff;
  const std::size_t wideBytes = longWords ? 4u : 2u;
  const std::size_t narrowBytes = longWords ? 2u : 1u;
  const std::size_t rowSize =
      wordCount * wideBytes +
      (static_cast<std::size_t>(*regionIndexCount) - wordCount) * narrowBytes;
  return ItemVariationDataHeader{
      store->data, store->regionListOffset, wordCount, *regionIndexCount, rowSize, longWords};
}

struct ItemVariationRow {
  std::size_t row = 0;
  std::size_t regionIndexes = 0;
  std::size_t regionList = 0;
  std::size_t axisCount = 0;
  std::size_t regionCount = 0;
};

std::optional<ItemVariationRow> ResolveItemVariationRow(const Reader& hvar, std::size_t storeOffset,
                                                        DeltaSetIndex index,
                                                        const VariationInstance& instance,
                                                        const ItemVariationDataHeader& header) {
  const auto regionIndexes = AddOffset(header.data, 6);
  const auto rows = AddOffset(header.data, 6 + header.regionIndexCount * 2);
  if (!regionIndexes || !rows ||
      (header.rowSize != 0 &&
       index.inner > (std::numeric_limits<std::size_t>::max() - *rows) / header.rowSize)) {
    return std::nullopt;
  }
  const auto regionList = AddOffset(storeOffset, header.regionListOffset);
  if (!regionList) {
    return std::nullopt;
  }
  const auto axisCount = hvar.u16(*regionList);
  const auto regionCount = hvar.u16(*regionList + 2);
  if (AnyTrue(!axisCount, !regionCount)) {
    return std::nullopt;
  }
  if (AnyTrue(*axisCount != instance.normalized.size(), *regionCount >= 0x8000,
              *regionCount > 256)) {
    return std::nullopt;
  }
  return ItemVariationRow{*rows + static_cast<std::size_t>(index.inner) * header.rowSize,
                          *regionIndexes, *regionList, *axisCount, *regionCount};
}

std::optional<double> ReadItemVariationDelta(const Reader& hvar, std::size_t storeOffset,
                                             DeltaSetIndex index,
                                             const VariationInstance& instance) {
  const auto hasRow = HasItemVariationRow(hvar, storeOffset, index);
  if (!hasRow || !*hasRow) {
    return hasRow ? std::optional(0.0) : std::nullopt;
  }
  const auto header = ReadItemVariationDataHeader(hvar, storeOffset, index);
  if (!header) {
    return std::nullopt;
  }
  const auto row = ResolveItemVariationRow(hvar, storeOffset, index, instance, *header);
  if (!row) {
    return std::nullopt;
  }
  return AccumulateItemVariationRow(hvar, row->row, header->wordCount, header->regionIndexCount,
                                    row->regionIndexes, row->regionList, row->axisCount,
                                    row->regionCount, instance, header->longWords);
}

constexpr uint32_t kKernFeatureTag = 0x6b65726eu;
constexpr std::size_t kMaximumGposListEntries = 4096;
constexpr std::size_t kMaximumGposFeatures = 256;
constexpr std::size_t kMaximumGposLookups = 256;
constexpr std::size_t kMaximumPairClasses = 256;

std::optional<std::size_t> CoverageFormatOne(const Reader& table, std::size_t coverage,
                                             uint16_t glyph) {
  const auto count = table.u16(coverage + 2);
  if (!count || *count > kMaximumGposListEntries) {
    return std::nullopt;
  }
  for (std::size_t index = 0; index < *count; ++index) {
    const auto covered = table.u16(coverage + 4 + index * 2);
    if (!covered) {
      return std::nullopt;
    }
    if (*covered == glyph) {
      return index;
    }
  }
  return std::nullopt;
}

std::optional<std::size_t> CoverageFormatTwo(const Reader& table, std::size_t coverage,
                                             uint16_t glyph) {
  const auto count = table.u16(coverage + 2);
  if (!count || *count > kMaximumGposListEntries) {
    return std::nullopt;
  }
  for (std::size_t index = 0; index < *count; ++index) {
    const std::size_t range = coverage + 4 + index * 6;
    const auto first = table.u16(range);
    const auto last = table.u16(range + 2);
    const auto firstIndex = table.u16(range + 4);
    if (AnyTrue(!first, !last, !firstIndex)) {
      return std::nullopt;
    }
    if (glyph >= *first && glyph <= *last) {
      return static_cast<std::size_t>(*firstIndex) + glyph - *first;
    }
  }
  return std::nullopt;
}

std::optional<std::size_t> CoverageIndex(const Reader& table, std::size_t coverage,
                                         uint16_t glyph) {
  const auto format = table.u16(coverage);
  if (format == 1) {
    return CoverageFormatOne(table, coverage, glyph);
  }
  if (format == 2) {
    return CoverageFormatTwo(table, coverage, glyph);
  }
  return std::nullopt;
}

std::optional<uint16_t> ClassFormatOne(const Reader& table, std::size_t classDefinition,
                                       uint16_t glyph) {
  const auto first = table.u16(classDefinition + 2);
  const auto count = table.u16(classDefinition + 4);
  if (AnyTrue(!first, !count, count && *count > kMaximumGposListEntries)) {
    return std::nullopt;
  }
  if (glyph < *first || static_cast<std::size_t>(glyph - *first) >= *count) {
    return 0;
  }
  return table.u16(classDefinition + 6 + static_cast<std::size_t>(glyph - *first) * 2);
}

std::optional<uint16_t> ClassFormatTwo(const Reader& table, std::size_t classDefinition,
                                       uint16_t glyph) {
  const auto count = table.u16(classDefinition + 2);
  if (!count || *count > kMaximumGposListEntries) {
    return std::nullopt;
  }
  for (std::size_t index = 0; index < *count; ++index) {
    const std::size_t range = classDefinition + 4 + index * 6;
    const auto first = table.u16(range);
    const auto last = table.u16(range + 2);
    const auto value = table.u16(range + 4);
    if (AnyTrue(!first, !last, !value)) {
      return std::nullopt;
    }
    if (glyph >= *first && glyph <= *last) {
      return value;
    }
  }
  return 0;
}

std::optional<uint16_t> ClassDefinition(const Reader& table, std::size_t classDefinition,
                                        uint16_t glyph) {
  const auto format = table.u16(classDefinition);
  if (format == 1) {
    return ClassFormatOne(table, classDefinition, glyph);
  }
  if (format == 2) {
    return ClassFormatTwo(table, classDefinition, glyph);
  }
  return std::nullopt;
}

std::optional<std::size_t> ValueRecordSize(uint16_t format) {
  if ((format & ~0x00ffu) != 0) {
    return std::nullopt;
  }
  std::size_t fields = 0;
  for (uint16_t bits = format; bits != 0; bits &= bits - 1) {
    ++fields;
  }
  return fields * 2;
}

std::optional<std::size_t> ValueRecordFieldOffset(uint16_t format, uint16_t field) {
  if ((format & field) == 0) {
    return std::nullopt;
  }
  std::size_t offset = 0;
  for (uint16_t bit = 1; bit < field; bit <<= 1) {
    offset += (format & bit) != 0 ? 2 : 0;
  }
  return offset;
}

struct PairAdvance {
  double base = 0.0;
  std::optional<DeltaSetIndex> variation;
};

/// Reads the first glyph's advance adjustment. Device offsets are relative to \p parentTable: the
/// PairSet table in PairPosFormat1 and the subtable in PairPosFormat2.
std::optional<PairAdvance> ReadPairAdvance(const Reader& gpos, std::size_t parentTable,
                                           std::size_t valueRecord, uint16_t valueFormat) {
  PairAdvance result;
  if (const auto xAdvance = ValueRecordFieldOffset(valueFormat, 0x0004)) {
    const auto value = gpos.i16(valueRecord + *xAdvance);
    if (!value) {
      return std::nullopt;
    }
    result.base = *value;
  }
  if (const auto deviceField = ValueRecordFieldOffset(valueFormat, 0x0040)) {
    const auto deviceOffset = gpos.u16(valueRecord + *deviceField);
    if (!deviceOffset) {
      return std::nullopt;
    }
    if (*deviceOffset != 0) {
      const std::size_t device = parentTable + *deviceOffset;
      const auto outer = gpos.u16(device);
      const auto inner = gpos.u16(device + 2);
      const auto format = gpos.u16(device + 4);
      if (!outer || !inner || format != 0x8000) {
        return std::nullopt;
      }
      result.variation = DeltaSetIndex{*outer, *inner};
    }
  }
  return result;
}

using PairAdvanceMatch = std::optional<PairAdvance>;

std::optional<PairAdvanceMatch> ReadPairPositionFormatOne(const Reader& gpos, std::size_t subtable,
                                                          uint16_t leftGlyph, uint16_t rightGlyph) {
  const auto coverageOffset = gpos.u16(subtable + 2);
  const auto valueFormat1 = gpos.u16(subtable + 4);
  const auto valueFormat2 = gpos.u16(subtable + 6);
  const auto pairSetCount = gpos.u16(subtable + 8);
  if (AnyTrue(!coverageOffset, !valueFormat1, !valueFormat2, !pairSetCount,
              pairSetCount.value_or(kMaximumGposListEntries + 1) > kMaximumGposListEntries,
              (valueFormat1.value_or(0xffff) & ~uint16_t{0x0044}) != 0,
              valueFormat2.value_or(1) != 0)) {
    return std::nullopt;
  }
  const auto valueSize1 = ValueRecordSize(*valueFormat1);
  const auto valueSize2 = ValueRecordSize(*valueFormat2);
  const auto coverage = CoverageIndex(gpos, subtable + *coverageOffset, leftGlyph);
  if (AnyTrue(!valueSize1, !valueSize2, !coverage)) {
    return PairAdvanceMatch{};
  }
  if (*coverage >= *pairSetCount) {
    return std::nullopt;
  }
  const auto pairSetOffset = gpos.u16(subtable + 10 + *coverage * 2);
  if (!pairSetOffset) {
    return std::nullopt;
  }
  const std::size_t pairSet = subtable + *pairSetOffset;
  const auto pairCount = gpos.u16(pairSet);
  const std::size_t recordSize = 2 + *valueSize1 + *valueSize2;
  if (AnyTrue(
          !pairCount, pairCount.value_or(kMaximumGposListEntries + 1) > kMaximumGposListEntries,
          recordSize == 0,
          !gpos.span(pairSet + 2, static_cast<std::size_t>(pairCount.value_or(0)) * recordSize))) {
    return std::nullopt;
  }
  for (std::size_t index = 0; index < *pairCount; ++index) {
    const std::size_t record = pairSet + 2 + index * recordSize;
    const auto second = gpos.u16(record);
    if (!second) {
      return std::nullopt;
    }
    if (*second == rightGlyph) {
      return PairAdvanceMatch{ReadPairAdvance(gpos, pairSet, record + 2, *valueFormat1)};
    }
  }
  return PairAdvanceMatch{};
}

std::optional<PairAdvanceMatch> ReadPairPositionFormatTwo(const Reader& gpos, std::size_t subtable,
                                                          uint16_t leftGlyph, uint16_t rightGlyph) {
  const auto coverageOffset = gpos.u16(subtable + 2);
  const auto valueFormat1 = gpos.u16(subtable + 4);
  const auto valueFormat2 = gpos.u16(subtable + 6);
  const auto classDef1 = gpos.u16(subtable + 8);
  const auto classDef2 = gpos.u16(subtable + 10);
  const auto class1Count = gpos.u16(subtable + 12);
  const auto class2Count = gpos.u16(subtable + 14);
  if (AnyTrue(!coverageOffset, !valueFormat1, !valueFormat2, !classDef1, !classDef2, !class1Count,
              !class2Count, class1Count.value_or(kMaximumPairClasses + 1) > kMaximumPairClasses,
              class2Count.value_or(kMaximumPairClasses + 1) > kMaximumPairClasses,
              (valueFormat1.value_or(0xffff) & ~uint16_t{0x0044}) != 0,
              valueFormat2.value_or(1) != 0)) {
    return std::nullopt;
  }
  if (!CoverageIndex(gpos, subtable + *coverageOffset, leftGlyph)) {
    return PairAdvanceMatch{};
  }
  const auto class1 = ClassDefinition(gpos, subtable + *classDef1, leftGlyph);
  const auto class2 = ClassDefinition(gpos, subtable + *classDef2, rightGlyph);
  const auto valueSize1 = ValueRecordSize(*valueFormat1);
  const auto valueSize2 = ValueRecordSize(*valueFormat2);
  if (AnyTrue(!class1, !class2, !valueSize1, !valueSize2,
              class1.value_or(*class1Count) >= *class1Count,
              class2.value_or(*class2Count) >= *class2Count)) {
    return std::nullopt;
  }
  const std::size_t recordSize = *valueSize1 + *valueSize2;
  const std::size_t recordIndex = static_cast<std::size_t>(*class1) * *class2Count + *class2;
  const std::size_t record = subtable + 16 + recordIndex * recordSize;
  if (AnyTrue(recordSize == 0, !gpos.span(record, recordSize))) {
    return std::nullopt;
  }
  return PairAdvanceMatch{ReadPairAdvance(gpos, subtable, record, *valueFormat1)};
}

struct GposKernLookups {
  std::size_t lookupList = 0;
  std::vector<uint16_t> indices;
};

/// Reads a feature's distinct lookup indices in feature order.
std::optional<std::vector<uint16_t>> ReadFeatureLookups(const Reader& gpos, std::size_t feature,
                                                        std::size_t lookupCount) {
  const auto count = gpos.u16(feature + 2);
  if (!count || *count > kMaximumGposLookups) {
    return std::nullopt;
  }
  std::vector<uint16_t> result;
  std::vector<bool> seen(lookupCount, false);
  for (std::size_t index = 0; index < *count; ++index) {
    const auto lookup = gpos.u16(feature + 4 + index * 2);
    if (!lookup || *lookup >= lookupCount) {
      return std::nullopt;
    }
    if (!seen[*lookup]) {
      seen[*lookup] = true;
      result.push_back(*lookup);
    }
  }
  return result;
}

std::optional<GposKernLookups> ReadGposKernLookups(const Reader& gpos) {
  const auto major = gpos.u16(0);
  const auto featureListOffset = gpos.u16(6);
  const auto lookupListOffset = gpos.u16(8);
  if (AnyTrue(major.value_or(0) != 1, !featureListOffset, !lookupListOffset)) {
    return std::nullopt;
  }
  const std::size_t featureList = *featureListOffset;
  const auto featureCount = gpos.u16(featureList);
  const auto lookupCount = gpos.u16(*lookupListOffset);
  if (AnyTrue(!featureCount, !lookupCount,
              featureCount.value_or(kMaximumGposFeatures + 1) > kMaximumGposFeatures,
              lookupCount.value_or(kMaximumGposLookups + 1) > kMaximumGposLookups)) {
    return std::nullopt;
  }
  std::optional<std::vector<uint16_t>> kernLookups;
  for (std::size_t featureIndex = 0; featureIndex < *featureCount; ++featureIndex) {
    const std::size_t record = featureList + 2 + featureIndex * 6;
    const auto tag = gpos.u32(record);
    const auto featureOffset = gpos.u16(record + 4);
    if (AnyTrue(!tag, !featureOffset)) {
      return std::nullopt;
    }
    if (*tag != kKernFeatureTag) {
      continue;
    }
    auto lookups = ReadFeatureLookups(gpos, featureList + *featureOffset, *lookupCount);
    // Fonts often repeat one feature for each script. Choosing between features that differ would
    // need the run's script, so such a font keeps its default pair adjustments.
    if (!lookups || (kernLookups && *kernLookups != *lookups)) {
      return std::nullopt;
    }
    kernLookups = std::move(lookups);
  }
  return GposKernLookups{
      .lookupList = *lookupListOffset,
      .indices = kernLookups ? std::move(*kernLookups) : std::vector<uint16_t>()};
}

std::optional<PairAdvanceMatch> ReadPairPositionLookup(const Reader& gpos, std::size_t lookup,
                                                       uint16_t leftGlyph, uint16_t rightGlyph) {
  const auto type = gpos.u16(lookup);
  const auto flags = gpos.u16(lookup + 2);
  const auto subtableCount = gpos.u16(lookup + 4);
  if (AnyTrue(!type, !flags, !subtableCount, subtableCount.value_or(65) > 64)) {
    return std::nullopt;
  }
  // IgnoreMarks is irrelevant to a pair of resolved nonzero glyphs. Every other lookup filter
  // needs glyph-class or mark-set state the basic tier deliberately does not carry.
  if (AnyTrue(*type != 2, (*flags & ~uint16_t{0x0008}) != 0)) {
    return PairAdvanceMatch{};
  }
  for (std::size_t index = 0; index < *subtableCount; ++index) {
    const auto subtableOffset = gpos.u16(lookup + 6 + index * 2);
    if (!subtableOffset) {
      return std::nullopt;
    }
    const std::size_t subtable = lookup + *subtableOffset;
    const auto format = gpos.u16(subtable);
    std::optional<PairAdvanceMatch> adjustment;
    if (format == 1) {
      adjustment = ReadPairPositionFormatOne(gpos, subtable, leftGlyph, rightGlyph);
    } else if (format == 2) {
      adjustment = ReadPairPositionFormatTwo(gpos, subtable, leftGlyph, rightGlyph);
    } else {
      continue;
    }
    if (!adjustment) {
      return std::nullopt;
    }
    if (adjustment->has_value()) {
      return adjustment;
    }
  }
  return PairAdvanceMatch{};
}

std::optional<std::size_t> GdefItemVariationStore(const Reader& gdef) {
  const auto major = gdef.u16(0);
  const auto minor = gdef.u16(2);
  const auto store = gdef.u32(14);
  if (!major || !minor || !store || *major != 1 || *minor < 3 || *store == 0) {
    return std::nullopt;
  }
  return *store;
}

std::optional<double> EvaluatePairAdvance(const FontManager& manager, FontHandle font,
                                          const PairAdvance& adjustment,
                                          const VariationInstance& instance) {
  if (!adjustment.variation) {
    return adjustment.base;
  }
  const auto gdefTable = manager.sfntTable(font, "GDEF");
  if (!gdefTable) {
    return std::nullopt;
  }
  const Reader gdef(*gdefTable);
  const auto store = GdefItemVariationStore(gdef);
  const auto delta =
      store ? ReadItemVariationDelta(gdef, *store, *adjustment.variation, instance) : std::nullopt;
  return delta ? std::optional(adjustment.base + *delta) : std::nullopt;
}

std::optional<double> VariablePairAdvanceAdjustmentForInstance(const FontManager& manager,
                                                               FontHandle font, uint16_t leftGlyph,
                                                               uint16_t rightGlyph,
                                                               const VariationInstance& instance) {
  const auto gposTable = manager.sfntTable(font, "GPOS");
  if (!gposTable) {
    return std::nullopt;
  }
  const Reader gpos(*gposTable);
  const auto lookups = ReadGposKernLookups(gpos);
  if (!lookups || lookups->indices.empty()) {
    return std::nullopt;
  }
  double result = 0.0;
  bool matched = false;
  for (const uint16_t index : lookups->indices) {
    const auto lookupOffset =
        gpos.u16(lookups->lookupList + 2 + static_cast<std::size_t>(index) * 2);
    if (!lookupOffset) {
      return std::nullopt;
    }
    const auto adjustment =
        ReadPairPositionLookup(gpos, lookups->lookupList + *lookupOffset, leftGlyph, rightGlyph);
    if (!adjustment) {
      return std::nullopt;
    }
    if (adjustment->has_value()) {
      const auto value = EvaluatePairAdvance(manager, font, **adjustment, instance);
      if (!value) {
        return std::nullopt;
      }
      result += *value;
      matched = true;
    }
  }
  return matched ? std::optional(result) : std::nullopt;
}

struct GlyphPoint {
  double x = 0.0;
  double y = 0.0;
  bool onCurve = false;
};

struct SimpleGlyph {
  std::vector<GlyphPoint> points;
  std::vector<uint16_t> contourEnds;
};

std::optional<uint16_t> ReadLastSimpleContourEnd(const Reader& glyph, int16_t contourCount) {
  uint16_t previousEnd = 0;
  for (int contour = 0; contour < contourCount; ++contour) {
    const auto end = glyph.u16(10 + static_cast<std::size_t>(contour) * 2);
    if (!end || (contour != 0 && *end <= previousEnd)) {
      return std::nullopt;
    }
    previousEnd = *end;
  }
  return previousEnd;
}

std::optional<std::size_t> ReadSimpleGlyphPointCount(std::span<const uint8_t> glyphTable,
                                                     std::pair<std::size_t, std::size_t> range) {
  if (range.first == range.second) {
    return 0;
  }
  const auto glyphBytes = Reader(glyphTable).span(range.first, range.second - range.first);
  if (!glyphBytes) {
    return std::nullopt;
  }
  Reader glyph(*glyphBytes);
  const auto contourCount = glyph.i16(0);
  if (!contourCount || *contourCount < 0 || *contourCount > 4096) {
    return std::nullopt;
  }
  const auto lastEnd = ReadLastSimpleContourEnd(glyph, *contourCount);
  if (!lastEnd) {
    return std::nullopt;
  }
  const std::size_t pointCount = *contourCount == 0 ? 0 : static_cast<std::size_t>(*lastEnd) + 1;
  return pointCount <= fonts::kMaximumExpandedGlyphVertices ? std::optional(pointCount)
                                                            : std::nullopt;
}

std::optional<std::pair<std::size_t, std::size_t>> GlyphRange(std::span<const uint8_t> locaTable,
                                                              std::span<const uint8_t> headTable,
                                                              uint32_t glyphIndex,
                                                              std::size_t glyfSize) {
  Reader head(headTable);
  Reader loca(locaTable);
  const auto format = head.i16(50);
  if (!format || AnyTrue(*format < 0, *format > 1)) {
    return std::nullopt;
  }
  const std::size_t entrySize = *format == 0 ? 2u : 4u;
  if (glyphIndex > (std::numeric_limits<std::size_t>::max() / entrySize) - 1) {
    return std::nullopt;
  }
  const std::size_t entry = static_cast<std::size_t>(glyphIndex) * entrySize;
  std::optional<std::size_t> start;
  std::optional<std::size_t> end;
  if (*format == 0) {
    const auto shortStart = loca.u16(entry);
    const auto shortEnd = loca.u16(entry + 2);
    if (shortStart && shortEnd) {
      start = static_cast<std::size_t>(*shortStart) * 2;
      end = static_cast<std::size_t>(*shortEnd) * 2;
    }
  } else {
    start = loca.u32(entry);
    end = loca.u32(entry + 4);
  }
  if (AnyTrue(!start, !end)) {
    return std::nullopt;
  }
  if (AnyTrue(*start > *end, *end > glyfSize)) {
    return std::nullopt;
  }
  return std::pair{*start, *end};
}

bool ReadGlyphFlags(const Reader& glyph, std::size_t& cursor, std::size_t pointCount,
                    std::vector<uint8_t>& flags) {
  flags.reserve(pointCount);
  while (flags.size() < pointCount) {
    const auto flag = glyph.u8(cursor++);
    if (!flag) {
      return false;
    }
    std::size_t repeats = 1;
    if ((*flag & 0x08) != 0) {
      const auto extra = glyph.u8(cursor++);
      if (!extra) {
        return false;
      }
      repeats += *extra;
    }
    if (repeats > pointCount - flags.size()) {
      return false;
    }
    flags.insert(flags.end(), repeats, *flag);
  }
  return true;
}

bool ReadGlyphCoordinate(const Reader& glyph, std::size_t& cursor, uint8_t flag, uint8_t shortMask,
                         uint8_t sameMask, int32_t& coordinate) {
  if ((flag & shortMask) != 0) {
    const auto delta = glyph.u8(cursor++);
    if (!delta) {
      return false;
    }
    coordinate += (flag & sameMask) != 0 ? *delta : -static_cast<int32_t>(*delta);
  } else if ((flag & sameMask) == 0) {
    const auto delta = glyph.i16(cursor);
    cursor += 2;
    if (!delta) {
      return false;
    }
    coordinate += *delta;
  }
  return true;
}

std::optional<std::vector<uint16_t>> ReadContourEnds(const Reader& glyph, int16_t contourCount,
                                                     std::size_t& cursor) {
  std::vector<uint16_t> result;
  result.reserve(contourCount);
  for (int contour = 0; contour < contourCount; ++contour) {
    const auto end = glyph.u16(cursor);
    cursor += 2;
    if (!end) {
      return std::nullopt;
    }
    if (!result.empty() && *end <= result.back()) {
      return std::nullopt;
    }
    result.push_back(*end);
  }
  return result;
}

bool SkipGlyphInstructions(const Reader& glyph, std::size_t& cursor) {
  const auto length = glyph.u16(cursor);
  if (AnyTrue(!length, cursor > glyph.size(), glyph.size() - cursor < 2)) {
    return false;
  }
  if (*length > glyph.size() - cursor - 2) {
    return false;
  }
  cursor += 2 + *length;
  return true;
}

bool ReadCoordinateArray(const Reader& glyph, std::size_t& cursor,
                         const std::vector<uint8_t>& flags, uint8_t shortMask, uint8_t sameMask,
                         bool xAxis, std::vector<GlyphPoint>& points) {
  int32_t coordinate = 0;
  for (std::size_t point = 0; point < points.size(); ++point) {
    if (!ReadGlyphCoordinate(glyph, cursor, flags[point], shortMask, sameMask, coordinate)) {
      return false;
    }
    if (xAxis) {
      points[point].x = coordinate;
      points[point].onCurve = (flags[point] & 0x01) != 0;
    } else {
      points[point].y = coordinate;
    }
  }
  return true;
}

std::optional<SimpleGlyph> ReadSimpleGlyph(std::span<const uint8_t> glyphTable,
                                           std::pair<std::size_t, std::size_t> range) {
  if (range.first == range.second) {
    return SimpleGlyph{};
  }
  const auto glyphBytes = Reader(glyphTable).span(range.first, range.second - range.first);
  if (!glyphBytes) {
    return std::nullopt;
  }
  Reader glyph(*glyphBytes);
  const auto contourCount = glyph.i16(0);
  if (!contourCount) {
    return std::nullopt;
  }
  if (AnyTrue(*contourCount < 0, *contourCount > 4096)) {
    return std::nullopt;
  }
  if (*contourCount == 0) {
    return SimpleGlyph{};
  }
  SimpleGlyph result;
  std::size_t cursor = 10;
  auto contourEnds = ReadContourEnds(glyph, *contourCount, cursor);
  if (!contourEnds) {
    return std::nullopt;
  }
  result.contourEnds = std::move(*contourEnds);
  const std::size_t pointCount = static_cast<std::size_t>(result.contourEnds.back()) + 1;
  if (pointCount > fonts::kMaximumExpandedGlyphVertices) {
    return std::nullopt;
  }
  if (!SkipGlyphInstructions(glyph, cursor)) {
    return std::nullopt;
  }
  std::vector<uint8_t> flags;
  if (!ReadGlyphFlags(glyph, cursor, pointCount, flags)) {
    return std::nullopt;
  }
  result.points.resize(pointCount);
  const bool readX = ReadCoordinateArray(glyph, cursor, flags, 0x02, 0x10, true, result.points);
  const bool readY = ReadCoordinateArray(glyph, cursor, flags, 0x04, 0x20, false, result.points);
  if (AnyTrue(!readX, !readY)) {
    return std::nullopt;
  }
  return result;
}

struct PackedPoints {
  bool all = false;
  std::vector<uint16_t> values;
};

std::optional<uint16_t> ReadPointIncrement(const Reader& reader, std::size_t& cursor,
                                           std::size_t limit, bool words) {
  std::optional<uint16_t> result;
  if (words) {
    result = reader.u16(cursor);
    cursor += 2;
  } else {
    result = reader.u8(cursor);
    ++cursor;
  }
  if (!result || cursor > limit) {
    return std::nullopt;
  }
  return result;
}

std::optional<std::size_t> ReadPackedPointCount(const Reader& reader, std::size_t& cursor,
                                                std::size_t limit) {
  const auto first = reader.u8(cursor++);
  if (AnyTrue(!first, cursor > limit)) {
    return std::nullopt;
  }
  if (*first == 0 || (*first & 0x80) == 0) {
    return *first;
  }
  const auto second = reader.u8(cursor++);
  if (AnyTrue(!second, cursor > limit)) {
    return std::nullopt;
  }
  return (static_cast<std::size_t>(*first & 0x7f) << 8) | *second;
}

std::optional<PackedPoints> ReadPackedPoints(const Reader& reader, std::size_t& cursor,
                                             std::size_t limit, std::size_t maximumPoints) {
  const auto decodedCount = ReadPackedPointCount(reader, cursor, limit);
  if (!decodedCount) {
    return std::nullopt;
  }
  if (*decodedCount == 0) {
    return PackedPoints{.all = true};
  }
  const std::size_t count = *decodedCount;
  if (AnyTrue(count == 0, count > maximumPoints, count > fonts::kMaximumGlyphOutlineWork)) {
    return std::nullopt;
  }
  PackedPoints result;
  result.values.reserve(count);
  uint32_t current = 0;
  while (result.values.size() < count) {
    const auto control = reader.u8(cursor++);
    if (AnyTrue(!control, cursor > limit)) {
      return std::nullopt;
    }
    const std::size_t run = (*control & 0x7f) + 1;
    if (run > count - result.values.size()) {
      return std::nullopt;
    }
    for (std::size_t item = 0; item < run; ++item) {
      const auto increment = ReadPointIncrement(reader, cursor, limit, (*control & 0x80) != 0);
      if (!increment) {
        return std::nullopt;
      }
      current += *increment;
      if (AnyTrue(current >= maximumPoints, current > std::numeric_limits<uint16_t>::max())) {
        return std::nullopt;
      }
      result.values.push_back(static_cast<uint16_t>(current));
    }
  }
  return result;
}

std::optional<double> ReadPackedDelta(const Reader& reader, std::size_t& cursor, std::size_t limit,
                                      bool words) {
  std::optional<double> result;
  if (words) {
    const auto value = reader.i16(cursor);
    if (value) {
      result = *value;
    }
    cursor += 2;
  } else {
    const auto value = reader.i8(cursor);
    if (value) {
      result = *value;
    }
    ++cursor;
  }
  if (!result || cursor > limit) {
    return std::nullopt;
  }
  return result;
}

std::optional<std::vector<double>> ReadPackedDeltas(const Reader& reader, std::size_t& cursor,
                                                    std::size_t limit, std::size_t count) {
  std::vector<double> result;
  result.reserve(count);
  while (result.size() < count) {
    const auto control = reader.u8(cursor++);
    if (AnyTrue(!control, cursor > limit)) {
      return std::nullopt;
    }
    const std::size_t run = (*control & 0x3f) + 1;
    if (run > count - result.size()) {
      return std::nullopt;
    }
    if ((*control & 0x80) != 0) {
      result.insert(result.end(), run, 0.0);
      continue;
    }
    for (std::size_t item = 0; item < run; ++item) {
      const auto value = ReadPackedDelta(reader, cursor, limit, (*control & 0x40) != 0);
      if (!value) {
        return std::nullopt;
      }
      result.push_back(*value);
    }
  }
  return result;
}

double TupleAxisScalar(double coordinate, double peak, std::optional<double> start,
                       std::optional<double> end) {
  if (start && end) {
    return AxisScalar(coordinate, *start, peak, *end);
  }
  if (peak > 0.0) {
    return AxisScalar(coordinate, 0.0, peak, peak);
  }
  if (peak < 0.0) {
    return AxisScalar(coordinate, peak, peak, 0.0);
  }
  return 1.0;
}

double TupleScalar(const VariationInstance& instance, std::span<const double> peak,
                   std::span<const double> start, std::span<const double> end) {
  double scalar = 1.0;
  const bool intermediate = start.size() == peak.size() && end.size() == peak.size();
  for (std::size_t axis = 0; axis < peak.size(); ++axis) {
    scalar *= TupleAxisScalar(instance.normalized[axis], peak[axis],
                              intermediate ? std::optional(start[axis]) : std::nullopt,
                              intermediate ? std::optional(end[axis]) : std::nullopt);
  }
  return scalar;
}

struct TupleHeader {
  uint16_t dataSize = 0;
  uint16_t flags = 0;
  std::vector<double> peak;
  std::vector<double> start;
  std::vector<double> end;
  double scalar = 0.0;  //!< Contribution at the requested instance; zero for an inactive tuple.
};

std::optional<std::vector<double>> ReadTuple(const Reader& gvar, std::size_t& cursor,
                                             std::size_t axisCount) {
  std::vector<double> result;
  result.reserve(axisCount);
  for (std::size_t axis = 0; axis < axisCount; ++axis) {
    const auto coordinate = gvar.f2dot14(cursor);
    cursor += 2;
    if (!coordinate) {
      return std::nullopt;
    }
    result.push_back(*coordinate);
  }
  return result;
}

std::optional<TupleHeader> ReadTupleHeader(const Reader& gvar, std::size_t& cursor,
                                           std::size_t axisCount, uint16_t sharedTupleCount,
                                           std::size_t sharedTuplesOffset) {
  const auto dataSize = gvar.u16(cursor);
  const auto flags = gvar.u16(cursor + 2);
  cursor += 4;
  if (!dataSize || !flags) {
    return std::nullopt;
  }
  TupleHeader result{.dataSize = *dataSize, .flags = *flags};
  if ((*flags & 0x8000) != 0) {
    auto tuple = ReadTuple(gvar, cursor, axisCount);
    if (!tuple) {
      return std::nullopt;
    }
    result.peak = std::move(*tuple);
  } else {
    const std::size_t index = *flags & 0x0fff;
    if (index >= sharedTupleCount) {
      return std::nullopt;
    }
    std::size_t shared = sharedTuplesOffset + index * axisCount * 2;
    auto tuple = ReadTuple(gvar, shared, axisCount);
    if (!tuple) {
      return std::nullopt;
    }
    result.peak = std::move(*tuple);
  }
  if ((*flags & 0x4000) != 0) {
    auto start = ReadTuple(gvar, cursor, axisCount);
    auto end = ReadTuple(gvar, cursor, axisCount);
    if (!start || !end) {
      return std::nullopt;
    }
    result.start = std::move(*start);
    result.end = std::move(*end);
  }
  return result;
}

double InferDelta(double coordinate, double beforeCoordinate, double afterCoordinate,
                  double beforeDelta, double afterDelta) {
  if (beforeCoordinate == afterCoordinate) {
    return beforeDelta == afterDelta ? beforeDelta : 0.0;
  }
  if (coordinate <= std::min(beforeCoordinate, afterCoordinate)) {
    return beforeCoordinate < afterCoordinate ? beforeDelta : afterDelta;
  }
  if (coordinate >= std::max(beforeCoordinate, afterCoordinate)) {
    return beforeCoordinate > afterCoordinate ? beforeDelta : afterDelta;
  }
  const double ratio = (coordinate - beforeCoordinate) / (afterCoordinate - beforeCoordinate);
  return beforeDelta + ratio * (afterDelta - beforeDelta);
}

void InferContourDeltas(const std::vector<GlyphPoint>& points, std::size_t first, std::size_t last,
                        const std::vector<bool>& touched, std::vector<double>& x,
                        std::vector<double>& y) {
  std::vector<std::size_t> references;
  for (std::size_t point = first; point <= last; ++point) {
    if (touched[point]) {
      references.push_back(point);
    }
  }
  if (references.empty()) {
    return;
  }
  const std::size_t contourSize = last - first + 1;
  for (std::size_t reference = 0; reference < references.size(); ++reference) {
    const std::size_t before = references[reference];
    const std::size_t after = references[(reference + 1) % references.size()];
    for (std::size_t step = 1;; ++step) {
      const std::size_t point = first + ((before - first + step) % contourSize);
      if (point == after) {
        break;
      }
      x[point] =
          InferDelta(points[point].x, points[before].x, points[after].x, x[before], x[after]);
      y[point] =
          InferDelta(points[point].y, points[before].y, points[after].y, y[before], y[after]);
    }
  }
}

void InferUntouchedDeltas(const SimpleGlyph& glyph, const std::vector<bool>& touched,
                          std::vector<double>& x, std::vector<double>& y) {
  std::size_t first = 0;
  for (uint16_t end : glyph.contourEnds) {
    InferContourDeltas(glyph.points, first, end, touched, x, y);
    first = static_cast<std::size_t>(end) + 1;
  }
}

bool ApplyTupleDeltas(const Reader& gvar, std::size_t dataStart, std::size_t dataEnd,
                      const TupleHeader& header, const PackedPoints& sharedPoints,
                      const SimpleGlyph& glyph, std::vector<double>& netX,
                      std::vector<double>& netY) {
  const std::size_t totalPoints = glyph.points.size() + 4;
  std::size_t cursor = dataStart;
  PackedPoints points = sharedPoints;
  if ((header.flags & 0x2000) != 0) {
    const auto privatePoints = ReadPackedPoints(gvar, cursor, dataEnd, totalPoints);
    if (!privatePoints) {
      return false;
    }
    points = *privatePoints;
  }
  const std::size_t deltaCount = points.all ? totalPoints : points.values.size();
  const auto packedX = ReadPackedDeltas(gvar, cursor, dataEnd, deltaCount);
  const auto packedY = ReadPackedDeltas(gvar, cursor, dataEnd, deltaCount);
  if (!packedX || !packedY || cursor > dataEnd) {
    return false;
  }
  std::vector<double> tupleX(totalPoints, 0.0);
  std::vector<double> tupleY(totalPoints, 0.0);
  std::vector<bool> touched(totalPoints, false);
  for (std::size_t item = 0; item < deltaCount; ++item) {
    const std::size_t point = points.all ? item : points.values[item];
    tupleX[point] += (*packedX)[item];
    tupleY[point] += (*packedY)[item];
    touched[point] = true;
  }
  if (!points.all) {
    InferUntouchedDeltas(glyph, touched, tupleX, tupleY);
  }
  for (std::size_t point = 0; point < glyph.points.size(); ++point) {
    netX[point] += header.scalar * tupleX[point];
    netY[point] += header.scalar * tupleY[point];
  }
  return true;
}

struct GvarHeader {
  uint16_t axisCount = 0;
  uint16_t sharedTupleCount = 0;
  std::size_t sharedTuplesOffset = 0;
  uint16_t glyphCount = 0;
  std::size_t offsetSize = 0;
  std::size_t dataArrayOffset = 0;
};

std::optional<GvarHeader> ReadGvarHeader(const Reader& gvar, std::size_t expectedAxes) {
  const auto major = gvar.u16(0);
  const auto axisCount = gvar.u16(4);
  const auto sharedTupleCount = gvar.u16(6);
  const auto sharedTuplesOffset = gvar.u32(8);
  const auto glyphCount = gvar.u16(12);
  const auto flags = gvar.u16(14);
  const auto dataArrayOffset = gvar.u32(16);
  if (AnyTrue(!major, !axisCount, !sharedTupleCount, !sharedTuplesOffset, !glyphCount, !flags,
              !dataArrayOffset)) {
    return std::nullopt;
  }
  if (AnyTrue(*major != 1, *axisCount != expectedAxes, (*flags & 0xfffe) != 0,
              *dataArrayOffset > gvar.size())) {
    return std::nullopt;
  }
  return GvarHeader{*axisCount,  *sharedTupleCount,           *sharedTuplesOffset,
                    *glyphCount, (*flags & 1) != 0 ? 4u : 2u, *dataArrayOffset};
}

std::optional<std::pair<std::size_t, std::size_t>> ReadGvarGlyphRange(const Reader& gvar,
                                                                      const GvarHeader& header,
                                                                      uint32_t glyphIndex) {
  if (glyphIndex >= header.glyphCount) {
    return std::nullopt;
  }
  const std::size_t entry = 20 + static_cast<std::size_t>(glyphIndex) * header.offsetSize;
  std::optional<uint32_t> start;
  std::optional<uint32_t> end;
  if (header.offsetSize == 2) {
    const auto shortStart = gvar.u16(entry);
    const auto shortEnd = gvar.u16(entry + 2);
    if (shortStart && shortEnd) {
      start = static_cast<uint32_t>(*shortStart) * 2;
      end = static_cast<uint32_t>(*shortEnd) * 2;
    }
  } else {
    start = gvar.u32(entry);
    end = gvar.u32(entry + 4);
  }
  if (AnyTrue(!start, !end, start && end && *start > *end,
              end && *end > gvar.size() - header.dataArrayOffset)) {
    return std::nullopt;
  }
  return std::pair{header.dataArrayOffset + *start, header.dataArrayOffset + *end};
}

struct GvarPlan {
  GvarHeader header;
  std::size_t glyphData = 0;
  std::size_t glyphEnd = 0;
  std::size_t serializedOffset = 0;
  std::vector<TupleHeader> tuples;
  std::size_t work = 0;
};

/// Adds up the work of applying one glyph's tuples, up to the outline work limit.
class GvarWork {
public:
  /// Charges the coordinates that must be read to decide whether a tuple is active.
  bool addHeader(std::size_t axisCount) { return add(axisCount, 3); }

  /// Charges the deltas of an active tuple: each outline point, or each listed point if the tuple
  /// lists more points than the outline has.
  bool addActiveTuple(std::size_t pointCount, std::size_t listedPoints) {
    return add(std::max(pointCount + kPhantomPoints, listedPoints), kPerPoint);
  }

  std::size_t total() const { return total_; }

private:
  static constexpr std::size_t kPhantomPoints = 4;
  /// Reading, scaling, interpolating and adding both deltas of one point.
  static constexpr std::size_t kPerPoint = 16;

  bool add(std::size_t count, std::size_t unit) {
    if (count > (fonts::kMaximumGlyphOutlineWork - total_) / unit) {
      return false;
    }
    total_ += count * unit;
    return true;
  }

  std::size_t total_ = 0;
};

/// Fields at the start of one glyph's `gvar` data.
struct GvarGlyphHeader {
  uint16_t countField = 0;
  std::size_t serializedOffset = 0;

  std::size_t tupleCount() const { return countField & 0x0fffu; }
  bool hasSharedPoints() const { return (countField & 0x8000) != 0; }
};

std::optional<GvarGlyphHeader> ReadGvarGlyphHeader(const Reader& gvar, std::size_t start,
                                                   std::size_t end) {
  const auto countField = gvar.u16(start);
  const auto serializedOffset = gvar.u16(start + 2);
  if (!countField || !serializedOffset || *serializedOffset > end - start) {
    return std::nullopt;
  }
  return GvarGlyphHeader{*countField, *serializedOffset};
}

/// Reads and weighs the headers of \p tupleCount tuples into \p plan.
bool PlanGvarTuples(const Reader& gvar, std::size_t tupleCount, const VariationInstance& instance,
                    std::size_t pointCount, GvarPlan& plan) {
  const std::size_t headersEnd = plan.glyphData + plan.serializedOffset;
  std::size_t cursor = plan.glyphData + 4;
  GvarWork work;
  plan.tuples.reserve(tupleCount);
  for (std::size_t tuple = 0; tuple < tupleCount; ++tuple) {
    auto value = ReadTupleHeader(gvar, cursor, plan.header.axisCount, plan.header.sharedTupleCount,
                                 plan.header.sharedTuplesOffset);
    if (!value || cursor > headersEnd || !work.addHeader(plan.header.axisCount)) {
      return false;
    }
    value->scalar = TupleScalar(instance, value->peak, value->start, value->end);
    // This decoder rejects a list with more points than the outline, so no list costs more.
    if (value->scalar != 0.0 && !work.addActiveTuple(pointCount, 0)) {
      return false;
    }
    plan.tuples.push_back(std::move(*value));
  }
  plan.work = work.total();
  return true;
}

std::optional<GvarPlan> PlanGvar(const Reader& gvar, uint32_t glyphIndex,
                                 const VariationInstance& instance, std::size_t pointCount) {
  const auto header = ReadGvarHeader(gvar, instance.normalized.size());
  if (!header) {
    return std::nullopt;
  }
  const auto range = ReadGvarGlyphRange(gvar, *header, glyphIndex);
  if (!range) {
    return std::nullopt;
  }
  GvarPlan plan{.header = *header, .glyphData = range->first, .glyphEnd = range->second};
  if (plan.glyphData == plan.glyphEnd) {
    return plan;
  }
  const auto glyphHeader = ReadGvarGlyphHeader(gvar, plan.glyphData, plan.glyphEnd);
  constexpr std::size_t kMaximumTuples = 256;
  if (!glyphHeader || glyphHeader->tupleCount() > kMaximumTuples) {
    return std::nullopt;
  }
  plan.serializedOffset = glyphHeader->serializedOffset;
  if (!PlanGvarTuples(gvar, glyphHeader->tupleCount(), instance, pointCount, plan)) {
    return std::nullopt;
  }
  return plan;
}

bool ApplySerializedTuples(const Reader& gvar, std::size_t dataCursor, std::size_t glyphEnd,
                           uint16_t countField, const std::vector<TupleHeader>& headers,
                           SimpleGlyph& glyph) {
  PackedPoints sharedPoints{.all = true};
  if ((countField & 0x8000) != 0) {
    const auto points = ReadPackedPoints(gvar, dataCursor, glyphEnd, glyph.points.size() + 4);
    if (!points) {
      return false;
    }
    sharedPoints = *points;
  }
  std::vector<double> netX(glyph.points.size(), 0.0);
  std::vector<double> netY(glyph.points.size(), 0.0);
  for (const TupleHeader& tuple : headers) {
    if (tuple.dataSize > glyphEnd - dataCursor) {
      return false;
    }
    const std::size_t tupleEnd = dataCursor + tuple.dataSize;
    if (tuple.scalar != 0.0 &&
        !ApplyTupleDeltas(gvar, dataCursor, tupleEnd, tuple, sharedPoints, glyph, netX, netY)) {
      return false;
    }
    dataCursor = tupleEnd;
  }
  for (std::size_t point = 0; point < glyph.points.size(); ++point) {
    glyph.points[point].x += netX[point];
    glyph.points[point].y += netY[point];
  }
  return true;
}

bool ApplyGvar(std::span<const uint8_t> table, uint32_t glyphIndex,
               const VariationInstance& instance, SimpleGlyph& glyph) {
  Reader gvar(table);
  const auto plan = PlanGvar(gvar, glyphIndex, instance, glyph.points.size());
  if (!plan) {
    return false;
  }
  if (plan->glyphData == plan->glyphEnd) {
    return true;
  }
  const auto countField = gvar.u16(plan->glyphData);
  if (!countField) {
    return false;
  }
  return ApplySerializedTuples(gvar, plan->glyphData + plan->serializedOffset, plan->glyphEnd,
                               *countField, plan->tuples, glyph);
}

Vector2d ScaledPoint(const GlyphPoint& point, float scale) {
  return Vector2d(point.x * scale, -point.y * scale);
}

GlyphPoint Midpoint(const GlyphPoint& a, const GlyphPoint& b) {
  return GlyphPoint{(a.x + b.x) * 0.5, (a.y + b.y) * 0.5, true};
}

void AppendContour(PathBuilder& builder, std::span<const GlyphPoint> contour, float scale) {
  const GlyphPoint& first = contour.front();
  const GlyphPoint& last = contour.back();
  GlyphPoint start;
  std::size_t cursor = 0;
  std::size_t remaining = contour.size();
  if (first.onCurve) {
    start = first;
    cursor = 1;
    --remaining;
  } else if (last.onCurve) {
    start = last;
    --remaining;
  } else {
    start = Midpoint(last, first);
  }
  builder.moveTo(ScaledPoint(start, scale));
  while (remaining > 0) {
    const GlyphPoint& point = contour[cursor % contour.size()];
    if (point.onCurve) {
      builder.lineTo(ScaledPoint(point, scale));
      ++cursor;
      --remaining;
      continue;
    }
    const GlyphPoint& next = contour[(cursor + 1) % contour.size()];
    if (next.onCurve) {
      builder.quadTo(ScaledPoint(point, scale), ScaledPoint(next, scale));
      cursor += 2;
      remaining -= std::min<std::size_t>(remaining, 2);
    } else {
      builder.quadTo(ScaledPoint(point, scale), ScaledPoint(Midpoint(point, next), scale));
      ++cursor;
      --remaining;
    }
  }
  builder.closePath();
}

Path BuildPath(const SimpleGlyph& glyph, float scale) {
  PathBuilder builder;
  std::size_t first = 0;
  for (uint16_t end : glyph.contourEnds) {
    AppendContour(builder,
                  std::span(glyph.points).subspan(first, static_cast<std::size_t>(end) - first + 1),
                  scale);
    first = static_cast<std::size_t>(end) + 1;
  }
  return builder.build();
}

std::optional<FontManager::GlyphOutlineComplexity> VariableGlyphOutlineComplexityForInstance(
    const FontManager& manager, FontHandle font, int glyphIndex,
    const VariationInstance& instance) {
  const auto base = manager.glyphOutlineComplexity(font, glyphIndex);
  const auto gvar = manager.sfntTable(font, "gvar");
  const auto glyf = manager.sfntTable(font, "glyf");
  const auto loca = manager.sfntTable(font, "loca");
  const auto head = manager.sfntTable(font, "head");
  if (AnyTrue(!base, !gvar, !glyf, !loca, !head)) {
    return std::nullopt;
  }
  const auto range = GlyphRange(*loca, *head, static_cast<uint32_t>(glyphIndex), glyf->size());
  const auto pointCount = range ? ReadSimpleGlyphPointCount(*glyf, *range) : std::nullopt;
  const auto plan =
      pointCount ? PlanGvar(Reader(*gvar), static_cast<uint32_t>(glyphIndex), instance, *pointCount)
                 : std::nullopt;
  if (!plan || base->work > fonts::kMaximumGlyphOutlineWork ||
      plan->work > fonts::kMaximumGlyphOutlineWork - base->work) {
    return std::nullopt;
  }
  return FontManager::GlyphOutlineComplexity{.maximumVertices = base->maximumVertices,
                                             .work = base->work + plan->work};
}

std::optional<SimpleGlyph> DecodeVariableTrueTypeGlyph(const FontManager& manager, FontHandle font,
                                                       int glyphIndex,
                                                       const VariationInstance& instance) {
  if (!VariableGlyphOutlineComplexityForInstance(manager, font, glyphIndex, instance)) {
    return std::nullopt;
  }
  const auto gvar = manager.sfntTable(font, "gvar");
  const auto glyf = manager.sfntTable(font, "glyf");
  const auto loca = manager.sfntTable(font, "loca");
  const auto head = manager.sfntTable(font, "head");
  if (AnyTrue(!gvar, !glyf, !loca, !head)) {
    return std::nullopt;
  }
  const auto range = GlyphRange(*loca, *head, static_cast<uint32_t>(glyphIndex), glyf->size());
  if (!range) {
    return std::nullopt;
  }
  auto glyph = ReadSimpleGlyph(*glyf, *range);
  if (!glyph || !ApplyGvar(*gvar, static_cast<uint32_t>(glyphIndex), instance, *glyph)) {
    return std::nullopt;
  }
  return glyph;
}

/// Work to apply one row of each subtable of an ItemVariationStore, counting every region and axis.
///
/// The list is empty for a store that FreeType does not accept. Returns nullopt when the store
/// cannot be read or when loading it, which copies each subtable, exceeds the work limit.
std::optional<std::vector<std::uint64_t>> StoreRowWork(const Reader& table, std::size_t store) {
  const auto format = table.u16(store);
  const auto regionList = table.u32(store + 2);
  const auto subtables = table.u16(store + 6);
  if (AnyTrue(!format, !regionList, !subtables)) {
    return std::nullopt;
  }
  if (*format != 1) {
    return std::vector<std::uint64_t>();
  }
  const auto axes = table.u16(store + *regionList);
  const auto regions = table.u16(store + *regionList + 2);
  if (!axes || !regions) {
    return std::nullopt;
  }
  std::uint64_t loaded = std::uint64_t{*axes} * *regions;
  std::vector<std::uint64_t> rows;
  for (std::size_t index = 0; index < *subtables; ++index) {
    const auto offset = table.u32(store + 8 + index * 4);
    const auto header = offset ? table.span(store + *offset, 6) : std::nullopt;
    if (!header) {
      return std::nullopt;
    }
    const Reader data(*header);
    const std::uint64_t words = data.u16(2).value_or(0);
    const std::uint64_t rowRegions = data.u16(4).value_or(0);
    const std::uint64_t rowSize = ((words & 0x7fff) + rowRegions) * ((words & 0x8000) ? 2 : 1);
    loaded += rowRegions + data.u16(0).value_or(0) * rowSize + 1;
    if (loaded > fonts::kMaximumGlyphOutlineWork) {
      return std::nullopt;
    }
    rows.push_back(rowRegions * (std::uint64_t{*axes} + 1));
  }
  return rows;
}

std::uint64_t LargestRowWork(const std::vector<std::uint64_t>& rows) {
  return rows.empty() ? 0 : *std::max_element(rows.begin(), rows.end());
}

/// Work to map every axis through `avar`, including the store of a version 2 table.
std::optional<std::uint64_t> AvarWork(std::optional<std::span<const uint8_t>> table) {
  const Reader avar(table.value_or(std::span<const uint8_t>()));
  const std::uint64_t axes = avar.u16(6).value_or(0);
  std::size_t cursor = 8;
  std::uint64_t work = 0;
  for (std::uint64_t axis = 0; axis < axes; ++axis) {
    const std::size_t mappings = avar.u16(cursor).value_or(0);
    work += mappings;
    cursor += 2 + mappings * 4;
  }
  const std::uint32_t store = avar.u16(0) == 2 ? avar.u32(cursor + 4).value_or(0) : 0;
  if (store == 0) {
    return work;
  }
  const auto rows = StoreRowWork(avar, store);
  return rows ? std::optional(work + axes * LargestRowWork(*rows)) : std::nullopt;
}

/// Work to adjust every font-wide metric that `MVAR` lists.
std::optional<std::uint64_t> MvarWork(std::optional<std::span<const uint8_t>> table) {
  if (!table) {
    return 0;
  }
  const Reader mvar(*table);
  const auto count = mvar.u16(8);
  const auto store = mvar.u16(10);
  const auto rows = store ? StoreRowWork(mvar, *store) : std::nullopt;
  if (!count || !rows) {
    return std::nullopt;
  }
  std::uint64_t work = 0;
  for (std::size_t value = 0; value < *count; ++value) {
    // FreeType reads consecutive eight-byte records whatever record size the table declares.
    const auto outer = mvar.u16(12 + value * 8 + 4);
    if (!outer) {
      return std::nullopt;
    }
    work += *outer < rows->size() ? (*rows)[*outer] : 0;
  }
  return work;
}

/// Largest work to adjust one glyph's metrics from an `HVAR` or `VVAR` table.
std::optional<std::uint64_t> GlyphMetricsWork(std::optional<std::span<const uint8_t>> table) {
  if (!table) {
    return 0;
  }
  const Reader metrics(*table);
  const auto store = metrics.u32(4);
  const auto rows = store ? StoreRowWork(metrics, *store) : std::nullopt;
  return rows ? std::optional(LargestRowWork(*rows)) : std::nullopt;
}

/// Measures the `gvar` work of a FreeType glyph load. It follows FreeType's rules for which tuples
/// are active, so a tuple that FreeType would apply is never left out.
class GlyphLoadWork {
public:
  GlyphLoadWork(const Reader& gvar, const GvarHeader& header, std::span<const uint8_t> glyf,
                std::span<const uint8_t> loca, std::span<const uint8_t> head,
                std::span<const std::int32_t> normalized, std::size_t metricsWork)
      : gvar_(gvar),
        header_(header),
        glyf_(glyf),
        loca_(loca),
        head_(head),
        metricsWork_(metricsWork) {
    for (const std::int32_t coordinate : normalized) {
      coordinates_.push_back(coordinate / 65536.0);
    }
  }

  /// Work for \p glyphIndex and its components, or nullopt when it is over the limit.
  std::optional<std::size_t> measure(uint32_t glyphIndex) { return measureGlyph(glyphIndex, 0); }

private:
  static constexpr int kMaximumDepth = 64;

  std::optional<std::size_t> measureGlyph(uint32_t glyphIndex, int depth) {
    if (const auto found = measured_.find(glyphIndex); found != measured_.end()) {
      return found->second;
    }
    const auto range = GlyphRange(loca_, head_, glyphIndex, glyf_.size());
    if (!range || depth >= kMaximumDepth) {
      return std::nullopt;
    }
    std::vector<uint32_t> components;
    const auto points = readPoints(*range, components);
    const auto own = points ? tupleWork(glyphIndex, *points) : std::nullopt;
    if (!own || *own > fonts::kMaximumGlyphOutlineWork ||
        metricsWork_ > fonts::kMaximumGlyphOutlineWork - *own) {
      return std::nullopt;
    }
    std::size_t total = *own + metricsWork_;
    for (const uint32_t component : components) {
      const auto work = measureGlyph(component, depth + 1);
      if (!work || *work >= fonts::kMaximumGlyphOutlineWork - total) {
        return std::nullopt;
      }
      total += *work + 1;
    }
    measured_.emplace(glyphIndex, total);
    return total;
  }

  /// Counts the points that deltas move. A composite glyph has one point for each component.
  std::optional<std::size_t> readPoints(std::pair<std::size_t, std::size_t> range,
                                        std::vector<uint32_t>& components) const {
    if (range.first == range.second) {
      return 0;
    }
    const auto bytes = Reader(glyf_).span(range.first, range.second - range.first);
    const auto contours = bytes ? Reader(*bytes).i16(0) : std::nullopt;
    if (!contours) {
      return std::nullopt;
    }
    if (*contours >= 0) {
      return ReadSimpleGlyphPointCount(glyf_, range);
    }
    return readComponents(Reader(*bytes), components) ? std::optional(components.size())
                                                      : std::nullopt;
  }

  static bool readComponents(const Reader& glyph, std::vector<uint32_t>& components) {
    std::size_t cursor = 10;
    uint16_t flags = kMoreComponents;
    while ((flags & kMoreComponents) != 0) {
      const auto nextFlags = glyph.u16(cursor);
      const auto component = glyph.u16(cursor + 2);
      if (!nextFlags || !component) {
        return false;
      }
      flags = *nextFlags;
      components.push_back(*component);
      cursor += 4 + ((flags & kArgumentsAreWords) != 0 ? 4 : 2);
      if ((flags & kOneScale) != 0) {
        cursor += 2;
      } else if ((flags & kTwoScales) != 0) {
        cursor += 4;
      } else if ((flags & kTwoByTwo) != 0) {
        cursor += 8;
      }
    }
    return true;
  }

  std::optional<std::size_t> tupleWork(uint32_t glyphIndex, std::size_t points) {
    if (glyphIndex >= header_.glyphCount) {
      return 0;
    }
    const auto range = ReadGvarGlyphRange(gvar_, header_, glyphIndex);
    if (!range) {
      return std::nullopt;
    }
    const auto [start, end] = *range;
    if (start == end) {
      return 0;
    }
    const auto glyphHeader = ReadGvarGlyphHeader(gvar_, start, end);
    if (!glyphHeader) {
      return std::nullopt;
    }
    std::size_t data = start + glyphHeader->serializedOffset;
    std::size_t sharedPoints = 0;
    if (glyphHeader->hasSharedPoints()) {
      const auto shared = ReadPackedPoints(gvar_, data, end, kMaximumListedPoints);
      if (!shared) {
        return std::nullopt;
      }
      sharedPoints = shared->values.size();
    }
    return activeTupleWork(start, end, glyphHeader->tupleCount(), data, points, sharedPoints);
  }

  /// Adds up the tuples that are active at the face's coordinates.
  /// @param start Start of the glyph's data.
  /// @param end End of the glyph's data.
  /// @param tupleCount Number of tuples.
  /// @param data Start of the first tuple's own data.
  /// @param points Points in the outline.
  /// @param sharedPoints Length of the point list that tuples share.
  std::optional<std::size_t> activeTupleWork(std::size_t start, std::size_t end,
                                             std::size_t tupleCount, std::size_t data,
                                             std::size_t points, std::size_t sharedPoints) {
    std::size_t cursor = start + 4;
    GvarWork work;
    for (std::size_t tuple = 0; tuple < tupleCount; ++tuple) {
      const auto header = ReadTupleHeader(gvar_, cursor, header_.axisCount,
                                          header_.sharedTupleCount, header_.sharedTuplesOffset);
      // Reading headers is itself bounded over all components that this object visits.
      if (!header || cursor > end || !work.addHeader(header_.axisCount) ||
          !visited_.addHeader(header_.axisCount)) {
        return std::nullopt;
      }
      if (isActive(*header) &&
          !work.addActiveTuple(
              points, (header->flags & 0x2000) != 0 ? listedPoints(data, end) : sharedPoints)) {
        return std::nullopt;
      }
      data += header->dataSize;
    }
    return work.total();
  }

  /// Length of a tuple's own point list. FreeType reads zeros past the end of the glyph's data.
  std::size_t listedPoints(std::size_t data, std::size_t end) const {
    return ReadPackedPointCount(gvar_, data, end).value_or(0);
  }

  bool isActive(const TupleHeader& tuple) const {
    for (std::size_t axis = 0; axis < coordinates_.size(); ++axis) {
      const double coordinate = coordinates_[axis];
      const double peak = tuple.peak[axis];
      if (peak == coordinate || peak == 0.0) {
        continue;
      }
      const bool inside =
          tuple.start.empty()
              ? (peak > coordinate && coordinate > 0.0) || (peak < coordinate && coordinate < 0.0)
              : coordinate > tuple.start[axis] && coordinate < tuple.end[axis];
      if (!inside) {
        return false;
      }
    }
    return true;
  }

  static constexpr uint16_t kArgumentsAreWords = 0x0001;
  static constexpr uint16_t kOneScale = 0x0008;
  static constexpr uint16_t kMoreComponents = 0x0020;
  static constexpr uint16_t kTwoScales = 0x0040;
  static constexpr uint16_t kTwoByTwo = 0x0080;
  static constexpr std::size_t kMaximumListedPoints = 65536;

  const Reader& gvar_;
  const GvarHeader& header_;
  std::span<const uint8_t> glyf_;
  std::span<const uint8_t> loca_;
  std::span<const uint8_t> head_;
  std::vector<double> coordinates_;
  std::unordered_map<uint32_t, std::size_t> measured_;
  GvarWork visited_;
  std::size_t metricsWork_ = 0;
};

std::optional<double> VariableHorizontalAdvanceDeltaForInstance(const FontManager& manager,
                                                                FontHandle font, int glyphIndex,
                                                                const VariationInstance& instance) {
  const auto hvarTable = manager.sfntTable(font, "HVAR");
  if (!hvarTable) {
    return std::nullopt;
  }
  Reader hvar(*hvarTable);
  const auto major = hvar.u16(0);
  const auto store = hvar.u32(4);
  const auto advanceMap = hvar.u32(8);
  if (AnyTrue(!major, !store, !advanceMap)) {
    return std::nullopt;
  }
  if (AnyTrue(*major != 1, *store == 0)) {
    return std::nullopt;
  }
  const auto index = ReadDeltaSetIndex(hvar, *advanceMap, static_cast<uint32_t>(glyphIndex));
  return index ? ReadItemVariationDelta(hvar, *store, *index, instance) : std::nullopt;
}

}  // namespace

FontVariationSettings AppliedFontVariations(const FontManager& manager, FontHandle font,
                                            const FontVariationSettings& requested) {
  FontVariationSettings result;
  if (requested.empty() || !manager.sfntTable(font, "fvar")) {
    return result;
  }
  const auto axes = ReadVariationAxes(manager, font);
  if (!axes) {
    return requested;
  }
  const DeclaredAxisRanges declared = manager.declaredAxisRanges(font);
  for (const VariationAxis& axis : *axes) {
    if (!requested.value(axis.tag)) {
      continue;
    }
    const auto value = RequestedFixedCoordinate(requested, declared, axis);
    if (!value || result.value(axis.tag)) {
      return requested;  // One tag on two axes has no single clamped value.
    }
    result.set(axis.tag, *value / 65536.0);
  }
  return result;
}

std::optional<double> VariableHorizontalAdvanceDelta(const FontManager& manager, FontHandle font,
                                                     int glyphIndex,
                                                     const FontVariationSettings& settings) {
  if (AnyTrue(glyphIndex<0, glyphIndex> std::numeric_limits<uint16_t>::max())) {
    return std::nullopt;
  }
  const auto instance = ReadVariationInstance(manager, font, settings);
  return instance ? VariableHorizontalAdvanceDeltaForInstance(manager, font, glyphIndex, *instance)
                  : std::nullopt;
}

std::optional<double> CoherentVariablePairAdvanceAdjustment(const FontManager& manager,
                                                            FontHandle font, int leftGlyph,
                                                            int rightGlyph,
                                                            const FontVariationSettings& settings) {
  const auto adjustment = VariablePairAdvanceAdjustmentForCoherentGlyphs(manager, font, leftGlyph,
                                                                         rightGlyph, settings);
  if (!adjustment) {
    return std::nullopt;
  }
  const auto instance = ReadVariationInstance(manager, font, settings);
  if (!instance) {
    return std::nullopt;
  }
  const auto coherent = [&](int glyph) {
    return VariableHorizontalAdvanceDeltaForInstance(manager, font, glyph, *instance).has_value() &&
           DecodeVariableTrueTypeGlyph(manager, font, glyph, *instance).has_value();
  };
  return coherent(leftGlyph) && coherent(rightGlyph) ? adjustment : std::nullopt;
}

std::optional<double> VariablePairAdvanceAdjustmentForCoherentGlyphs(
    const FontManager& manager, FontHandle font, int leftGlyph, int rightGlyph,
    const FontVariationSettings& settings) {
  if (AnyTrue(leftGlyph <= 0, rightGlyph <= 0, leftGlyph > std::numeric_limits<uint16_t>::max(),
              rightGlyph > std::numeric_limits<uint16_t>::max(), !manager.isTrustedFont(font))) {
    return std::nullopt;
  }
  const auto instance = ReadVariationInstance(manager, font, settings);
  if (!instance) {
    return std::nullopt;
  }
  const auto adjustment =
      VariablePairAdvanceAdjustmentForInstance(manager, font, static_cast<uint16_t>(leftGlyph),
                                               static_cast<uint16_t>(rightGlyph), *instance);
  return adjustment;
}

std::optional<Path> DecodeVariableTrueTypeOutline(const FontManager& manager, FontHandle font,
                                                  int glyphIndex, float scale,
                                                  const FontVariationSettings& settings) {
  if (AnyTrue(glyphIndex<0, glyphIndex> std::numeric_limits<uint16_t>::max(), !std::isfinite(scale),
              scale <= 0.0f)) {
    return std::nullopt;
  }
  const auto instance = ReadVariationInstance(manager, font, settings);
  const auto glyph =
      instance ? DecodeVariableTrueTypeGlyph(manager, font, glyphIndex, *instance) : std::nullopt;
  return glyph ? std::optional<Path>(BuildPath(*glyph, scale)) : std::nullopt;
}

std::optional<double> CoherentVariableHorizontalAdvanceDelta(
    const FontManager& manager, FontHandle font, int glyphIndex,
    const FontVariationSettings& settings) {
  if (AnyTrue(glyphIndex<0, glyphIndex> std::numeric_limits<uint16_t>::max())) {
    return std::nullopt;
  }
  const auto instance = ReadVariationInstance(manager, font, settings);
  if (!instance || !DecodeVariableTrueTypeGlyph(manager, font, glyphIndex, *instance)) {
    return std::nullopt;
  }
  return VariableHorizontalAdvanceDeltaForInstance(manager, font, glyphIndex, *instance);
}

std::optional<Path> DecodeCoherentVariableTrueTypeOutline(const FontManager& manager,
                                                          FontHandle font, int glyphIndex,
                                                          float scale,
                                                          const FontVariationSettings& settings) {
  if (AnyTrue(glyphIndex<0, glyphIndex> std::numeric_limits<uint16_t>::max(), !std::isfinite(scale),
              scale <= 0.0f)) {
    return std::nullopt;
  }
  const auto instance = ReadVariationInstance(manager, font, settings);
  const auto glyph =
      instance ? DecodeVariableTrueTypeGlyph(manager, font, glyphIndex, *instance) : std::nullopt;
  if (!glyph || !VariableHorizontalAdvanceDeltaForInstance(manager, font, glyphIndex, *instance)) {
    return std::nullopt;
  }
  return BuildPath(*glyph, scale);
}

std::optional<FontManager::GlyphOutlineComplexity> CoherentVariableGlyphOutlineComplexity(
    const FontManager& manager, FontHandle font, int glyphIndex,
    const FontVariationSettings& settings) {
  if (AnyTrue(glyphIndex<0, glyphIndex> std::numeric_limits<uint16_t>::max())) {
    return std::nullopt;
  }
  const auto instance = ReadVariationInstance(manager, font, settings);
  if (!instance ||
      !VariableHorizontalAdvanceDeltaForInstance(manager, font, glyphIndex, *instance)) {
    return std::nullopt;
  }
  return VariableGlyphOutlineComplexityForInstance(manager, font, glyphIndex, *instance);
}

std::optional<FontVariationWork> MeasureFontVariationWork(const FontManager& manager,
                                                          FontHandle font) {
  const auto change = AvarWork(manager.sfntTable(font, "avar"));
  const auto fontMetrics = MvarWork(manager.sfntTable(font, "MVAR"));
  const auto horizontal = GlyphMetricsWork(manager.sfntTable(font, "HVAR"));
  const auto vertical = GlyphMetricsWork(manager.sfntTable(font, "VVAR"));
  if (AnyTrue(!change, !fontMetrics, !horizontal, !vertical) ||
      *change + *fontMetrics > fonts::kMaximumGlyphOutlineWork) {
    return std::nullopt;
  }
  return FontVariationWork{.coordinateChange = static_cast<std::size_t>(*change + *fontMetrics),
                           .glyphMetrics = static_cast<std::size_t>(*horizontal + *vertical)};
}

std::optional<std::size_t> VariableGlyphLoadWork(const FontManager& manager, FontHandle font,
                                                 int glyphIndex,
                                                 std::span<const std::int32_t> normalized,
                                                 std::size_t metricsWork) {
  const auto gvarTable = manager.sfntTable(font, "gvar");
  if (!gvarTable) {
    return 0;
  }
  const auto glyf = manager.sfntTable(font, "glyf");
  const auto loca = manager.sfntTable(font, "loca");
  const auto head = manager.sfntTable(font, "head");
  const Reader gvar(*gvarTable);
  const auto header = ReadGvarHeader(gvar, normalized.size());
  if (AnyTrue(glyphIndex < 0, !glyf, !loca, !head, !header)) {
    return std::nullopt;
  }
  return GlyphLoadWork(gvar, *header, *glyf, *loca, *head, normalized, metricsWork)
      .measure(static_cast<uint32_t>(glyphIndex));
}

}  // namespace donner::svg
