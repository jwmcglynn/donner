#include "donner/base/fonts/FontVariationProfile.h"

#include <algorithm>
#include <optional>
#include <vector>

namespace donner::fonts {
namespace {

/// Bounds-checked big-endian reads from one table.
class TableReader {
public:
  explicit TableReader(std::span<const uint8_t> data) : data_(data) {}

  std::optional<std::uint32_t> u16(std::size_t offset) const { return read(offset, 2); }
  std::optional<std::uint32_t> u32(std::size_t offset) const { return read(offset, 4); }

  bool contains(std::size_t offset, std::uint64_t length) const {
    return offset <= data_.size() && length <= data_.size() - offset;
  }

private:
  std::optional<std::uint32_t> read(std::size_t offset, std::size_t size) const {
    if (!contains(offset, size)) {
      return std::nullopt;
    }
    std::uint32_t value = 0;
    for (const uint8_t byte : data_.subspan(offset, size)) {
      value = (value << 8) | byte;
    }
    return value;
  }

  std::span<const uint8_t> data_;
};

/// Cost of an ItemVariationStore.
struct StoreCost {
  std::vector<std::uint32_t> rowRegions;  ///< Regions that a row of each subtable reads.
  std::uint64_t bytes = 0;                ///< Bytes that loading the store allocates.

