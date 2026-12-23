#include "donner/base/fonts/FontVariationProfile.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string>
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

FontVariationProfile Profile(std::vector<Table> tables) {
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
  const auto sfnt = SfntFont::Validate(font);
  if (!sfnt) {
    ADD_FAILURE() << "The test font is not a valid sfnt";
    return {};
  }
  return ProfileFontVariations(font, *sfnt);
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

TEST(FontVariationProfile, StaticFontHasNoVariationWork) {
  const auto profile = Profile({{"cvar", {0, 1}}});
  EXPECT_THAT(profile.instanceSteps, testing::Eq(0u));
  EXPECT_THAT(profile.hiddenTables, testing::Eq(0u));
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
  // One region takes 24 bytes. Each subtable takes 44 bytes and one for each item.
  const auto profile = [](std::size_t lastItems) {
    std::vector<Subtable> subtables(63, {.items = 65535});
    subtables.push_back({.items = lastItems});
    return Profile({Fvar(1), Hvar(Store(1, 1, subtables))});
  };
  constexpr std::size_t kLastItems = 4 * 1024 * 1024 - 24 - 64 * 44 - 63 * 65535;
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
    return Profile({Fvar(1), Hvar(Store(1, 1, {{}}), map), {"glyf", Bytes(otherBytes)}});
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
  EXPECT_THAT(valid.hiddenTables, testing::Eq(0u));
  EXPECT_THAT(valid.instanceSteps, testing::Eq(9u));
  EXPECT_THAT(valid.glyphMetricSteps, testing::Eq(3u));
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
