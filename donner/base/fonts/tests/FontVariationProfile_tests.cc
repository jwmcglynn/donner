#include "donner/base/fonts/FontVariationProfile.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace donner::fonts {
namespace {

using Bytes = std::vector<uint8_t>;

void Append16(Bytes& bytes, std::size_t value) {
  bytes.push_back(static_cast<uint8_t>(value >> 8));
  bytes.push_back(static_cast<uint8_t>(value));
}

void Append32(Bytes& bytes, std::size_t value) {
  Append16(bytes, (value >> 16) & 0xffff);
  Append16(bytes, value & 0xffff);
}

void Append(Bytes& bytes, const Bytes& other) {
  bytes.insert(bytes.end(), other.begin(), other.end());
}

struct Table {
  std::string tag;
  Bytes data;
};

struct Result : FontVariationProfile {
  Bytes font;  ///< Font without the cleared bytes.

  bool hides(std::string_view tag) const {
    const auto table = SfntFont::Validate(font)->findTable(font, tag);
    return table && table->empty();
  }

  /// 32-bit field of a table after clearing.
  std::size_t field(std::string_view tag, std::size_t offset) const {
    const auto bytes = SfntFont::Validate(font)->findTable(font, tag)->subspan(offset, 4);
    return std::size_t{bytes[0]} << 24 | bytes[1] << 16 | bytes[2] << 8 | bytes[3];
  }
};

Bytes MakeFont(std::vector<Table> tables) {
  std::sort(tables.begin(), tables.end(),
            [](const Table& a, const Table& b) { return a.tag < b.tag; });
  Bytes font = {0, 1, 0, 0};
  Append16(font, tables.size());
  font.resize(12, 0);
  std::size_t offset = 12 + tables.size() * 16;
  for (const Table& table : tables) {
    font.insert(font.end(), table.tag.begin(), table.tag.end());
    Append32(font, 0);
    Append32(font, offset);
    Append32(font, table.data.size());
    offset += (table.data.size() + 3) & ~std::size_t{3};
  }
  for (const Table& table : tables) {
    Append(font, table.data);
    font.resize((font.size() + 3) & ~std::size_t{3}, 0);
  }
  return font;
}

Result ProfileFont(Bytes font) {
  const auto sfnt = SfntFont::Validate(font);
  if (!sfnt) {
    ADD_FAILURE() << "The test font is not a valid sfnt";
    return {};
  }
  Result result{ProfileFontVariations(font, *sfnt), std::move(font)};
  for (const auto& [offset, length] : result.cleared) {
    std::fill_n(result.font.begin() + static_cast<std::ptrdiff_t>(offset), length, uint8_t{0});
  }
  return result;
}

Result Profile(std::vector<Table> tables) {
  return ProfileFont(MakeFont(std::move(tables)));
}

Table Fvar(std::size_t axes, std::size_t instances = 0) {
  Bytes data;
  Append32(data, 0x00010000);
  Append16(data, 16);
  Append16(data, 2);
  Append16(data, axes);
  Append16(data, 20);
  Append16(data, instances);
  Append16(data, 4 + axes * 4);
  data.resize(16 + axes * 20 + instances * (4 + axes * 4), 0);
  return {"fvar", std::move(data)};
}

struct Subtable {
  std::size_t rowRegions = 1;
  std::size_t items = 1;
  /// Whether to point at the data of the subtable before it.
  bool shared = false;
};

/// ItemVariationStore whose deltas take one byte for each region of a row.
Bytes Store(std::size_t axes, std::size_t regions, const std::vector<Subtable>& subtables) {
  Bytes store;
  const std::size_t regionList = 8 + subtables.size() * 4;
  Append16(store, 1);
  Append32(store, regionList);
  Append16(store, subtables.size());
  Bytes data;
  const std::size_t dataStart = regionList + 4 + regions * axes * 6;
  std::size_t last = 0;
  for (const Subtable& subtable : subtables) {
    if (!subtable.shared) {
      last = dataStart + data.size();
      Append16(data, subtable.items);
      Append16(data, 0);
      Append16(data, subtable.rowRegions);
      data.resize(data.size() + subtable.rowRegions * (2 + subtable.items), 0);
    }
    Append32(store, last);
  }
  Append16(store, axes);
  Append16(store, regions);
  store.resize(dataStart, 0);
  Append(store, data);
  return store;
}

Table Avar(const std::vector<std::size_t>& mappings, const std::optional<Bytes>& store = {}) {
  Bytes data;
  Append32(data, store ? 0x00020000 : 0x00010000);
  Append32(data, mappings.size());
  for (const std::size_t count : mappings) {
    Append16(data, count);
    data.resize(data.size() + count * 4, 0);
  }
  if (store) {
    Append32(data, 0);
    Append32(data, data.size() + 4);
    Append(data, *store);
  }
  return {"avar", std::move(data)};
}

Table Mvar(std::size_t records, const Bytes& store) {
  Bytes data;
  Append32(data, 0x00010000);
  Append16(data, 0);
  Append16(data, 8);
  Append16(data, records);
  Append16(data, store.empty() ? 0 : 12 + records * 8);
  data.resize(12 + records * 8, 0);
  Append(data, store);
  return {"MVAR", std::move(data)};
}

Table Hvar(const Bytes& store, const Bytes& map = {}) {
  Bytes data;
  Append32(data, 0x00010000);
  Append32(data, store.empty() ? 0 : 20);
  Append32(data, map.empty() ? 0 : 20 + store.size());
  data.resize(20, 0);
  Append(data, store);
  Append(data, map);
  return {"HVAR", std::move(data)};
}

constexpr std::size_t kFeatureVariationsField = 10;
constexpr std::size_t kFeatureVariationsStart = 14;  ///< Where \ref Features puts them.
constexpr std::size_t kStoreField = 14;

/// Condition on an axis range.
Bytes AxisCondition() {
  return {0, 1, 0, 0, 0, 0, 0x40, 0};
}

/// Condition that holds when all of \p count copies of one condition hold.
Bytes NestedCondition(std::size_t count, const Bytes& nested) {
  Bytes data = {0, 3, static_cast<uint8_t>(count)};
  for (std::size_t index = 0; index < count; ++index) {
    data.push_back(0);
    Append16(data, 3 + count * 3);
  }
  Append(data, nested);
  return data;
}

/// `GSUB` or `GPOS` whose \p records share a set with \p conditions copies of \p condition and one
/// substitution.
Table Features(std::string tag, std::size_t records, std::size_t conditions,
               const Bytes& condition = AxisCondition(), std::size_t minorVersion = 0) {
  Bytes data;
  Append32(data, 0x00010001);
  data.resize(kFeatureVariationsField, 0);
  Append32(data, kFeatureVariationsStart);
  Append16(data, 1);
  Append16(data, minorVersion);
  Append32(data, records);
  const std::size_t substitutions = 8 + records * 8;
  constexpr std::size_t kSubstitutionsSize = 12;
  for (std::size_t record = 0; record < records; ++record) {
    Append32(data, substitutions + kSubstitutionsSize);
    Append32(data, substitutions);
  }
  Append32(data, 0x00010000);
  Append16(data, 1);
  data.resize(data.size() + 6, 0);
  Append16(data, conditions);
  for (std::size_t index = 0; index < conditions; ++index) {
    Append32(data, 2 + conditions * 4);
  }
  Append(data, condition);
  return {std::move(tag), std::move(data)};
}

Table Gdef(const Bytes& store) {
  Bytes data;
  Append32(data, 0x00010003);
  Append16(data, 0x1234);  // Glyph classes, which must stay.
  data.resize(kStoreField, 0);
  Append32(data, 18);
  Append(data, store);
  return {"GDEF", std::move(data)};
}

/// `CFF2` with a top dictionary and a store at \p offset.
Table Cff2(const Bytes& dictionary, std::size_t offset, const Bytes& store) {
  Bytes data = {2, 0, 5};
  Append16(data, dictionary.size());
  Append(data, dictionary);
  data.resize(offset, 0);
  Append16(data, store.size());
  Append(data, store);
  return {"CFF2", std::move(data)};
}

/// `CFF2` whose top dictionary points at \p store.
Table Cff2(const Bytes& store) {
  return Cff2({29, 0, 0, 0, 11, 24}, 11, store);
}

TEST(FontVariationProfile, StaticFontHasNoVariationWork) {
  const auto profile = Profile({{"cvar", {0, 1}}});
  EXPECT_THAT(profile.instanceSteps, testing::Eq(0u));
  EXPECT_THAT(profile.cleared, testing::IsEmpty());
}

TEST(FontVariationProfile, LimitsAxes) {
  EXPECT_THAT(Profile({Fvar(32)}).canVary, testing::IsTrue());
  const auto over = Profile({Fvar(33)});
  EXPECT_THAT(over.canVary, testing::IsFalse());
  EXPECT_THAT(over.hides("fvar"), testing::IsTrue());
}

TEST(FontVariationProfile, LimitsNamedInstances) {
  EXPECT_THAT(Profile({Fvar(1, 1024)}).canVary, testing::IsTrue());
  EXPECT_THAT(Profile({Fvar(1, 1025)}).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, LimitsAxisMappings) {
  const auto within = Profile({Fvar(2), Avar({2000, 48})});
  EXPECT_THAT(within.canVary, testing::IsTrue());
  EXPECT_THAT(within.instanceSteps, testing::Eq(2048u));
  EXPECT_THAT(Profile({Fvar(2), Avar({2000, 49})}).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, LimitsMappingsOfAllNamedInstances) {
  EXPECT_THAT(Profile({Fvar(1, 64), Avar({1024})}).canVary, testing::IsTrue());
  EXPECT_THAT(Profile({Fvar(1, 64), Avar({1025})}).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, LimitsAxisMappingStore) {
  // Each of 8 axes reads a row of 32 regions, which each test 8 axes.
  const Bytes store = Store(8, 32, {{.rowRegions = 32, .items = 8}});
  const auto within = Profile({Fvar(8), Avar({0, 0, 0, 0, 0, 0, 0, 0}, store)});
  EXPECT_THAT(within.canVary, testing::IsTrue());
  EXPECT_THAT(within.instanceSteps, testing::Eq(2048u));
  EXPECT_THAT(Profile({Fvar(8), Avar({1, 0, 0, 0, 0, 0, 0, 0}, store)}).canVary,
              testing::IsFalse());
}

TEST(FontVariationProfile, LimitsFontWideMetrics) {
  // Each record counts once and tests 5 regions of 3 axes.
  const Bytes store = Store(3, 5, {{.rowRegions = 5}});
  const auto within = Profile({Fvar(3), Mvar(128, store)});
  EXPECT_THAT(within.canVary, testing::IsTrue());
  EXPECT_THAT(within.instanceSteps, testing::Eq(2048u));
  EXPECT_THAT(Profile({Fvar(3), Mvar(129, store)}).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, LimitsStoreSize) {
  // One region of one axis takes 40 bytes. Each subtable takes 44 bytes and one for each item.
  const auto profile = [](std::size_t lastItems) {
    std::vector<Subtable> subtables(63, {.items = 65535});
    subtables.push_back({.items = lastItems});
    return Profile({Fvar(1), Hvar(Store(1, 1, subtables))});
  };
  constexpr std::size_t kLastItems = 4 * 1024 * 1024 - 40 - 64 * 44 - 63 * 65535;
  EXPECT_THAT(profile(kLastItems).canVary, testing::IsTrue());
  EXPECT_THAT(profile(kLastItems + 1).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, LimitsStoreSizeRelativeToTheFont) {
  const auto profile = [](std::size_t shared) {
    std::vector<Subtable> subtables = {{.items = 60000}};
    subtables.resize(1 + shared, {.shared = true});
    return Profile({Fvar(1), Hvar(Store(1, 1, subtables))});
  };
  EXPECT_THAT(profile(3).canVary, testing::IsTrue());
  EXPECT_THAT(profile(4).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, CountsIndexMapsInTheStoreSize) {
  // One-byte entries take eight bytes when loaded, so a font that is mostly a map is over the
  // limit.
  const auto profile = [](std::size_t entries, std::size_t otherBytes) {
    Bytes map = {0, 0};
    Append16(map, entries);
    map.resize(map.size() + entries, 0);
    return Profile({Fvar(1), Hvar(Store(1, 1, {{}}), map), {"DATA", Bytes(otherBytes)}});
  };
  EXPECT_THAT(profile(40000, 40000).canVary, testing::IsTrue());
  EXPECT_THAT(profile(40000, 30000).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, HidesTableWithMalformedIndexMap) {
  const Bytes store = Store(1, 1, {{}});
  EXPECT_THAT(Profile({Fvar(1), Hvar(store, {0, 0, 0, 2, 0, 0})}).hides("HVAR"),
              testing::IsFalse());
  EXPECT_THAT(Profile({Fvar(1), Hvar(store, {0, 0, 0, 2, 0})}).hides("HVAR"), testing::IsTrue());
  EXPECT_THAT(Profile({Fvar(1), Hvar(store, {2, 0, 0, 2, 0, 0})}).hides("HVAR"), testing::IsTrue());
}

TEST(FontVariationProfile, HidesTablesThatHaveNoEffect) {
  const Bytes store = Store(2, 1, {{}});
  const auto profile = Profile({Fvar(2), Mvar(0, {}), Hvar({}), {"cvar", {0, 1, 0, 0}}});
  EXPECT_THAT(profile.canVary, testing::IsTrue());
  EXPECT_THAT(profile.hides("MVAR"), testing::IsTrue());
  EXPECT_THAT(profile.hides("HVAR"), testing::IsTrue());
  EXPECT_THAT(profile.hides("cvar"), testing::IsTrue());
  EXPECT_THAT(profile.hides("fvar"), testing::IsFalse());
  EXPECT_THAT(profile.hides("avar"), testing::IsFalse()) << "The font has no such table";

  const auto valid = Profile({Fvar(2), Avar({3, 3}), Mvar(1, store), Hvar(store)});
  EXPECT_THAT(valid.cleared, testing::IsEmpty());
  EXPECT_THAT(valid.instanceSteps, testing::Eq(9u));
  EXPECT_THAT(valid.glyphMetricSteps, testing::Eq(3u));
}

TEST(FontVariationProfile, LimitsFeatureVariations) {
  // Each record counts itself, one substitution and its conditions.
  const auto within = Profile({Fvar(1), Features("GSUB", 64, 6), Features("GPOS", 1, 510)});
  EXPECT_THAT(within.canVary, testing::IsTrue());
  EXPECT_THAT(within.cleared, testing::IsEmpty());
  EXPECT_THAT(within.shapingSteps, testing::Eq(2 * 1024u + 65 * 2));
  const auto over = Profile({Fvar(1), Features("GSUB", 64, 6), Features("GPOS", 1, 511)});
  EXPECT_THAT(over.canVary, testing::IsFalse());
  EXPECT_THAT(over.shapingSteps, testing::Eq(0u));
  EXPECT_THAT(over.hides("fvar"), testing::IsTrue());
  EXPECT_THAT(over.hides("GSUB"), testing::IsFalse());
  EXPECT_THAT(over.field("GSUB", kFeatureVariationsField), testing::Eq(0u));
  EXPECT_THAT(over.field("GPOS", kFeatureVariationsField), testing::Eq(0u));
}

TEST(FontVariationProfile, LimitsFeatureVariationPlans) {
  EXPECT_THAT(Profile({Fvar(1), Features("GSUB", 15, 1), Features("GPOS", 15, 1)}).canVary,
              testing::IsTrue());
  EXPECT_THAT(Profile({Fvar(1), Features("GSUB", 15, 1), Features("GPOS", 16, 1)}).canVary,
              testing::IsFalse());
}

TEST(FontVariationProfile, CountsNestedConditionsEachTimeTheyAreEvaluated) {
  // The record counts 3 steps, and each level of nesting multiplies the conditions by 9.
  const Bytes twoLevels = NestedCondition(9, NestedCondition(9, AxisCondition()));
  const auto within = Profile({Fvar(1), Features("GSUB", 1, 1, twoLevels)});
  EXPECT_THAT(within.canVary, testing::IsTrue());
  EXPECT_THAT(within.shapingSteps, testing::Eq(2 * (3 + 9 + 81u) + 2));
  Bytes manyLevels = AxisCondition();
  for (int level = 0; level < 200; ++level) {
    manyLevels = NestedCondition(16, manyLevels);
  }
  EXPECT_THAT(Profile({Fvar(1), Features("GSUB", 1, 1, manyLevels)}).canVary, testing::IsFalse());
}

TEST(FontVariationProfile, LimitsLayoutRegions) {
  EXPECT_THAT(Profile({Fvar(32), Gdef(Store(32, 64, {{}}))}).canVary, testing::IsTrue());
  EXPECT_THAT(Profile({Fvar(32), Gdef(Store(32, 65, {{}}))}).canVary, testing::IsFalse());
  const auto within = Profile({Fvar(1), Gdef(Store(1, 65, {{.rowRegions = 64}}))});
  EXPECT_THAT(within.canVary, testing::IsTrue());
  EXPECT_THAT(within.positionRegions, testing::Eq(64u));
  EXPECT_THAT(within.shapingSteps, testing::Eq(65u));
  const auto over = Profile({Fvar(1), Gdef(Store(1, 65, {{.rowRegions = 65}}))});
  EXPECT_THAT(over.canVary, testing::IsFalse());
  EXPECT_THAT(over.field("GDEF", kStoreField), testing::Eq(0u));
  EXPECT_THAT(over.field("GDEF", 4) >> 16, testing::Eq(0x1234u));
}

TEST(FontVariationProfile, StaticFontWithinTheLimitsIsNotChanged) {
  const auto within = Profile({Features("GSUB", 3, 2), Gdef(Store(1, 4, {{}}))});
  EXPECT_THAT(within.cleared, testing::IsEmpty());
  EXPECT_THAT(within.shapingSteps, testing::Eq(4 + 2 * 12 + 4u));
  const auto over = Profile({Features("GSUB", 256, 1)});
  EXPECT_THAT(over.field("GSUB", kFeatureVariationsField), testing::Eq(0u));
}

TEST(FontVariationProfile, ClearsMalformedLayoutVariationsOnly) {
  Table truncated = Features("GSUB", 2, 2);
  truncated.data.resize(40);
  const auto profile = Profile({Fvar(1), truncated, Gdef({0, 1})});
  EXPECT_THAT(profile.canVary, testing::IsTrue());
  EXPECT_THAT(profile.hides("fvar"), testing::IsFalse());
  EXPECT_THAT(profile.field("GSUB", kFeatureVariationsField), testing::Eq(0u));
  EXPECT_THAT(profile.field("GDEF", kStoreField), testing::Eq(0u));
}

TEST(FontVariationProfile, ClearsFeatureVariationsThatOverlapAHeader) {
  Table header = Features("GSUB", 1, 1);
  header.data[kFeatureVariationsField + 3] = 2;  // Bytes 2 to 9 are a list without records.
  EXPECT_THAT(Profile({header}).field("GSUB", kFeatureVariationsField), testing::Eq(0u));
  constexpr std::size_t kFirstRecord = kFeatureVariationsStart + 8;
  for (const std::size_t field : {kFirstRecord, kFirstRecord + 4}) {
    Table records = Features("GSUB", 1, 1);
    records.data[field + 3] = 2;
    EXPECT_THAT(Profile({records}).field("GSUB", kFeatureVariationsField), testing::Eq(0u))
        << "Offset at " << field;
  }
}

TEST(FontVariationProfile, IgnoresConditionsOfSingleLookups) {
  const auto profile = Profile({Fvar(1), Features("GSUB", 1, 1, AxisCondition(), 1)});
  EXPECT_THAT(profile.canVary, testing::IsTrue());
  EXPECT_THAT(profile.shapingSteps, testing::Eq(2 * 3 + 2u));
  EXPECT_THAT(profile.field("GSUB", kFeatureVariationsField), testing::Eq(kFeatureVariationsStart));
  EXPECT_THAT(profile.field("GSUB", kFeatureVariationsStart), testing::Eq(0x00010000u));
}

TEST(FontVariationProfile, ClearsFeatureVariationsWhoseVersionIsShared) {
  Bytes font = MakeFont({Fvar(1), Features("GPOS", 1, 1, AxisCondition(), 1), {"name", Bytes(4)}});
  // Point `name`, the last record, at the version, which is in the first table.
  constexpr std::size_t kFirstOffset = 12 + 8;
  constexpr std::size_t kLastOffset = 12 + 2 * 16 + 8;
  std::copy_n(font.begin() + kFirstOffset, 4, font.begin() + kLastOffset);
  font[kLastOffset + 3] += static_cast<uint8_t>(kFeatureVariationsStart);
  const auto profile = ProfileFont(std::move(font));
  EXPECT_THAT(profile.hides("GPOS"), testing::IsFalse());
  EXPECT_THAT(profile.field("GPOS", kFeatureVariationsField), testing::Eq(0u));
  EXPECT_THAT(profile.field("name", 0), testing::Eq(0x00010001u));
}

TEST(FontVariationProfile, RemovesLayoutTableThatSharesTheClearedBytes) {
  Bytes font = MakeFont({Fvar(1), Features("GPOS", 1, 1, AxisCondition(), 1), {"name", Bytes(4)}});
  // Point `name`, the last record, at the start of `GPOS`, the first one.
  constexpr std::size_t kFirstRecord = 12;
  constexpr std::size_t kLastRecord = 12 + 2 * 16;
  std::copy_n(font.begin() + kFirstRecord + 8, 8, font.begin() + kLastRecord + 8);
  const auto profile = ProfileFont(std::move(font));
  EXPECT_THAT(profile.hides("GPOS"), testing::IsTrue());
  EXPECT_THAT(profile.field("name", kFeatureVariationsField), testing::Eq(14u));
}

TEST(FontVariationProfile, HidesColorVariations) {
  Bytes color = {0, 1};
  color.resize(30, 0);
  Append32(color, 34);
  EXPECT_THAT(Profile({Fvar(1), {"COLR", color}}).hides("COLR"), testing::IsTrue());
  color[33] = 0;
  EXPECT_THAT(Profile({Fvar(1), {"COLR", color}}).hides("COLR"), testing::IsFalse());
}

TEST(FontVariationProfile, LimitsOutlineStoreSize) {
  EXPECT_THAT(Profile({Cff2(Store(2, 3, {{.rowRegions = 3}}))}).cleared, testing::IsEmpty());
  std::vector<Subtable> shared = {{.rowRegions = 500}};
  shared.resize(100, {.shared = true});
  EXPECT_THAT(Profile({Cff2(Store(1, 500, shared))}).hides("CFF2"), testing::IsTrue());
}

TEST(FontVariationProfile, FindsOutlineStoreOffsetInEachIntegerForm) {
  // A store that is over the limit shows that the offset was found.
  std::vector<Subtable> shared = {{.rowRegions = 500, .items = 10}};
  shared.resize(100, {.shared = true});
  const Bytes within = Store(1, 500, {{.rowRegions = 500, .items = 10}});
  const Bytes over = Store(1, 500, shared);
  struct Form {
    Bytes dictionary;
    std::size_t offset;
  };
  for (const Form& form : {
           Form{{139 + 64, 24}, 64},
           Form{{247, 92, 24}, 200},
           Form{{28, 0, 64, 24}, 64},
           Form{{29, 0, 0, 0, 64, 24}, 64},
           Form{{30, 0x0a, 0x1f, 140, 12, 7, 150, 17, 139 + 64, 24, 150, 12, 36}, 64},
       }) {
    SCOPED_TRACE(testing::PrintToString(form.dictionary));
    EXPECT_THAT(Profile({Cff2(form.dictionary, form.offset, within)}).hides("CFF2"),
                testing::IsFalse());
    EXPECT_THAT(Profile({Cff2(form.dictionary, form.offset, over)}).hides("CFF2"),
                testing::IsTrue());
  }
}

TEST(FontVariationProfile, HidesOutlinesWithUnusualDictionary) {
  const Bytes store = Store(1, 1, {{}});
  constexpr uint8_t kOffset = 64;
  constexpr uint8_t kShort = 139 + kOffset;
  // The first is the number 5000, which is the offset of its store.
  EXPECT_THAT(Profile({Cff2({30, 0x50, 0x00, 0xff, 24}, 5000, store)}).hides("CFF2"),
              testing::IsTrue());
  for (const Bytes& dictionary : {
           Bytes{29, 0, 0, 0, kOffset, 139, 24},   // Two operands.
           Bytes{139, kShort, 24},                 // Two operands.
           Bytes{24},                              // No operand.
           Bytes{139, 24},                         // Zero.
           Bytes{251, 0, 24},                      // Negative.
           Bytes{28, 0xff, 0xff, 24},              // Negative.
           Bytes{29, 0xff, 0xff, 0xff, 0xff, 24},  // Negative.
           Bytes{27, kShort, 24},                  // Reserved.
           Bytes{31, kShort, 24},                  // Reserved.
           Bytes{255, kShort, 24},                 // Reserved.
           Bytes{140, 22, kShort, 24},             // Operator of another dictionary.
           Bytes{140, 12, 8, kShort, 24},          // Operator of another dictionary.
           Bytes{kShort, 24, kShort, 24},          // Two stores.
           Bytes{kShort, 24, 140},                 // Operand without an operator.
           Bytes{kShort, 24, 29, 0},               // Operand that passes the end.
           Bytes{kShort, 24, 140, 12},             // Operator that passes the end.
       }) {
    EXPECT_THAT(Profile({Cff2(dictionary, kOffset, store)}).hides("CFF2"), testing::IsTrue())
        << testing::PrintToString(dictionary);
  }
}

TEST(FontVariationProfile, HidesOutlinesWithUnusualHeader) {
  const Table valid = Cff2(Store(1, 1, {{}}));
  EXPECT_THAT(Profile({valid}).hides("CFF2"), testing::IsFalse());
  Table version = valid;
  version.data[0] = 1;
  EXPECT_THAT(Profile({version}).hides("CFF2"), testing::IsTrue());
  Table headerSize = valid;
  headerSize.data[2] = 4;
  EXPECT_THAT(Profile({headerSize}).hides("CFF2"), testing::IsTrue());
}

TEST(FontVariationProfile, HidesOutlinesWithMalformedStore) {
  EXPECT_THAT(Profile({Cff2(Store(1, 2, {{.rowRegions = 2}}))}).hides("CFF2"), testing::IsFalse());
  EXPECT_THAT(Profile({Cff2(Store(1, 2, {{.rowRegions = 3}}))}).hides("CFF2"), testing::IsTrue())
      << "A row has more regions than the list";
  EXPECT_THAT(Profile({Cff2(Store(0, 2, {{}}))}).hides("CFF2"), testing::IsTrue())
      << "The regions have no axes";
}

TEST(FontVariationProfile, HidesMalformedTablesOnly) {
  const Bytes otherAxes = Store(3, 1, {{}});
  Table truncated = Avar({3, 3});
  truncated.data.resize(truncated.data.size() - 1);
  const auto profile = Profile({Fvar(2), truncated, Mvar(1, otherAxes), Hvar(otherAxes)});
  EXPECT_THAT(profile.canVary, testing::IsTrue());
  EXPECT_THAT(profile.hides("avar"), testing::IsTrue());
  EXPECT_THAT(profile.hides("MVAR"), testing::IsTrue());
  EXPECT_THAT(profile.hides("HVAR"), testing::IsTrue());
  EXPECT_THAT(profile.instanceSteps, testing::Eq(0u));
}

}  // namespace
}  // namespace donner::fonts