  std::uint64_t largestRow() const {
    return rowRegions.empty() ? 0 : *std::max_element(rowRegions.begin(), rowRegions.end());
  }
};

/// Adds one subtable at \p offset to \p cost. Returns false when it is malformed.
bool AddSubtable(const TableReader& table, std::size_t offset, std::uint32_t regionCount,
                 StoreCost& cost) {
  constexpr std::uint64_t kSubtableBytes = 40;
  constexpr std::uint64_t kRegionIndexBytes = 4;
  const auto items = table.u16(offset);
  const auto words = table.u16(offset + 2);
  const auto regions = table.u16(offset + 4);
  if (!items || !words || !regions || (*words & 0x7fffu) > *regions || *regions > regionCount) {
    return false;
  }
  const std::uint64_t rowSize =
      std::uint64_t{(*words & 0x7fffu) + *regions} * ((*words & 0x8000u) != 0 ? 2 : 1);
  const std::uint64_t deltas = *items * rowSize;
  if (!table.contains(offset + 6, *regions * std::uint64_t{2} + deltas)) {
    return false;
  }
  cost.bytes += kSubtableBytes + *regions * kRegionIndexBytes + deltas;
  cost.rowRegions.push_back(*regions);
  return true;
}

/// Returns the number of regions in the list at \p offset, or nullopt when it is malformed.
std::optional<std::uint32_t> ReadRegionCount(const TableReader& table, std::size_t offset,
                                             std::uint32_t axisCount) {
  const auto count = table.u16(offset + 2);
  if (table.u16(offset) != axisCount || !count ||
      !table.contains(offset + 4, std::uint64_t{*count} * axisCount * 6)) {
    return std::nullopt;
  }
  return count;
}

/// Reads the store at \p offset, or returns nullopt when it is missing or malformed.
std::optional<StoreCost> ReadStore(const TableReader& table, std::size_t offset,
                                   std::uint32_t axisCount) {
  constexpr std::uint64_t kRegionAxisBytes = 24;
  if (offset == 0 || table.u16(offset) != 1u) {
    return std::nullopt;
  }
  const auto regionList = table.u32(offset + 2);
  const std::uint32_t subtables = table.u16(offset + 6).value_or(0);
  if (!regionList || subtables == 0) {
    return std::nullopt;
  }
  const auto regionCount = ReadRegionCount(table, offset + *regionList, axisCount);
  if (!regionCount) {
    return std::nullopt;
  }
  StoreCost cost;
  cost.bytes = std::uint64_t{*regionCount} * axisCount * kRegionAxisBytes;
  for (std::size_t index = 0; index < subtables; ++index) {
    const auto subtable = table.u32(offset + 8 + index * 4);
    if (!subtable || !AddSubtable(table, offset + *subtable, *regionCount, cost)) {
      return std::nullopt;
    }
  }
  return cost;
}

/// Bytes that loading the delta-set index map at \p offset allocates, or nullopt when the map is
/// malformed. An offset of zero is a missing map.
std::optional<std::uint64_t> IndexMapBytes(const TableReader& table, std::size_t offset) {
  constexpr std::uint64_t kEntryBytes = 8;
  if (offset == 0) {
    return 0;
  }
  // The first byte is the format, which sets the size of the count. The second has the entry size.
  const auto header = table.u16(offset);
  if (!header || *header >= 0x0200) {
    return std::nullopt;
  }
  const bool longCount = *header >= 0x0100;
  const auto count = longCount ? table.u32(offset + 2) : table.u16(offset + 2);
  const std::uint64_t entrySize = ((*header >> 4) & 3u) + 1;
  if (!count || !table.contains(offset + (longCount ? 6 : 4), *count * entrySize)) {
    return std::nullopt;
  }
  return *count * kEntryBytes;
}

/// Steps and loaded size of one optional table.
struct TableCost {
  std::uint64_t steps = 0;
  std::uint64_t bytes = 0;
};

/// Reads the offsets of the index map and variation store of `avar` version 2 at \p offset.
std::optional<TableCost> ReadAvarStore(const TableReader& avar, std::size_t offset,
                                       std::uint32_t axisCount) {
  const auto mapOffset = avar.u32(offset);
  const auto storeOffset = avar.u32(offset + 4);
  if (!mapOffset || !storeOffset) {
    return std::nullopt;
  }
  if (*mapOffset == 0 && *storeOffset == 0) {
    return TableCost();
  }
  const auto map = IndexMapBytes(avar, *mapOffset);
  const auto store = ReadStore(avar, *storeOffset, axisCount);
  if (!map || !store) {
    return std::nullopt;
  }
  // Each axis reads one row.
  return TableCost{.steps = axisCount * store->largestRow() * axisCount,
                   .bytes = store->bytes + *map};
}

std::optional<TableCost> ReadAvar(const TableReader& avar, std::uint32_t axisCount) {
  const auto version = avar.u32(0);
  if ((version != 0x00010000u && version != 0x00020000u) || avar.u32(4) != axisCount) {
    return std::nullopt;
  }
  std::uint64_t mappingCount = 0;
  std::size_t cursor = 8;
  for (std::uint32_t axis = 0; axis < axisCount; ++axis) {
    const auto mappings = avar.u16(cursor);
    if (!mappings || !avar.contains(cursor + 2, std::uint64_t{*mappings} * 4)) {
      return std::nullopt;
    }
    mappingCount += *mappings;
    cursor += 2 + std::size_t{*mappings} * 4;
  }
  auto cost = version == 0x00020000u ? ReadAvarStore(avar, cursor, axisCount)
                                     : std::optional<TableCost>(TableCost());
  if (cost) {
    cost->steps += mappingCount;
  }
  return cost;
}

std::optional<TableCost> ReadMvar(const TableReader& mvar, std::uint32_t axisCount) {
  const auto count = mvar.u16(8);
  const auto offset = mvar.u16(10);
  if (mvar.u16(0) != 1u || !count || *count == 0 || !offset ||
      !mvar.contains(12, std::uint64_t{*count} * 8)) {
    return std::nullopt;
  }
  const auto store = ReadStore(mvar, *offset, axisCount);
  if (!store) {
    return std::nullopt;
  }
  TableCost cost{.steps = *count, .bytes = store->bytes};
  for (std::size_t record = 0; record < *count; ++record) {
    // FreeType reads consecutive eight-byte records whatever record size the table declares.
    const std::size_t subtable = mvar.u16(12 + record * 8 + 4).value_or(0);
    if (subtable < store->rowRegions.size()) {
      cost.steps += std::uint64_t{store->rowRegions[subtable]} * axisCount;
    }
  }
  return cost;
}

/// Reads `HVAR` or `VVAR`. The steps are for the metrics of one glyph.
std::optional<TableCost> ReadGlyphMetrics(const TableReader& table, std::uint32_t axisCount) {
  const auto offset = table.u32(4);
  const auto store = offset ? ReadStore(table, *offset, axisCount) : std::nullopt;
  // The text libraries load only the advance map.
  const auto map = IndexMapBytes(table, table.u32(8).value_or(0));
  if (table.u16(0) != 1u || !store || !map) {
    return std::nullopt;
  }
  return TableCost{.steps = store->largestRow() * (axisCount + 1), .bytes = store->bytes + *map};
}

class Profiler {
public:
  Profiler(std::span<const uint8_t> data, const SfntFont& font) : data_(data), font_(font) {}

