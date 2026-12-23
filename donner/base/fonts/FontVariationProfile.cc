#include "donner/base/fonts/FontVariationProfile.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace donner::fonts {
namespace {

/// Bounds-checked big-endian reads from one table.
class TableReader {
public:
  explicit TableReader(std::span<const uint8_t> data) : data_(data) {}

  std::optional<std::uint32_t> u8(std::size_t offset) const { return read(offset, 1); }
  std::optional<std::uint32_t> u24(std::size_t offset) const { return read(offset, 3); }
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
  std::uint64_t regionSteps = 0;          ///< Axes of all regions.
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
  if (axisCount == 0 || table.u16(offset) != axisCount || !count ||
      !table.contains(offset + 4, std::uint64_t{*count} * axisCount * 6)) {
    return std::nullopt;
  }
  return count;
}

/// Reads the store at \p offset, or returns nullopt when it is missing or malformed.
std::optional<StoreCost> ReadStore(const TableReader& table, std::size_t offset,
                                   std::uint32_t axisCount) {
  constexpr std::uint64_t kRegionBytes = 16;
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
  cost.regionSteps = std::uint64_t{*regionCount} * axisCount;
  cost.bytes = *regionCount * kRegionBytes + cost.regionSteps * kRegionAxisBytes;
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

/// Reads the top dictionary of a `CFF2` table. Accepts only the operators that the table defines
/// and operands with one meaning, so that the text library finds the same variation store.
class Cff2TopDictReader {
public:
  explicit Cff2TopDictReader(const TableReader& table) : table_(table) {}

  /// Returns the offset of the variation store, zero when there is none, or nullopt when the
  /// dictionary is malformed.
  std::optional<std::size_t> readStoreOffset() {
    constexpr std::uint32_t kHeaderSize = 5;
    const std::uint32_t headerSize = table_.u8(2).value_or(0);
    const std::uint32_t length = table_.u16(3).value_or(0);
    if (table_.u8(0) != 2u || headerSize < kHeaderSize || !table_.contains(headerSize, length)) {
      return std::nullopt;
    }
    cursor_ = headerSize;
    const std::size_t end = cursor_ + length;
    while (cursor_ < end) {
      const std::uint32_t first = table_.u8(cursor_).value_or(0);
      if (!(IsOperand(first) ? readOperand(first) : readOperator(first))) {
        return std::nullopt;
      }
    }
    return cursor_ == end && operands_ == 0 ? std::optional(store_) : std::nullopt;
  }

private:
  static constexpr std::uint32_t kInteger16 = 28;
  static constexpr std::uint32_t kInteger32 = 29;
  static constexpr std::uint32_t kReal = 30;

  static bool IsOperand(std::uint32_t first) {
    return first == kInteger16 || first == kInteger32 || first == kReal ||
           (first >= 32 && first <= 254);
  }

  bool readOperand(std::uint32_t first) {
    constexpr std::size_t kMaximumOperands = 513;
    ++operands_;
    return operands_ <= kMaximumOperands && (first == kReal ? readReal() : readInteger(first));
  }

  /// Skips a real number, which ends with a nibble of 15 and is never an offset.
  bool readReal() {
    operand_ = 0;
    ++cursor_;
    for (auto byte = table_.u8(cursor_); byte; byte = table_.u8(cursor_)) {
      ++cursor_;
      if ((*byte & 0xfu) == 0xfu || *byte >= 0xf0u) {
        return true;
      }
    }
    return false;
  }

  bool readInteger(std::uint32_t first) {
    if (first == kInteger16) {
      return setInteger(table_.u16(cursor_ + 1), 0x7fff, 3);
    }
    if (first == kInteger32) {
      return setInteger(table_.u32(cursor_ + 1), 0x7fffffff, 5);
    }
    if (first < 247) {
      return setInteger(first < 139 ? 0 : first - 139, 107, 1);
    }
    const auto low = table_.u8(cursor_ + 1);
    const std::uint32_t value = (first - 247) * 256 + low.value_or(0) + 108;
    return low && setInteger(value, 1131, 2);
  }

  /// Stores an operand of \p length bytes. A value over \p maximum is negative, which is never an
  /// offset.
  bool setInteger(std::optional<std::uint32_t> value, std::uint32_t maximum, std::size_t length) {
    operand_ = value && *value <= maximum ? *value : 0;
    cursor_ += length;
    return value.has_value();
  }

  bool readOperator(std::uint32_t first) {
    const std::size_t length = operatorLength(first);
    if (length == 0 || operands_ == 0 || (first == kVariationStore && !setStore())) {
      return false;
    }
    operands_ = 0;
    cursor_ += length;
    return true;
  }

  /// Uses the only operand as the offset of the variation store.
  bool setStore() {
    if (store_ != 0 || operands_ != 1 || operand_ == 0) {
      return false;
    }
    store_ = operand_;
    return true;
  }

  /// Returns zero for an operator that does not belong in this dictionary.
  std::size_t operatorLength(std::uint32_t first) const {
    constexpr std::uint32_t kCharStrings = 17;
    constexpr std::uint32_t kEscape = 12;
    // Font matrix, font dictionaries, and the selection of font dictionaries.
    constexpr std::array<std::uint32_t, 3> kEscaped = {7, 36, 37};
    if (first == kCharStrings || first == kVariationStore) {
      return 1;
    }
    const std::uint32_t second = table_.u8(cursor_ + 1).value_or(0);
    return first == kEscape && std::ranges::find(kEscaped, second) != kEscaped.end() ? 2 : 0;
  }

  static constexpr std::uint32_t kVariationStore = 24;

  const TableReader& table_;
  std::size_t cursor_ = 0;
  std::size_t operands_ = 0;  ///< Operands since the last operator.
  std::size_t operand_ = 0;   ///< Last operand, or zero when it cannot be an offset.
  std::size_t store_ = 0;
};

/// Cost of the variation store that opening a `CFF2` table loads.
std::optional<TableCost> ReadCff2(const TableReader& cff2, std::uint32_t /*axisCount*/) {
  const auto offset = Cff2TopDictReader(cff2).readStoreOffset();
  if (!offset || *offset == 0) {
    return offset ? std::optional(TableCost()) : std::nullopt;
  }
  // The store follows its own length.
  const std::size_t start = *offset + 2;
  const auto regionList = cff2.u32(start + 2);
  const auto axes = regionList ? cff2.u16(start + *regionList) : std::nullopt;
  const auto store = axes ? ReadStore(cff2, start, *axes) : std::nullopt;
  return store ? std::optional(TableCost{.bytes = store->bytes}) : std::nullopt;
}

/// Counts the work to evaluate the `FeatureVariations` of one layout table, and stops at the limit.
class FeatureVariationReader {
public:
  /// @param conditionValueSteps Steps for a condition that reads a varied value.
  FeatureVariationReader(const TableReader& table, std::size_t offset,
                         std::uint64_t conditionValueSteps)
      : table_(table), offset_(offset), conditionValueSteps_(conditionValueSteps) {}

  /// Returns false when the data is malformed. \ref steps is over the limit when it stopped early.
  bool read() {
    const auto count = table_.u32(offset_ + 4);
    if (table_.u16(offset_) != 1u || !count) {
      return false;
    }
    records_ = *count;
    recordsEnd_ = 8 + records_ * 8;
    for (std::size_t record = 0; record < records_ && within(); ++record) {
      const auto conditions = table_.u32(offset_ + 8 + record * 8);
      const auto substitutions = table_.u32(offset_ + 12 + record * 8);
      if (!conditions || !substitutions || !readConditionSet(*conditions) ||
          !readSubstitutions(*substitutions)) {
        return false;
      }
    }
    return true;
  }

  std::uint64_t records() const { return records_; }
  std::uint64_t steps() const { return steps_; }

private:
  bool within() const { return steps_ <= kMaximumFeatureVariationSteps; }

  /// Whether \p offset is inside the header or the records, whose version may be cleared.
  bool overlapsRecords(std::size_t offset) const { return offset != 0 && offset < recordsEnd_; }

  bool readSubstitutions(std::size_t offset) {
    if (overlapsRecords(offset)) {
      return false;
    }
    const auto count = offset == 0 ? 0u : table_.u16(offset_ + offset + 4);
    steps_ += 1 + count.value_or(0);
    return count.has_value();
  }

  bool readConditionSet(std::size_t offset) {
    if (offset == 0) {
      return true;
    }
    const std::size_t set = offset_ + offset;
    const auto count = table_.u16(set);
    if (!count || overlapsRecords(offset)) {
      return false;
    }
    steps_ += *count;
    for (std::size_t index = 0; index < *count && within(); ++index) {
      const auto condition = table_.u32(set + 2 + index * 4);
      if (!condition || !readConditions(set, *condition)) {
        return false;
      }
    }
    return true;
  }

  /// Visits a condition and those nested in it. Every visit has already been counted, so the limit
  /// bounds the list when conditions share data.
  bool readConditions(std::size_t base, std::size_t offset) {
    std::vector<std::size_t> pending;
    if (offset != 0) {
      pending.push_back(base + offset);
    }
    while (!pending.empty() && within()) {
      const std::size_t condition = pending.back();
      pending.pop_back();
      if (!readCondition(condition, pending)) {
        return false;
      }
    }
    return true;
  }

  bool readCondition(std::size_t condition, std::vector<std::size_t>& pending) {
    const auto format = table_.u16(condition);
    if (!format) {
      return false;
    }
    switch (*format) {
      case 2: steps_ += conditionValueSteps_; return true;
      case 3:
      case 4: return readNested(condition, 3, table_.u8(condition + 2), pending);
      case 5: return readNested(condition, 2, 1, pending);
      default: return true;
    }
  }

  /// Adds the \p count conditions whose offsets start at \p field of \p condition.
  bool readNested(std::size_t condition, std::size_t field, std::optional<std::uint32_t> count,
                  std::vector<std::size_t>& pending) {
    if (!count) {
      return false;
    }
    steps_ += *count;
    for (std::size_t index = 0; index < *count && within(); ++index) {
      const auto nested = table_.u24(condition + field + index * 3);
      if (!nested) {
        return false;
      }
      if (*nested != 0) {
        pending.push_back(condition + *nested);
      }
    }
    return true;
  }

  const TableReader& table_;
  std::size_t offset_;
  std::uint64_t conditionValueSteps_;
  std::uint64_t records_ = 0;
  std::uint64_t recordsEnd_ = 0;
  std::uint64_t steps_ = 0;
};

class Profiler {
public:
  Profiler(std::span<const uint8_t> data, const SfntFont& font) : data_(data), font_(font) {}

  FontVariationProfile run() {
    if (read("CFF2", ReadCff2, 0).bytes > maximumStoreBytes()) {
      clearTable("CFF2");
    }
    const bool layoutWithinLimits = readLayout();
    const auto fvar = font_.findTable(data_, "fvar");
    if (fvar && !(layoutWithinLimits && readInstances(TableReader(*fvar)))) {
      profile_.canVary = false;
      profile_.instanceSteps = 0;
      profile_.glyphMetricSteps = 0;
      clearTable("fvar");
      clearLayout();
    } else if (!layoutWithinLimits) {
      clearLayout();
    }
    return std::move(profile_);
  }

private:
  using ReadTable = std::optional<TableCost> (*)(const TableReader&, std::uint32_t);

  static constexpr std::array<std::string_view, 2> kFeatureTables = {"GSUB", "GPOS"};
  static constexpr std::size_t kFeatureVariationsField = 10;
  static constexpr std::size_t kLayoutHeaderSize = 14;  ///< Header of `GSUB` and `GPOS`.
  static constexpr std::size_t kStoreField = 14;

  std::uint64_t maximumStoreBytes() const {
    return std::min<std::uint64_t>(kMaximumVariationStoreBytes,
                                   std::uint64_t{data_.size()} * kMaximumVariationStoreGrowth);
  }

  /// Checks the tables that select and apply an instance. Returns false over a limit.
  bool readInstances(const TableReader& fvar) {
    const std::uint32_t axisCount = fvar.u16(8).value_or(0);
    const std::uint32_t instances = fvar.u16(12).value_or(0);
    if (axisCount == 0 || axisCount > kMaximumVariationAxes || instances > kMaximumNamedInstances) {
      return false;
    }
    const TableCost avar = read("avar", ReadAvar, axisCount);
    const TableCost mvar = read("MVAR", ReadMvar, axisCount);
    const TableCost hvar = read("HVAR", ReadGlyphMetrics, axisCount);
    const TableCost vvar = read("VVAR", ReadGlyphMetrics, axisCount);
    clearTable("cvar");
    clearColorVariations();
    profile_.instanceSteps = static_cast<std::size_t>(avar.steps + mvar.steps);
    profile_.glyphMetricSteps = static_cast<std::size_t>(hvar.steps + vvar.steps);
    return avar.steps + mvar.steps <= kMaximumInstanceSteps &&
           instances * avar.steps <= kMaximumNamedInstanceSteps &&
           avar.bytes + mvar.bytes + hvar.bytes + vvar.bytes <= maximumStoreBytes();
  }

  /// Variation store of `GDEF`, which shaping reads for `GPOS` values.
  struct LayoutStore {
    std::uint64_t regionSteps = 0;
    std::uint64_t rowRegions = 0;
    std::uint64_t rowSteps = 0;  ///< Steps to read a row without a cache of its regions.
  };

  LayoutStore readLayoutStore() {
    const auto gdef = font_.findTable(data_, "GDEF");
    const std::size_t offset = gdef ? layoutOffset(*gdef, 3, kStoreField) : 0;
    if (offset == 0) {
      return {};
    }
    const TableReader table(*gdef);
    const std::size_t regions = offset + table.u32(offset + 2).value_or(0);
    const std::uint32_t axisCount = table.u16(regions).value_or(0);
    const auto store = ReadStore(table, offset, axisCount);
    if (!store) {
      clearField("GDEF", kStoreField);
      return {};
    }
    return {.regionSteps = store->regionSteps,
            .rowRegions = store->largestRow(),
            .rowSteps = store->largestRow() * axisCount};
  }

  /// Checks the variation data of the layout tables, which shaping evaluates for static fonts too.
  /// Returns false over a limit.
  bool readLayout() {
    const LayoutStore store = readLayoutStore();
    std::uint64_t steps = 0;
    std::uint64_t plans = 1;
    for (const std::string_view tag : kFeatureTables) {
      steps += readFeatureVariations(tag, store.rowSteps, plans);
    }
    // The text library evaluates the conditions again when it makes a plan.
    profile_.shapingSteps =
        static_cast<std::size_t>(store.regionSteps + 2 * steps + (steps == 0 ? 0 : plans));
    profile_.positionRegions = static_cast<std::size_t>(store.rowRegions);
    return steps <= kMaximumFeatureVariationSteps && plans <= kMaximumFeatureVariationPlans &&
           store.regionSteps <= kMaximumLayoutRegionSteps &&
           store.rowRegions <= kMaximumLayoutRowRegions;
  }

  /// Returns the steps of one table, and multiplies \p plans by the outcomes that it can select.
  std::uint64_t readFeatureVariations(std::string_view tag, std::uint64_t conditionValueSteps,
                                      std::uint64_t& plans) {
    const auto data = font_.findTable(data_, tag);
    const std::size_t offset = data ? layoutOffset(*data, 1, kFeatureVariationsField) : 0;
    if (offset == 0) {
      return 0;
    }
    const TableReader table(*data);
    FeatureVariationReader variations(table, offset, conditionValueSteps);
    if (offset < kLayoutHeaderSize || !variations.read() ||
        !clearLookupConditions(tag, table, offset)) {
      clearField(tag, kFeatureVariationsField);
      return 0;
    }
    plans *= variations.records() + 1;
    return variations.steps();
  }

  /// Hides the conditions on single lookups that later minor versions add, which the limits do not
  /// cover, and keeps the substitutions. Returns false when another table shares the version.
  bool clearLookupConditions(std::string_view tag, const TableReader& table, std::size_t offset) {
    constexpr std::size_t kMinorVersionSize = 2;
    const std::size_t minorVersion = offset + 2;
    if (table.u16(minorVersion) == 0u) {
      return true;
    }
    return clearUnshared(tag, minorVersion, kMinorVersionSize);
  }

  /// Returns the offset at \p field of a layout table, or zero when its version has no such field.
  static std::size_t layoutOffset(std::span<const uint8_t> data, std::uint32_t minimumMinor,
                                  std::size_t field) {
    const TableReader table(data);
    return table.u16(0) == 1u && table.u16(2).value_or(0) >= minimumMinor
               ? table.u32(field).value_or(0)
               : 0;
  }

  void clearLayout() {
    profile_.shapingSteps = 0;
    profile_.positionRegions = 0;
    for (const std::string_view tag : kFeatureTables) {
      const auto table = font_.findTable(data_, tag);
      if (table && layoutOffset(*table, 1, kFeatureVariationsField) != 0) {
        clearField(tag, kFeatureVariationsField);
      }
    }
    const auto gdef = font_.findTable(data_, "GDEF");
    if (gdef && layoutOffset(*gdef, 3, kStoreField) != 0) {
      clearField("GDEF", kStoreField);
    }
  }

  /// Hides a `COLR` table with a variation store, which FreeType loads when it opens the face.
  void clearColorVariations() {
    constexpr std::size_t kColorStoreField = 30;
    const auto color = font_.findTable(data_, "COLR");
    if (color && TableReader(*color).u16(0).value_or(0) != 0 &&
        TableReader(*color).u32(kColorStoreField).value_or(0) != 0) {
      clearTable("COLR");
    }
  }

  /// Reads an optional table, or removes it when it is malformed.
  TableCost read(std::string_view tag, ReadTable readTable, std::uint32_t axisCount) {
    const auto table = font_.findTable(data_, tag);
    const auto cost = table ? readTable(TableReader(*table), axisCount) : std::nullopt;
    if (!cost) {
      clearTable(tag);
    }
    return cost.value_or(TableCost());
  }

  /// Clears the offset at \p field of a layout table. Removes the table when another table shares
  /// those bytes, since clearing them would change data that is already checked.
  void clearField(std::string_view tag, std::size_t field) {
    if (!clearUnshared(tag, field, 4)) {
      clearTable(tag);
    }
  }

  /// Clears \p length bytes at \p position of a table. Returns false, and clears nothing, when
  /// another table shares them.
  bool clearUnshared(std::string_view tag, std::size_t position, std::size_t length) {
    const auto table = font_.findTable(data_, tag);
    const std::size_t offset = static_cast<std::size_t>(table->data() - data_.data()) + position;
    std::size_t users = 0;
    forEachRecord([&](std::size_t record) {
      const std::size_t start = TableReader(data_).u32(record + 8).value_or(0);
      const std::size_t size = TableReader(data_).u32(record + kLengthField).value_or(0);
      users += start < offset + length && offset < start + size ? 1 : 0;
    });
    if (users > 1) {
      return false;
    }
    profile_.cleared.push_back({offset, length});
    return true;
  }

  /// Makes a table empty in the table directory, which the text libraries treat as missing.
  void clearTable(std::string_view tag) {
    const auto table = font_.findTable(data_, tag);
    if (!table || table->empty()) {
      return;
    }
    forEachRecord([&](std::size_t record) {
      if (TableReader(data_).u32(record) == SfntTag(tag)) {
        profile_.cleared.push_back({record + kLengthField, 4});
      }
    });
  }

  static constexpr std::size_t kLengthField = 12;

  /// Calls \p visit with the offset of each record in the table directory.
  template <typename Visit>
  void forEachRecord(Visit&& visit) const {
    constexpr std::size_t kHeaderSize = 12;
    constexpr std::size_t kRecordSize = 16;
    const std::uint32_t tables = TableReader(data_).u16(4).value_or(0);
    for (std::size_t index = 0; index < tables; ++index) {
      visit(kHeaderSize + index * kRecordSize);
    }
  }

  std::span<const uint8_t> data_;
  const SfntFont& font_;
  FontVariationProfile profile_;
};

}  // namespace

FontVariationProfile ProfileFontVariations(std::span<const uint8_t> data, const SfntFont& font) {
  return Profiler(data, font).run();
}

}  // namespace donner::fonts