  FontVariationProfile run() {
    const auto fvar = font_.findTable(data_, "fvar");
    if (!fvar) {
      return profile_;
    }
    const TableReader reader(*fvar);
    const std::uint32_t axisCount = reader.u16(8).value_or(0);
    const std::uint32_t instances = reader.u16(12).value_or(0);
    if (axisCount == 0 || axisCount > kMaximumVariationAxes || instances > kMaximumNamedInstances) {
      return keepDefaultInstance();
    }
    const TableCost avar = read("avar", ReadAvar, axisCount);
    const TableCost mvar = read("MVAR", ReadMvar, axisCount);
    const TableCost hvar = read("HVAR", ReadGlyphMetrics, axisCount);
    const TableCost vvar = read("VVAR", ReadGlyphMetrics, axisCount);
    hide("cvar");
    const std::uint64_t bytes = avar.bytes + mvar.bytes + hvar.bytes + vvar.bytes;
    if (avar.steps + mvar.steps > kMaximumInstanceSteps ||
        instances * avar.steps > kMaximumNamedInstanceSteps ||
        bytes >
            std::min<std::uint64_t>(kMaximumVariationStoreBytes,
                                    std::uint64_t{data_.size()} * kMaximumVariationStoreGrowth)) {
      return keepDefaultInstance();
    }
    profile_.instanceSteps = static_cast<std::size_t>(avar.steps + mvar.steps);
    profile_.glyphMetricSteps = static_cast<std::size_t>(hvar.steps + vvar.steps);
    return profile_;
  }

private:
  using ReadTable = std::optional<TableCost> (*)(const TableReader&, std::uint32_t);

  /// Reads an optional table, or hides it when it is malformed.
  TableCost read(std::string_view tag, ReadTable readTable, std::uint32_t axisCount) {
    const auto table = font_.findTable(data_, tag);
    const auto cost = table ? readTable(TableReader(*table), axisCount) : std::nullopt;
    if (!cost) {
      hide(tag);
    }
    return cost.value_or(TableCost());
  }

  void hide(std::string_view tag) {
    const auto table = font_.findTable(data_, tag);
    if (table && !table->empty()) {
      const auto found = std::find(FontVariationProfile::kTables.begin(),
                                   FontVariationProfile::kTables.end(), tag);
      profile_.hiddenTables |=
          static_cast<std::uint8_t>(1u << (found - FontVariationProfile::kTables.begin()));
    }
  }

  FontVariationProfile keepDefaultInstance() {
    profile_ = FontVariationProfile{.canVary = false};
    hide("fvar");
    return profile_;
  }

  std::span<const uint8_t> data_;
  const SfntFont& font_;
  FontVariationProfile profile_;
};

}  // namespace

bool FontVariationProfile::hides(std::string_view tag) const {
  const auto found = std::find(kTables.begin(), kTables.end(), tag);
  return found != kTables.end() && ((hiddenTables >> (found - kTables.begin())) & 1u) != 0;
}

FontVariationProfile ProfileFontVariations(std::span<const uint8_t> data, const SfntFont& font) {
  return Profiler(data, font).run();
}

}  // namespace donner::fonts
