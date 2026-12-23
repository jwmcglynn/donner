#include "donner/svg/text/TextBackendSimple.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/tests/Runfiles.h"
#include "donner/svg/text/OpenTypeVariations.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"
#include "donner/svg/text/tests/VariableFontTestUtils.h"

namespace donner::svg {
namespace {

using ::testing::_;
using ::testing::AllOf;
using ::testing::DoubleEq;
using ::testing::DoubleNear;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::FloatEq;
using ::testing::Gt;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::SizeIs;

auto GlyphIndexIs(auto matcher) {
  return Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, matcher);
}

auto GlyphXAdvanceIs(auto matcher) {
  return Field("xAdvance", &TextBackend::ShapedGlyph::xAdvance, matcher);
}

auto GlyphYAdvanceIs(auto matcher) {
  return Field("yAdvance", &TextBackend::ShapedGlyph::yAdvance, matcher);
}

auto GlyphXKernIs(auto matcher) {
  return Field("xKern", &TextBackend::ShapedGlyph::xKern, matcher);
}

auto GlyphYKernIs(auto matcher) {
  return Field("yKern", &TextBackend::ShapedGlyph::yKern, matcher);
}

auto GlyphFontSizeScaleIs(auto matcher) {
  return Field("fontSizeScale", &TextBackend::ShapedGlyph::fontSizeScale, matcher);
}

std::vector<uint8_t> LoadVariableFontFixture() {
  const std::string path = Runfiles::instance().Rlocation(
      "third_party/resvg-test-suite/fonts/case-scoped/text/font-variation-settings/"
      "RobotoFlex.subset.ttf");
  std::ifstream file(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                              std::istreambuf_iterator<char>());
}

std::optional<std::size_t> FindSfntTableOffset(const std::vector<uint8_t>& font,
                                               std::string_view tag) {
  if (font.size() < 12 || tag.size() != 4) {
    return std::nullopt;
  }
  const std::size_t count = (static_cast<std::size_t>(font[4]) << 8) | font[5];
  if (count > (font.size() - 12) / 16) {
    return std::nullopt;
  }
  for (std::size_t table = 0; table < count; ++table) {
    const std::size_t record = 12 + table * 16;
    if (!std::equal(tag.begin(), tag.end(), font.begin() + record)) {
      continue;
    }
    const std::size_t offset = (static_cast<std::size_t>(font[record + 8]) << 24) |
                               (static_cast<std::size_t>(font[record + 9]) << 16) |
                               (static_cast<std::size_t>(font[record + 10]) << 8) |
                               font[record + 11];
    return offset < font.size() ? std::optional(offset) : std::nullopt;
  }
  return std::nullopt;
}

// -- Synthetic sfnt builder ---------------------------------------------------
// Builds a minimal TrueType font that stb_truetype accepts, with hand-authored
// metric tables so every table-derived value asserted below is deterministic.

void AppendBE16(std::vector<uint8_t>* out, uint16_t value) {
  out->push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
  out->push_back(static_cast<uint8_t>(value & 0xFF));
}

void AppendBE32(std::vector<uint8_t>* out, uint32_t value) {
  out->push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
  out->push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
  out->push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
  out->push_back(static_cast<uint8_t>(value & 0xFF));
}

void WriteBE16(std::vector<uint8_t>* out, size_t offset, uint16_t value) {
  (*out)[offset + 0] = static_cast<uint8_t>((value >> 8) & 0xFF);
  (*out)[offset + 1] = static_cast<uint8_t>(value & 0xFF);
}

void WriteBE32(std::vector<uint8_t>* out, size_t offset, uint32_t value) {
  (*out)[offset + 0] = static_cast<uint8_t>((value >> 24) & 0xFF);
  (*out)[offset + 1] = static_cast<uint8_t>((value >> 16) & 0xFF);
  (*out)[offset + 2] = static_cast<uint8_t>((value >> 8) & 0xFF);
  (*out)[offset + 3] = static_cast<uint8_t>(value & 0xFF);
}

struct TableSpec {
  std::string_view tag;
  std::vector<uint8_t> data;
};

/// Assemble an sfnt binary with sequentially packed, 4-byte-aligned tables.
std::vector<uint8_t> MakeSfnt(const std::vector<TableSpec>& tables) {
  std::vector<uint8_t> data;
  AppendBE32(&data, 0x00010000);
  AppendBE16(&data, static_cast<uint16_t>(tables.size()));
  AppendBE16(&data, 0);
  AppendBE16(&data, 0);
  AppendBE16(&data, 0);

  size_t offset = 12 + tables.size() * 16;
  for (const TableSpec& table : tables) {
    EXPECT_EQ(table.tag.size(), 4u);
    data.push_back(static_cast<uint8_t>(table.tag[0]));
    data.push_back(static_cast<uint8_t>(table.tag[1]));
    data.push_back(static_cast<uint8_t>(table.tag[2]));
    data.push_back(static_cast<uint8_t>(table.tag[3]));
    AppendBE32(&data, 0);  // Checksum (unchecked by stb_truetype).
    AppendBE32(&data, static_cast<uint32_t>(offset));
    AppendBE32(&data, static_cast<uint32_t>(table.data.size()));
    offset += (table.data.size() + 3) & ~size_t{3};
  }

  for (const TableSpec& table : tables) {
    data.insert(data.end(), table.data.begin(), table.data.end());
    while (data.size() % 4 != 0) {
      data.push_back(0);
    }
  }
  return data;
}

std::vector<uint8_t> HeadTable(uint16_t unitsPerEm) {
  std::vector<uint8_t> table(54, 0);
  WriteBE16(&table, 18, unitsPerEm);
  // indexToLocFormat at offset 50 stays 0 (short loca offsets).
  return table;
}

std::vector<uint8_t> HheaTable(int16_t ascent, int16_t descent, int16_t lineGap,
                               uint16_t numHMetrics) {
  std::vector<uint8_t> table(36, 0);
  WriteBE16(&table, 4, static_cast<uint16_t>(ascent));
  WriteBE16(&table, 6, static_cast<uint16_t>(descent));
  WriteBE16(&table, 8, static_cast<uint16_t>(lineGap));
  WriteBE16(&table, 34, numHMetrics);
  return table;
}

std::vector<uint8_t> MaxpTable(uint16_t numGlyphs) {
  std::vector<uint8_t> table;
  AppendBE32(&table, 0x00005000);
  AppendBE16(&table, numGlyphs);
  return table;
}

std::vector<uint8_t> HmtxTable(const std::vector<uint16_t>& advances) {
  std::vector<uint8_t> table;
  for (const uint16_t advance : advances) {
    AppendBE16(&table, advance);
    AppendBE16(&table, 0);  // Left side bearing.
  }
  return table;
}

std::vector<uint8_t> FvarWeightTable() {
  std::vector<uint8_t> table;
  AppendBE16(&table, 1);            // Major version.
  AppendBE16(&table, 0);            // Minor version.
  AppendBE16(&table, 16);           // Axis array offset.
  AppendBE16(&table, 2);            // Reserved count field.
  AppendBE16(&table, 1);            // Axis count.
  AppendBE16(&table, 20);           // Axis record size.
  AppendBE16(&table, 0);            // Instance count.
  AppendBE16(&table, 8);            // Instance record size.
  AppendBE32(&table, 0x77676874u);  // `wght`.
  AppendBE32(&table, 100u << 16);
  AppendBE32(&table, 400u << 16);
  AppendBE32(&table, 900u << 16);
  AppendBE16(&table, 0);    // Flags.
  AppendBE16(&table, 256);  // Name ID.
  return table;
}

struct VariationRegion {
  uint16_t start = 0;
  uint16_t peak = 0x4000;
  uint16_t end = 0x4000;
};

/// Appends a one-axis store whose delta rows 0 and 1 hold 0 and 1000 for one region.
void AppendWeightVariationStore(std::vector<uint8_t>* table, bool longWords,
                                VariationRegion region) {
  AppendBE16(table, 1);                       // Item variation store format.
  AppendBE32(table, 12);                      // Variation region list offset from the store.
  AppendBE16(table, 1);                       // Item variation data count.
  AppendBE32(table, 22);                      // Item variation data offset from the store.
  AppendBE16(table, 1);                       // Region axis count.
  AppendBE16(table, 1);                       // Region count.
  AppendBE16(table, region.start);            // Region start coordinate.
  AppendBE16(table, region.peak);             // Region peak coordinate.
  AppendBE16(table, region.end);              // Region end coordinate.
  AppendBE16(table, 2);                       // Item count, one row for each glyph.
  AppendBE16(table, longWords ? 0x8001 : 1);  // One wide delta with optional LONG_WORDS.
  AppendBE16(table, 1);                       // Region index count.
  AppendBE16(table, 0);                       // Region index.
  if (longWords) {
    AppendBE32(table, 0);
    AppendBE32(table, 1000);
  } else {
    AppendBE16(table, 0);
    AppendBE16(table, 1000);
  }
}

std::vector<uint8_t> HvarWeightTable(bool longWords, bool formatOneMap,
                                     VariationRegion region = {}) {
  std::vector<uint8_t> table(20, 0);
  WriteBE16(&table, 0, 1);   // Major version.
  WriteBE32(&table, 4, 20);  // Item variation store offset.
  AppendWeightVariationStore(&table, longWords, region);
  if (formatOneMap) {
    WriteBE32(&table, 8, static_cast<uint32_t>(table.size()));
    table.push_back(1);  // DeltaSetIndexMap format 1.
    table.push_back(0);  // One-byte entries with one inner-index bit.
    AppendBE32(&table, 2);
    table.push_back(0);
    table.push_back(1);
  }
  return table;
}

/// HVAR whose advance map gives every glyph one packed (outer << 16 | inner) delta-set index.
std::vector<uint8_t> HvarMappedTable(uint32_t index) {
  std::vector<uint8_t> table = HvarWeightTable(/*longWords=*/false, /*formatOneMap=*/false);
  WriteBE32(&table, 8, static_cast<uint32_t>(table.size()));
  table.push_back(0);     // DeltaSetIndexMap format 0.
  table.push_back(0x3f);  // Four-byte entries with sixteen inner-index bits.
  AppendBE16(&table, 1);
  AppendBE32(&table, index);
  return table;
}

std::vector<uint8_t> AvarTable(const std::vector<std::pair<uint16_t, uint16_t>>& mappings) {
  std::vector<uint8_t> table;
  AppendBE16(&table, 1);  // Major version.
  AppendBE16(&table, 0);  // Minor version.
  AppendBE16(&table, 0);  // Reserved.
  AppendBE16(&table, 1);  // Axis count.
  AppendBE16(&table, static_cast<uint16_t>(mappings.size()));
  for (const auto& [from, to] : mappings) {
    AppendBE16(&table, from);
    AppendBE16(&table, to);
  }
  return table;
}

std::vector<uint8_t> GdefVariationStoreTable() {
  std::vector<uint8_t> table(18, 0);
  WriteBE16(&table, 0, 1);    // Major version.
  WriteBE16(&table, 2, 3);    // Minor version, the first with a variation store.
  WriteBE32(&table, 14, 18);  // Item variation store offset.
  AppendWeightVariationStore(&table, /*longWords=*/false, {});
  return table;
}

/// GPOS with one PairPosFormat1 pair, glyph 1 before glyph 1, adjusted by -50 units.
///
/// The VariationIndex offset is relative to the PairSet table, as OpenType requires. Each entry of
/// \p kernLookups adds a `kern` feature that lists that many copies of lookup 0.
std::vector<uint8_t> GposFormatOneTable(uint16_t outer, uint16_t inner,
                                        const std::vector<uint16_t>& kernLookups) {
  const auto featureCount = static_cast<uint16_t>(kernLookups.size());
  std::vector<uint8_t> features;
  std::vector<uint8_t> featureList;
  AppendBE16(&featureList, featureCount);
  for (const uint16_t lookups : kernLookups) {
    AppendBE32(&featureList, 0x6b65726eu);  // `kern`.
    AppendBE16(&featureList, static_cast<uint16_t>(2 + featureCount * 6 + features.size()));
    AppendBE16(&features, 0);        // Feature parameters.
    AppendBE16(&features, lookups);  // Feature lookup count.
    for (uint16_t lookup = 0; lookup < lookups; ++lookup) {
      AppendBE16(&features, 0);  // Lookup index.
    }
  }
  featureList.insert(featureList.end(), features.begin(), features.end());

  std::vector<uint8_t> table;
  AppendBE16(&table, 1);                                               // Major version.
  AppendBE16(&table, 0);                                               // Minor version.
  AppendBE16(&table, 10);                                              // Script list offset.
  AppendBE16(&table, 12);                                              // Feature list offset.
  AppendBE16(&table, static_cast<uint16_t>(12 + featureList.size()));  // Lookup list offset.
  AppendBE16(&table, 0);                                               // Script count.
  table.insert(table.end(), featureList.begin(), featureList.end());
  AppendBE16(&table, 1);       // Lookup count.
  AppendBE16(&table, 4);       // Lookup offset from the lookup list.
  AppendBE16(&table, 2);       // Pair adjustment lookup.
  AppendBE16(&table, 0);       // Lookup flags.
  AppendBE16(&table, 1);       // Subtable count.
  AppendBE16(&table, 8);       // Subtable offset from the lookup.
  AppendBE16(&table, 1);       // PairPosFormat1.
  AppendBE16(&table, 26);      // Coverage offset from the subtable.
  AppendBE16(&table, 0x0044);  // First value: advance and its device offset.
  AppendBE16(&table, 0);       // Second value: empty.
  AppendBE16(&table, 1);       // Pair set count.
  AppendBE16(&table, 12);      // Pair set offset from the subtable.
  AppendBE16(&table, 1);       // Pair count.
  AppendBE16(&table, 1);       // Second glyph.
  AppendBE16(&table, static_cast<uint16_t>(-50));
  AppendBE16(&table, 8);       // VariationIndex offset from the pair set.
  AppendBE16(&table, outer);   // Outer delta-set index.
  AppendBE16(&table, inner);   // Inner delta-set index.
  AppendBE16(&table, 0x8000);  // VariationIndex format.
  AppendBE16(&table, 1);       // Coverage format 1.
  AppendBE16(&table, 1);       // Covered glyph count.
  AppendBE16(&table, 1);       // Covered glyph.
  return table;
}

/// Glyph 1's outline: one contour of (0,0) on-curve, (50,100) off-curve, (100,0)
/// on-curve, decoding to a quadratic curve segment. Padded to 24 bytes.
std::vector<uint8_t> QuadGlyphData() {
  std::vector<uint8_t> glyph;
  AppendBE16(&glyph, 1);    // numberOfContours.
  AppendBE16(&glyph, 0);    // xMin.
  AppendBE16(&glyph, 0);    // yMin.
  AppendBE16(&glyph, 100);  // xMax.
  AppendBE16(&glyph, 100);  // yMax.
  AppendBE16(&glyph, 2);    // endPtsOfContours[0]: last point index.
  AppendBE16(&glyph, 0);    // instructionLength.
  // Flags: bit0 on-curve, bit1 x-short, bit2 y-short, bits 4/5 positive deltas.
  glyph.push_back(0x37);                     // (0,0) on-curve.
  glyph.push_back(0x36);                     // (+50,+100) off-curve control.
  glyph.push_back(0x17);                     // (+50,-100) on-curve.
  glyph.insert(glyph.end(), {0, 50, 50});    // x deltas.
  glyph.insert(glyph.end(), {0, 100, 100});  // y deltas (signs from flags).
  while (glyph.size() < 24) {
    glyph.push_back(0);
  }
  return glyph;
}

/// Short-format loca: glyph 0 empty, glyph 1 = the 24-byte quad glyph, glyphs 2-3 empty.
std::vector<uint8_t> LocaTable() {
  std::vector<uint8_t> table;
  for (const uint16_t halfOffset : {0, 0, 12, 12, 12}) {
    AppendBE16(&table, halfOffset);
  }
  return table;
}

/// cmap with a single format-12 subtable of (start, end, startGlyphId) groups.
std::vector<uint8_t> CmapTable(
    const std::vector<std::tuple<uint32_t, uint32_t, uint32_t>>& groups) {
  std::vector<uint8_t> table;
  AppendBE16(&table, 0);   // Version.
  AppendBE16(&table, 1);   // Number of encoding records.
  AppendBE16(&table, 3);   // Platform: Microsoft.
  AppendBE16(&table, 10);  // Encoding: UCS-4.
  AppendBE32(&table, 12);  // Subtable offset.
  AppendBE16(&table, 12);  // Format 12.
  AppendBE16(&table, 0);   // Reserved.
  AppendBE32(&table, static_cast<uint32_t>(16 + groups.size() * 12));  // Length.
  AppendBE32(&table, 0);                                               // Language.
  AppendBE32(&table, static_cast<uint32_t>(groups.size()));
  for (const auto& [start, end, startGlyph] : groups) {
    AppendBE32(&table, start);
    AppendBE32(&table, end);
    AppendBE32(&table, startGlyph);
  }
  return table;
}

/// A two-glyph face with a `wght` axis and the given variation tables.
std::vector<uint8_t> MakeWeightAxisTestFont(std::vector<TableSpec> variationTables) {
  std::vector<TableSpec> tables = {
      {"cmap", CmapTable({{'A', 'A', 1}})},
      {"fvar", FvarWeightTable()},
      {"glyf", QuadGlyphData()},
      {"head", HeadTable(1000)},
      {"hhea", HheaTable(800, -200, 100, 2)},
      {"hmtx", HmtxTable({400, 500})},
      {"loca", LocaTable()},
      {"maxp", MaxpTable(2)},
  };
  for (TableSpec& table : variationTables) {
    tables.push_back(std::move(table));
  }
  std::sort(tables.begin(), tables.end(),
            [](const TableSpec& a, const TableSpec& b) { return a.tag < b.tag; });
  return MakeSfnt(tables);
}

/// Format-0 kern table with (left glyph, right glyph, value) pairs sorted by key.
std::vector<uint8_t> KernTable(const std::vector<std::tuple<uint16_t, uint16_t, int16_t>>& pairs) {
  std::vector<uint8_t> table;
  AppendBE16(&table, 0);                                             // Table version.
  AppendBE16(&table, 1);                                             // Number of subtables.
  AppendBE16(&table, 0);                                             // Subtable version.
  AppendBE16(&table, static_cast<uint16_t>(14 + pairs.size() * 6));  // Subtable length.
  AppendBE16(&table, 1);  // Coverage: horizontal kerning.
  AppendBE16(&table, static_cast<uint16_t>(pairs.size()));
  AppendBE16(&table, 0);  // searchRange (unused by stb_truetype).
  AppendBE16(&table, 0);  // entrySelector.
  AppendBE16(&table, 0);  // rangeShift.
  for (const auto& [left, right, value] : pairs) {
    AppendBE16(&table, left);
    AppendBE16(&table, right);
    AppendBE16(&table, static_cast<uint16_t>(value));
  }
  return table;
}

/// Format-1 PairPos subtable for the single pair (left, right). With the default value format
/// (4, XAdvance only) the pair record carries one XAdvance of @p value; any other format writes
/// @p value into each of the format's value fields.
std::vector<uint8_t> PairPosSubtable(uint16_t left, uint16_t right, int16_t value,
                                     uint16_t valueFormat1 = 4) {
  std::vector<uint8_t> subtable;
  AppendBE16(&subtable, 1);   // PairPos format 1.
  AppendBE16(&subtable, 12);  // Coverage offset.
  AppendBE16(&subtable, valueFormat1);
  AppendBE16(&subtable, 0);   // valueFormat2: none.
  AppendBE16(&subtable, 1);   // pairSetCount.
  AppendBE16(&subtable, 18);  // pairSetOffsets[0].
  AppendBE16(&subtable, 1);   // Coverage format 1.
  AppendBE16(&subtable, 1);   // glyphCount.
  AppendBE16(&subtable, left);
  AppendBE16(&subtable, 1);  // pairValueCount.
  AppendBE16(&subtable, right);
  for (uint16_t bits = valueFormat1; bits != 0; bits &= bits - 1) {
    AppendBE16(&subtable, static_cast<uint16_t>(value));
  }
  return subtable;
}

/// A lookup of @p lookupType holding one subtable, placed right after the lookup header.
std::vector<uint8_t> GposLookup(uint16_t lookupType, const std::vector<uint8_t>& subtable) {
  std::vector<uint8_t> lookup;
  AppendBE16(&lookup, lookupType);
  AppendBE16(&lookup, 0);  // Lookup flags.
  AppendBE16(&lookup, 1);  // subTableCount.
  AppendBE16(&lookup, 8);  // Subtable offset, relative to the Lookup.
  lookup.insert(lookup.end(), subtable.begin(), subtable.end());
  return lookup;
}

/// Extension (lookup type 9) lookup whose one subtable wraps a subtable of @p extensionType at
/// the 32-bit @p extensionOffset, relative to the extension subtable. @p wrapped is placed right
/// after the 8-byte extension header, where the default offset points.
std::vector<uint8_t> GposExtensionLookup(uint16_t extensionType,
                                         const std::vector<uint8_t>& wrapped,
                                         uint32_t extensionOffset = 8) {
  std::vector<uint8_t> extension;
  AppendBE16(&extension, 1);  // ExtensionPos format 1.
  AppendBE16(&extension, extensionType);
  AppendBE32(&extension, extensionOffset);
  extension.insert(extension.end(), wrapped.begin(), wrapped.end());
  return GposLookup(9, extension);
}

/// GPOS 1.0 table with empty script and feature lists and @p lookups in order.
std::vector<uint8_t> GposTable(const std::vector<std::vector<uint8_t>>& lookups) {
  std::vector<uint8_t> table;
  AppendBE16(&table, 1);   // Major version.
  AppendBE16(&table, 0);   // Minor version.
  AppendBE16(&table, 10);  // ScriptList offset.
  AppendBE16(&table, 12);  // FeatureList offset.
  AppendBE16(&table, 14);  // LookupList offset.
  AppendBE16(&table, 0);   // ScriptList: no scripts.
  AppendBE16(&table, 0);   // FeatureList: no features.
  AppendBE16(&table, static_cast<uint16_t>(lookups.size()));
  size_t lookupOffset = 2 + 2 * lookups.size();
  for (const auto& lookup : lookups) {
    AppendBE16(&table, static_cast<uint16_t>(lookupOffset));
    lookupOffset += lookup.size();
  }
  for (const auto& lookup : lookups) {
    table.insert(table.end(), lookup.begin(), lookup.end());
  }
  return table;
}

/// One GSUB feature record: a tag and the lookup indices it applies.
struct GsubFeature {
  std::string_view tag;
  std::vector<uint16_t> lookups;
};

/// GSUB 1.0 table laid out as header, FeatureList, LookupList and then ScriptList, so a language
/// system's feature index array may run past 64 KiB. Script `i` is tagged @p scriptTags[i] and its
/// default language system lists the feature indices @p scripts[i].
std::vector<uint8_t> GsubTable(const std::vector<std::vector<uint16_t>>& scripts,
                               const std::vector<GsubFeature>& features,
                               const std::vector<std::vector<uint8_t>>& lookups,
                               const std::vector<std::string_view>& scriptTags = {"DFLT", "latn"}) {
  std::vector<uint8_t> featureList;
  AppendBE16(&featureList, static_cast<uint16_t>(features.size()));
  size_t featureOffset = 2 + 6 * features.size();
  for (const GsubFeature& feature : features) {
    featureList.insert(featureList.end(), feature.tag.begin(), feature.tag.end());
    AppendBE16(&featureList, static_cast<uint16_t>(featureOffset));
    featureOffset += 4 + 2 * feature.lookups.size();
  }
  for (const GsubFeature& feature : features) {
    AppendBE16(&featureList, 0);  // No feature params.
    AppendBE16(&featureList, static_cast<uint16_t>(feature.lookups.size()));
    for (const uint16_t lookup : feature.lookups) {
      AppendBE16(&featureList, lookup);
    }
  }
  std::vector<uint8_t> lookupList;
  AppendBE16(&lookupList, static_cast<uint16_t>(lookups.size()));
  size_t lookupOffset = 2 + 2 * lookups.size();
  for (const auto& lookup : lookups) {
    AppendBE16(&lookupList, static_cast<uint16_t>(lookupOffset));
    lookupOffset += lookup.size();
  }
  for (const auto& lookup : lookups) {
    lookupList.insert(lookupList.end(), lookup.begin(), lookup.end());
  }
  std::vector<uint8_t> scriptList;
  AppendBE16(&scriptList, static_cast<uint16_t>(scripts.size()));
  size_t scriptOffset = 2 + 6 * scripts.size();
  for (size_t i = 0; i < scripts.size(); ++i) {
    scriptList.insert(scriptList.end(), scriptTags[i].begin(), scriptTags[i].end());
    AppendBE16(&scriptList, static_cast<uint16_t>(scriptOffset));
    scriptOffset += 4 + 6 + 2 * scripts[i].size();
  }
  for (const auto& featureIndices : scripts) {
    AppendBE16(&scriptList, 4);       // Script: default LangSys offset.
    AppendBE16(&scriptList, 0);       // langSysCount.
    AppendBE16(&scriptList, 0);       // LangSys: lookupOrderOffset.
    AppendBE16(&scriptList, 0xFFFF);  // No required feature.
    AppendBE16(&scriptList, static_cast<uint16_t>(featureIndices.size()));
    for (const uint16_t index : featureIndices) {
      AppendBE16(&scriptList, index);
    }
  }
  std::vector<uint8_t> table;
  AppendBE16(&table, 1);  // Major version.
  AppendBE16(&table, 0);  // Minor version.
  AppendBE16(&table, static_cast<uint16_t>(10 + featureList.size() + lookupList.size()));
  AppendBE16(&table, 10);  // FeatureList offset.
  AppendBE16(&table, static_cast<uint16_t>(10 + featureList.size()));
  table.insert(table.end(), featureList.begin(), featureList.end());
  table.insert(table.end(), lookupList.begin(), lookupList.end());
  table.insert(table.end(), scriptList.begin(), scriptList.end());
  return table;
}

/// GSUB table whose one script's default language system lists one 'smcp' feature applying every
/// one of @p lookups, in order.
std::vector<uint8_t> GsubSmcpTable(const std::vector<std::vector<uint8_t>>& lookups) {
  std::vector<uint16_t> all(lookups.size());
  for (size_t i = 0; i < lookups.size(); ++i) {
    all[i] = static_cast<uint16_t>(i);
  }
  return GsubTable({{0}}, {{"smcp", all}}, lookups);
}

/// SingleSubst format 1 adding @p delta to glyphs @p first..@p last (a format-2 coverage range).
std::vector<uint8_t> SingleSubstDelta(uint16_t first, uint16_t last, int16_t delta) {
  std::vector<uint8_t> subtable;
  AppendBE16(&subtable, 1);  // SingleSubst format 1.
  AppendBE16(&subtable, 6);  // Coverage offset.
  AppendBE16(&subtable, static_cast<uint16_t>(delta));
  AppendBE16(&subtable, 2);  // Coverage format 2.
  AppendBE16(&subtable, 1);  // rangeCount.
  AppendBE16(&subtable, first);
  AppendBE16(&subtable, last);
  AppendBE16(&subtable, 0);  // startCoverageIndex.
  return subtable;
}

/// SingleSubst format 2 replacing @p glyph with @p substitute (a format-1 coverage).
std::vector<uint8_t> SingleSubstGlyph(uint16_t glyph, uint16_t substitute) {
  std::vector<uint8_t> subtable;
  AppendBE16(&subtable, 2);  // SingleSubst format 2.
  AppendBE16(&subtable, 8);  // Coverage offset.
  AppendBE16(&subtable, 1);  // glyphCount.
  AppendBE16(&subtable, substitute);
  AppendBE16(&subtable, 1);  // Coverage format 1.
  AppendBE16(&subtable, 1);  // glyphCount.
  AppendBE16(&subtable, glyph);
  return subtable;
}

/// GSUB extension (lookup type 7) lookup wrapping one subtable of @p extensionLookupType.
std::vector<uint8_t> GsubExtensionLookup(const std::vector<uint8_t>& wrapped,
                                         uint16_t extensionLookupType = 1) {
  std::vector<uint8_t> extension;
  AppendBE16(&extension, 1);  // ExtensionSubst format 1.
  AppendBE16(&extension, extensionLookupType);
  AppendBE32(&extension, 8);  // Offset to the wrapped subtable.
  extension.insert(extension.end(), wrapped.begin(), wrapped.end());
  return GposLookup(7, extension);
}

/// SingleSubst format 2 whose format-2 coverage has one range per @p ranges entry (first, last,
/// startCoverageIndex), with @p substitutes indexed by coverage index.
std::vector<uint8_t> SingleSubstRanges(
    const std::vector<std::tuple<uint16_t, uint16_t, uint16_t>>& ranges,
    const std::vector<uint16_t>& substitutes) {
  std::vector<uint8_t> subtable;
  AppendBE16(&subtable, 2);  // SingleSubst format 2.
  AppendBE16(&subtable, static_cast<uint16_t>(6 + 2 * substitutes.size()));  // Coverage offset.
  AppendBE16(&subtable, static_cast<uint16_t>(substitutes.size()));
  for (const uint16_t substitute : substitutes) {
    AppendBE16(&subtable, substitute);
  }
  AppendBE16(&subtable, 2);  // Coverage format 2.
  AppendBE16(&subtable, static_cast<uint16_t>(ranges.size()));
  for (const auto& [first, last, startIndex] : ranges) {
    AppendBE16(&subtable, first);
    AppendBE16(&subtable, last);
    AppendBE16(&subtable, startIndex);
  }
  return subtable;
}

/// A lookup of @p lookupType holding @p subtables in order, each placed after the lookup header.
std::vector<uint8_t> GsubLookup(uint16_t lookupType,
                                const std::vector<std::vector<uint8_t>>& subtables) {
  std::vector<uint8_t> lookup;
  AppendBE16(&lookup, lookupType);
  AppendBE16(&lookup, 0);  // Lookup flags.
  AppendBE16(&lookup, static_cast<uint16_t>(subtables.size()));
  size_t offset = 6 + 2 * subtables.size();
  for (const auto& subtable : subtables) {
    AppendBE16(&lookup, static_cast<uint16_t>(offset));
    offset += subtable.size();
  }
  for (const auto& subtable : subtables) {
    lookup.insert(lookup.end(), subtable.begin(), subtable.end());
  }
  return lookup;
}

/// A minimal TrueType font with glyphs 1='A', 2='V' and 3='a' and the given GSUB table.
std::vector<uint8_t> MakeGsubTestFont(std::vector<uint8_t> gsub) {
  return MakeSfnt({
      {"GSUB", std::move(gsub)},
      {"cmap", CmapTable({{'A', 'A', 1}, {'V', 'V', 2}, {'a', 'a', 3}})},
      {"glyf", QuadGlyphData()},
      {"head", HeadTable(1000)},
      {"hhea", HheaTable(800, -200, 100, 4)},
      {"hmtx", HmtxTable({400, 500, 600, 700})},
      {"loca", LocaTable()},
      {"maxp", MaxpTable(4)},
  });
}

std::vector<uint8_t> Os2Table(uint16_t version) {
  std::vector<uint8_t> table(90, 0);
  WriteBE16(&table, 0, version);
  WriteBE16(&table, 16, 111);  // ySubscriptYOffset.
  WriteBE16(&table, 24, 222);  // ySuperscriptYOffset.
  WriteBE16(&table, 26, 33);   // yStrikeoutSize.
  WriteBE16(&table, 28, 250);  // yStrikeoutPosition.
  WriteBE16(&table, 86, 480);  // sxHeight (version >= 2 only).
  return table;
}

std::vector<uint8_t> PostTable() {
  std::vector<uint8_t> table(16, 0);
  WriteBE16(&table, 8, static_cast<uint16_t>(int16_t{-120}));  // underlinePosition.
  WriteBE16(&table, 10, 60);                                   // underlineThickness.
  return table;
}

/// A complete minimal TrueType font: 1000 units/em, glyphs 1='A'/'a', 2='V',
/// 3=U+4E00, with kern pairs (A,V)=-100 and (A,U+4E00)=-80.
std::vector<uint8_t> MakeTestFontData(bool withKern, int os2Version, bool withPost) {
  std::vector<TableSpec> tables = {
      {"cmap", CmapTable({{'A', 'A', 1}, {'V', 'V', 2}, {'a', 'a', 1}, {0x4E00, 0x4E00, 3}})},
      {"glyf", QuadGlyphData()},
      {"head", HeadTable(1000)},
      {"hhea", HheaTable(800, -200, 100, 4)},
      {"hmtx", HmtxTable({400, 500, 600, 700})},
      {"loca", LocaTable()},
      {"maxp", MaxpTable(4)},
  };
  if (withKern) {
    tables.push_back({"kern", KernTable({{1, 2, -100}, {1, 3, -80}})});
  }
  if (os2Version >= 0) {
    tables.push_back({"OS/2", Os2Table(static_cast<uint16_t>(os2Version))});
  }
  if (withPost) {
    tables.push_back({"post", PostTable()});
  }
  return MakeSfnt(tables);
}

/// A minimal TrueType font with glyphs 1='A' and 2='V', no `kern` table, the given GPOS table,
/// and any @p extraTables placed directly after GPOS.
std::vector<uint8_t> MakeGposTestFont(std::vector<uint8_t> gpos,
                                      std::vector<TableSpec> extraTables = {}) {
  std::vector<TableSpec> tables = {{"GPOS", std::move(gpos)}};
  for (TableSpec& table : extraTables) {
    tables.push_back(std::move(table));
  }
  for (TableSpec& table : std::vector<TableSpec>{
           {"cmap", CmapTable({{'A', 'A', 1}, {'V', 'V', 2}})},
           {"glyf", QuadGlyphData()},
           {"head", HeadTable(1000)},
           {"hhea", HheaTable(800, -200, 100, 4)},
           {"hmtx", HmtxTable({400, 500, 600, 700})},
           {"loca", LocaTable()},
           {"maxp", MaxpTable(4)},
       }) {
    tables.push_back(std::move(table));
  }
  return MakeSfnt(tables);
}

class TextBackendSimpleTest : public testing::Test {
protected:
  FontHandle loadFont(const std::vector<uint8_t>& data) {
    const FontHandle font = fontManager_.loadFontData(data, FontDataTrust::Trusted);
    EXPECT_TRUE(static_cast<bool>(font));
    return font;
  }

  FontHandle fullFont() { return loadFont(MakeTestFontData(true, 2, true)); }

  Registry registry_;
  FontManager fontManager_{registry_};
  TextBackendSimple backend_{fontManager_, registry_};
};

// -- Invalid and degenerate fonts ---------------------------------------------

TEST_F(TextBackendSimpleTest, NullFontHandleYieldsEmptyResults) {
  const FontHandle nullFont;

  const FontVMetrics metrics = backend_.fontVMetrics(nullFont);
  EXPECT_EQ(metrics.ascent, 0);
  EXPECT_EQ(metrics.descent, 0);
  EXPECT_EQ(metrics.xHeight, 0);

  EXPECT_FLOAT_EQ(backend_.scaleForPixelHeight(nullFont, 16.0f), 0.0f);
  EXPECT_FLOAT_EQ(backend_.scaleForEmToPixels(nullFont, 16.0f), 0.0f);
  EXPECT_FALSE(backend_.underlineMetrics(nullFont).has_value());
  EXPECT_FALSE(backend_.strikeoutMetrics(nullFont).has_value());
  EXPECT_FALSE(backend_.subSuperMetrics(nullFont).has_value());
  EXPECT_TRUE(backend_.glyphOutline(nullFont, 1, 1.0f).empty());
  EXPECT_FALSE(backend_.isBitmapOnly(nullFont));
  EXPECT_THAT(
      backend_.shapeRun(nullFont, 16.0f, "AV", 0, 2, false, FontVariant::Normal, false).glyphs,
      IsEmpty());
  EXPECT_DOUBLE_EQ(backend_.crossSpanKern(nullFont, 16.0f, nullFont, 16.0f, 'A', 'V', false), 0.0);
}

TEST_F(TextBackendSimpleTest, UntrustedValidGlyfFontNeverReachesLengthUnawareStbParser) {
  const FontHandle font = fontManager_.loadFontData(MakeTestFontData(true, 2, true));
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_FALSE(fontManager_.isTrustedFont(font));

  const FontVMetrics metrics = backend_.fontVMetrics(font);
  EXPECT_EQ(metrics.ascent, 0);
  EXPECT_EQ(metrics.descent, 0);
  EXPECT_EQ(metrics.lineGap, 0);
  EXPECT_EQ(metrics.xHeight, 0);
  EXPECT_THAT(backend_.shapeRun(font, 16.0f, "A", 0, 1, false, FontVariant::Normal, false).glyphs,
              IsEmpty());
  EXPECT_TRUE(backend_.glyphOutline(font, 1, 1.0f).empty());
}

TEST_F(TextBackendSimpleTest, UntrustedValidCffFontNeverReachesLengthUnawareStbParser) {
  const FontHandle fallback = fontManager_.fallbackFont();
  ASSERT_TRUE(static_cast<bool>(fallback));
  const std::span<const uint8_t> fallbackData = fontManager_.fontData(fallback);
  const std::vector<uint8_t> data(fallbackData.begin(), fallbackData.end());
  const FontHandle font = fontManager_.loadFontData(data);
  ASSERT_TRUE(static_cast<bool>(font));
  ASSERT_TRUE(fontManager_.sfntTable(font, "CFF ").has_value());
  EXPECT_FALSE(fontManager_.isTrustedFont(font));

  EXPECT_EQ(backend_.fontVMetrics(font).ascent, 0);
  EXPECT_THAT(backend_.shapeRun(font, 100.0f, "O", 0, 1, false, FontVariant::Normal, false).glyphs,
              IsEmpty());
  EXPECT_TRUE(backend_.glyphOutline(font, 1, 0.1f).empty());
}

TEST_F(TextBackendSimpleTest, UntrustedBitmapOnlyFontIsClassifiedWithoutDecoderAccess) {
  const FontHandle font =
      fontManager_.loadFontData(MakeSfnt({{"CBDT", std::vector<uint8_t>(4, 0)}}));
  ASSERT_TRUE(static_cast<bool>(font));
  ASSERT_TRUE(fontManager_.isValidatedFont(font));
  EXPECT_FALSE(fontManager_.isTrustedFont(font));

  EXPECT_TRUE(backend_.isBitmapOnly(font));
  EXPECT_FALSE(backend_.bitmapGlyph(font, 0, 1.0f).has_value());
  EXPECT_THAT(backend_.shapeRun(font, 16.0f, "A", 0, 1, false, FontVariant::Normal, false).glyphs,
              IsEmpty());
  EXPECT_TRUE(backend_.glyphOutline(font, 0, 1.0f).empty());
}

TEST_F(TextBackendSimpleTest, NonOutlineFontFallsBackToHeadUnitsPerEm) {
  // Only a head table: no glyf/CFF outlines, so stb parsing is skipped entirely.
  const FontHandle font = loadFont(MakeSfnt({{"head", HeadTable(2048)}}));

  EXPECT_TRUE(backend_.isBitmapOnly(font));
  EXPECT_FLOAT_EQ(backend_.scaleForPixelHeight(font, 512.0f), 512.0f / 2048.0f);
  EXPECT_FLOAT_EQ(backend_.scaleForEmToPixels(font, 512.0f), 0.0f);
  EXPECT_EQ(backend_.fontVMetrics(font).ascent, 0);
  EXPECT_THAT(backend_.shapeRun(font, 16.0f, "A", 0, 1, false, FontVariant::Normal, false).glyphs,
              IsEmpty());
}

TEST_F(TextBackendSimpleTest, RejectsMalformedFinalCffBeforeStbInitialization) {
  // All tables stb requires before entering its CFF parser are present, and the malformed CFF
  // table is the final allocation. Calling stb on this font would give its parser a synthetic
  // 512 MiB span beyond the actual four bytes; untrusted provenance must refuse it first.
  const FontHandle font = fontManager_.loadFontData(MakeSfnt({
      {"cmap", CmapTable({{'A', 'A', 0}})},
      {"head", HeadTable(1000)},
      {"hhea", HheaTable(800, -200, 0, 1)},
      {"hmtx", HmtxTable({500})},
      {"maxp", MaxpTable(1)},
      {"CFF ", {1, 0, 4, 4}},
  }));
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_FALSE(fontManager_.isTrustedFont(font));

  EXPECT_EQ(backend_.fontVMetrics(font).ascent, 0);
  // Repeated calls must remain outside the length-unaware parser.
  EXPECT_EQ(backend_.fontVMetrics(font).ascent, 0);
  EXPECT_TRUE(backend_.glyphOutline(font, 1, 1.0f).empty());
  EXPECT_FLOAT_EQ(backend_.scaleForPixelHeight(font, 100.0f), 0.1f);
}

// -- Table-derived metrics ----------------------------------------------------

TEST_F(TextBackendSimpleTest, MetricsComeFromAuthoredTables) {
  const FontHandle font = fullFont();

  const FontVMetrics metrics = backend_.fontVMetrics(font);
  EXPECT_EQ(metrics.ascent, 800);
  EXPECT_EQ(metrics.descent, -200);
  EXPECT_EQ(metrics.lineGap, 100);
  EXPECT_EQ(metrics.xHeight, 480);
  EXPECT_EQ(metrics.unitsPerEm, 1000);

  const auto underline = backend_.underlineMetrics(font);
  ASSERT_TRUE(underline.has_value());
  EXPECT_DOUBLE_EQ(underline->position, -120.0);
  EXPECT_DOUBLE_EQ(underline->thickness, 60.0);

  const auto strikeout = backend_.strikeoutMetrics(font);
  ASSERT_TRUE(strikeout.has_value());
  EXPECT_DOUBLE_EQ(strikeout->thickness, 33.0);
  EXPECT_DOUBLE_EQ(strikeout->position, 250.0);

  const auto subSuper = backend_.subSuperMetrics(font);
  ASSERT_TRUE(subSuper.has_value());
  EXPECT_EQ(subSuper->subscriptYOffset, 111);
  EXPECT_EQ(subSuper->superscriptYOffset, 222);

  EXPECT_FLOAT_EQ(backend_.scaleForPixelHeight(font, 100.0f), 0.1f);
  EXPECT_FLOAT_EQ(backend_.scaleForEmToPixels(font, 100.0f), 0.1f);
  EXPECT_FALSE(backend_.isBitmapOnly(font));
}

TEST_F(TextBackendSimpleTest, Os2VersionBelowTwoOmitsXHeight) {
  const FontHandle font = loadFont(MakeTestFontData(false, 1, false));

  const FontVMetrics metrics = backend_.fontVMetrics(font);
  EXPECT_EQ(metrics.ascent, 800);
  EXPECT_EQ(metrics.xHeight, 0);
}

TEST_F(TextBackendSimpleTest, MissingOs2AndPostTablesYieldNullopt) {
  const FontHandle font = loadFont(MakeTestFontData(false, -1, false));

  EXPECT_FALSE(backend_.underlineMetrics(font).has_value());
  EXPECT_FALSE(backend_.strikeoutMetrics(font).has_value());
  EXPECT_FALSE(backend_.subSuperMetrics(font).has_value());
  // Vertical metrics still come from hhea.
  EXPECT_EQ(backend_.fontVMetrics(font).ascent, 800);
}

// -- Shaping ------------------------------------------------------------------

TEST_F(TextBackendSimpleTest, ShapeRunAppliesHorizontalKerning) {
  const FontHandle font = fullFont();

  // 100px at 1000 units/em scales design units by 0.1 (as a float).
  const auto shaped =
      backend_.shapeRun(font, 100.0f, "AV", 0, 2, false, FontVariant::Normal, false);
  EXPECT_THAT(
      shaped.glyphs,
      ElementsAre(AllOf(GlyphIndexIs(1), GlyphXAdvanceIs(DoubleNear(50.0, 1e-4)),
                        GlyphXKernIs(DoubleEq(0.0))),
                  AllOf(GlyphIndexIs(2), GlyphXAdvanceIs(DoubleNear(60.0, 1e-4)),
                        GlyphXKernIs(DoubleNear(-10.0, 1e-4)), GlyphYKernIs(DoubleEq(0.0)))));
}

/// Fonts without a legacy `kern` table carry pair kerning only in GPOS, and large kerning lookups
/// are wrapped in Extension subtables. Both encodings must yield the same adjustment.
TEST_F(TextBackendSimpleTest, ShapeRunAppliesGposPairKerningDirectAndThroughExtension) {
  for (const bool viaExtension : {false, true}) {
    SCOPED_TRACE(viaExtension ? "Extension-wrapped PairPos" : "Direct PairPos");
    const std::vector<uint8_t> pairPos = PairPosSubtable(1, 2, -100);
    const FontHandle font = loadFont(MakeGposTestFont(
        GposTable({viaExtension ? GposExtensionLookup(2, pairPos) : GposLookup(2, pairPos)})));

    const auto shaped =
        backend_.shapeRun(font, 100.0f, "AV", 0, 2, false, FontVariant::Normal, false);
    EXPECT_THAT(shaped.glyphs,
                ElementsAre(AllOf(GlyphIndexIs(1), GlyphXKernIs(DoubleEq(0.0))),
                            AllOf(GlyphIndexIs(2), GlyphXKernIs(DoubleNear(-10.0, 1e-4)),
                                  GlyphYKernIs(DoubleEq(0.0)))));
    EXPECT_NEAR(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', false), -10.0, 1e-4);
  }
}

/// An extension offset that leaves the GPOS table is ignored rather than followed. The table right
/// after GPOS holds a valid (A, V) PairPos that an unchecked offset would land on.
TEST_F(TextBackendSimpleTest, GposExtensionOffsetBeyondTheTableIsIgnored) {
  // The extension subtable starts at GPOS offset 26 and the GPOS table, padded, is 36 bytes, so
  // offset 10 is the first byte of the next table.
  const std::vector<uint8_t> gpos = GposTable({GposExtensionLookup(2, {}, 10)});
  ASSERT_THAT(gpos, SizeIs(34));
  const FontHandle font = loadFont(MakeGposTestFont(gpos, {{"zzzz", PairPosSubtable(1, 2, -100)}}));

  EXPECT_DOUBLE_EQ(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', false), 0.0);
}

/// The first byte past the GPOS table is already outside it. With a 36-byte table (a multiple of
/// four, so no padding follows) offset 10 from the extension subtable lands exactly on the next
/// table's valid (A, V) PairPos.
TEST_F(TextBackendSimpleTest, GposExtensionTargetAtTheTableEndIsIgnored) {
  const std::vector<uint8_t> gpos = GposTable({GposExtensionLookup(2, {0, 0}, 10)});
  ASSERT_THAT(gpos, SizeIs(36));
  const FontHandle font = loadFont(MakeGposTestFont(gpos, {{"zzzz", PairPosSubtable(1, 2, -100)}}));

  EXPECT_DOUBLE_EQ(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', false), 0.0);
}

/// A wrapped subtable must start far enough inside GPOS for its fixed header. Here only the first
/// 10 bytes of a valid PairPos end the 44-byte table and the rest continues in the next table, so
/// reading it would cross the GPOS boundary.
TEST_F(TextBackendSimpleTest, GposExtensionSubtableHeaderPastTheTableEndIsIgnored) {
  const std::vector<uint8_t> pairPos = PairPosSubtable(1, 2, -100);
  const std::vector<uint8_t> head(pairPos.begin(), pairPos.begin() + 10);
  const std::vector<uint8_t> tail(pairPos.begin() + 10, pairPos.end());
  const std::vector<uint8_t> gpos = GposTable({GposExtensionLookup(2, head)});
  ASSERT_THAT(gpos, SizeIs(44));
  const FontHandle font = loadFont(MakeGposTestFont(gpos, {{"zzzz", tail}}));

  EXPECT_DOUBLE_EQ(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', false), 0.0);
}

/// An Extension subtable the reader cannot use skips only that subtable, so a later direct pair
/// lookup still applies.
TEST_F(TextBackendSimpleTest, UnsupportedExtensionPairPosDoesNotHideALaterDirectLookup) {
  // valueFormat1 = 5 (XPlacement | XAdvance) is not a format the reader decodes.
  const FontHandle font =
      loadFont(MakeGposTestFont(GposTable({GposExtensionLookup(2, PairPosSubtable(1, 2, -50, 5)),
                                           GposLookup(2, PairPosSubtable(1, 2, -100))})));

  EXPECT_NEAR(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', false), -10.0, 1e-4);
}

/// Extension subtables wrapping lookup types other than pair adjustment never produce kerning.
TEST_F(TextBackendSimpleTest, ExtensionWrappingMarkToBaseYieldsNoKerning) {
  // Shaped like a PairPos so a reader that ignored the extension type would find the pair.
  const FontHandle font =
      loadFont(MakeGposTestFont(GposTable({GposExtensionLookup(4, PairPosSubtable(1, 2, -100))})));

  EXPECT_DOUBLE_EQ(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', false), 0.0);
}

TEST_F(TextBackendSimpleTest, ShapeRunWithoutKerningSuppressesKerningAdjustments) {
  const FontHandle font = loadFont(MakeTestFontData(true, 1, false));

  const auto shaped =
      backend_.shapeRunNoKerning(font, 100.0f, "AV", 0, 2, false, FontVariant::Normal, false);

  ASSERT_EQ(shaped.glyphs.size(), 2u);
  EXPECT_DOUBLE_EQ(shaped.glyphs[1].xKern, 0.0);
}

TEST_F(TextBackendSimpleTest, ShapeRunVerticalLatinUsesSidewaysAdvancesAndVerticalKern) {
  const FontHandle font = fullFont();

  const auto shaped = backend_.shapeRun(font, 100.0f, "AV", 0, 2, true, FontVariant::Normal, false);
  EXPECT_THAT(
      shaped.glyphs,
      ElementsAre(AllOf(GlyphXAdvanceIs(DoubleEq(0.0)), GlyphYAdvanceIs(DoubleNear(50.0, 1e-4))),
                  AllOf(GlyphXAdvanceIs(DoubleEq(0.0)), GlyphYAdvanceIs(DoubleNear(60.0, 1e-4)),
                        GlyphYKernIs(DoubleNear(-10.0, 1e-4)), GlyphXKernIs(DoubleEq(0.0)))));
}

TEST_F(TextBackendSimpleTest, UprightLatinUsesVerticalCellsWithoutHorizontalKerning) {
  const FontHandle font = fullFont();

  const auto shaped = backend_.shapeRun(font, 100.0f, "AV", 0, 2, true, TextOrientation::Upright,
                                        FontVariant::Normal, false);

  ASSERT_THAT(shaped.glyphs, testing::SizeIs(2));
  EXPECT_THAT(shaped.glyphs,
              Each(AllOf(GlyphXAdvanceIs(DoubleEq(0.0)), GlyphYAdvanceIs(DoubleNear(100.0, 1e-4)),
                         GlyphXKernIs(DoubleEq(0.0)), GlyphYKernIs(DoubleEq(0.0)))));
}

TEST_F(TextBackendSimpleTest, SidewaysCjkUsesHorizontalAdvances) {
  const FontHandle font = fullFont();

  const auto shaped = backend_.shapeRun(font, 100.0f, "\xE4\xB8\x80", 0, 3, true,
                                        TextOrientation::Sideways, FontVariant::Normal, false);

  EXPECT_THAT(shaped.glyphs, ElementsAre(AllOf(GlyphXAdvanceIs(DoubleEq(0.0)),
                                               GlyphYAdvanceIs(DoubleNear(70.0, 1e-4)))));
}

TEST_F(TextBackendSimpleTest, CrossSpanKerningUsesResolvedVerticalOrientation) {
  const FontHandle font = fullFont();

  EXPECT_THAT(
      backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', true, TextOrientation::Upright),
      DoubleEq(0.0));
  EXPECT_THAT(
      backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', true, TextOrientation::Sideways),
      DoubleNear(-10.0, 1e-4));
}

TEST_F(TextBackendSimpleTest, ShapeRunVerticalCjkAdvancesByEmHeight) {
  const FontHandle font = fullFont();

  // U+4E00 in vertical mode: upright glyph. Without vmtx and with a zeroed OS/2 typographic
  // cell, the advance is the horizontal header's one-em ascent-to-descent cell.
  const auto shaped =
      backend_.shapeRun(font, 100.0f, "\xE4\xB8\x80", 0, 3, true, FontVariant::Normal, false);
  EXPECT_THAT(shaped.glyphs, ElementsAre(AllOf(GlyphIndexIs(3), GlyphXAdvanceIs(DoubleEq(0.0)),
                                               GlyphYAdvanceIs(DoubleNear(100.0, 1e-4)))));
}

TEST_F(TextBackendSimpleTest, ShapeRunZeroFontSizeReturnsEmpty) {
  const FontHandle font = fullFont();

  const auto shaped = backend_.shapeRun(font, 0.0f, "AV", 0, 2, false, FontVariant::Normal, false);
  EXPECT_THAT(shaped.glyphs, IsEmpty());
}

TEST_F(TextBackendSimpleTest, SmallCapsSynthesisUppercasesAndScalesLowercase) {
  const FontHandle font = fullFont();

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "aV", 0, 2, false, FontVariant::SmallCaps, false);
  // 'a' maps to the 'A' glyph at 80% scale; kerning still uses the full-size scale.
  EXPECT_THAT(shaped.glyphs, ElementsAre(AllOf(GlyphIndexIs(1), GlyphFontSizeScaleIs(FloatEq(0.8f)),
                                               GlyphXAdvanceIs(DoubleNear(40.0, 1e-4))),
                                         AllOf(GlyphIndexIs(2), GlyphFontSizeScaleIs(FloatEq(1.0f)),
                                               GlyphXAdvanceIs(DoubleNear(60.0, 1e-4)),
                                               GlyphXKernIs(DoubleNear(-10.0, 1e-4)))));
}

// A face with an smcp feature draws its small-cap glyph at full size instead of a scaled capital.
// The substitution here sits inside an extension lookup and covers a glyph range.
TEST_F(TextBackendSimpleTest, NativeSmallCapsApplyTheSmcpSubstitution) {
  const FontHandle font =
      loadFont(MakeGsubTestFont(GsubSmcpTable({GsubExtensionLookup(SingleSubstDelta(3, 3, -1))})));
  EXPECT_TRUE(backend_.hasSmallCapsFeature(font));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "aA", 0, 2, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs, ElementsAre(AllOf(GlyphIndexIs(2), GlyphFontSizeScaleIs(FloatEq(1.0f)),
                                               GlyphXAdvanceIs(DoubleNear(60.0, 1e-4))),
                                         AllOf(GlyphIndexIs(1), GlyphFontSizeScaleIs(FloatEq(1.0f)),
                                               GlyphXAdvanceIs(DoubleNear(50.0, 1e-4)))));
}

// Each smcp lookup applies to the previous lookup's output, in lookup-list order.
TEST_F(TextBackendSimpleTest, NativeSmallCapsChainLookupsInOrder) {
  const FontHandle font = loadFont(MakeGsubTestFont(GsubSmcpTable(
      {GposLookup(1, SingleSubstGlyph(3, 1)), GposLookup(1, SingleSubstGlyph(1, 2))})));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "a", 0, 1, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs, ElementsAre(GlyphIndexIs(2)));
}

// A substitute past the face's glyphs is ignored rather than read out of range.
TEST_F(TextBackendSimpleTest, NativeSmallCapsIgnoreAnOutOfRangeSubstitute) {
  const FontHandle font =
      loadFont(MakeGsubTestFont(GsubSmcpTable({GposLookup(1, SingleSubstGlyph(3, 999))})));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "a", 0, 1, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs, ElementsAre(AllOf(GlyphIndexIs(3), GlyphFontSizeScaleIs(FloatEq(1.0f)),
                                               GlyphXAdvanceIs(DoubleNear(70.0, 1e-4)))));
}

// A face whose smcp lookups hold more single substitution subtables than the reader admits is
// treated as having no native small caps, so its lowercase letters keep the synthesized capitals.
TEST_F(TextBackendSimpleTest, NativeSmallCapsRejectAFaceOverTheSubtableLimit) {
  const std::vector<std::vector<uint8_t>> lookups(65, GposLookup(1, SingleSubstGlyph(3, 2)));
  const FontHandle font = loadFont(MakeGsubTestFont(GsubSmcpTable(lookups)));
  EXPECT_FALSE(backend_.hasSmallCapsFeature(font));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "a", 0, 1, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs,
              ElementsAre(AllOf(GlyphIndexIs(1), GlyphFontSizeScaleIs(FloatEq(0.8f)))));
}

TEST_F(TextBackendSimpleTest, NativeSmallCapsUseTheSelectedScript) {
  const FontHandle font = loadFont(MakeGsubTestFont(
      GsubTable({{}, {0}}, {{"smcp", {0}}}, {GposLookup(1, SingleSubstGlyph(3, 2))})));
  EXPECT_TRUE(backend_.hasSmallCapsFeature(font));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "a", 0, 1, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs,
              ElementsAre(AllOf(GlyphIndexIs(2), GlyphFontSizeScaleIs(FloatEq(1.0f)))));
}

TEST_F(TextBackendSimpleTest, NativeSmallCapsSelectionDoesNotDependOnCacheOrder) {
  std::vector<uint8_t> gsub =
      GsubTable({{}}, {{"smcp", {0}}}, {GposLookup(1, SingleSubstGlyph(3, 2))}, {"latn"});
  // This fixture has one script with a default LangSys with no features, at the table end.
  constexpr uint16_t kLanguages = 40;
  gsub.resize(gsub.size() - 10);
  AppendBE16(&gsub, 4 + kLanguages * 6);
  AppendBE16(&gsub, kLanguages);
  size_t offset = 4 + kLanguages * 6 + 6;  // Follow the default language system.
  for (uint16_t i = 0; i < kLanguages; ++i) {
    AppendBE16(&gsub, 0x4130);  // A0
    AppendBE16(&gsub, static_cast<uint16_t>(0x3030 + (i / 10) * 256 + i % 10));
    AppendBE16(&gsub, static_cast<uint16_t>(offset));
    offset += 6 + (i % 2 == 0 ? 2 : 0);
  }
  AppendBE16(&gsub, 0);
  AppendBE16(&gsub, 0xFFFF);
  AppendBE16(&gsub, 0);  // Default language has no features.
  for (uint16_t i = 0; i < kLanguages; ++i) {
    AppendBE16(&gsub, 0);
    AppendBE16(&gsub, 0xFFFF);
    AppendBE16(&gsub, i % 2 == 0 ? 1 : 0);
    if (i % 2 == 0) {
      AppendBE16(&gsub, 0);
    }
  }

  const FontHandle font = loadFont(MakeGsubTestFont(gsub));
  const auto check = [&](uint16_t i) {
    TextBackend::ShapingContext context{0, 1};
    context.openTypeLanguageTags = {0x41303030u + (i / 10) * 256u + i % 10};
    const auto shaped =
        backend_.shapeRunInContext(font, 100.f, "a", context, 0, 1, false, TextOrientation::Mixed,
                                   FontVariant::SmallCaps, false);
    const bool native = i % 2 == 0;
    EXPECT_THAT(shaped.glyphs, ElementsAre(AllOf(GlyphIndexIs(native ? 2 : 1),
                                                 GlyphFontSizeScaleIs(FloatEq(native ? 1 : .8f)))))
        << i;
  };
  for (uint16_t i = 0; i < kLanguages; ++i) {
    check(i);
  }
  check(0);
  check(1);
}

// A format-2 coverage range's startCoverageIndex selects the substitute.
TEST_F(TextBackendSimpleTest, NativeSmallCapsUseTheRangeStartCoverageIndex) {
  const FontHandle font = loadFont(MakeGsubTestFont(
      GsubSmcpTable({GposLookup(1, SingleSubstRanges({{1, 1, 0}, {3, 3, 1}}, {1, 2}))})));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "aA", 0, 2, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs, ElementsAre(GlyphIndexIs(2), GlyphIndexIs(1)));
}

// Within one lookup, the first subtable that covers a glyph applies and the rest are skipped.
TEST_F(TextBackendSimpleTest, NativeSmallCapsApplyTheFirstCoveringSubtable) {
  const FontHandle font = loadFont(MakeGsubTestFont(
      GsubSmcpTable({GsubLookup(1, {SingleSubstGlyph(3, 2), SingleSubstGlyph(3, 1)})})));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "a", 0, 1, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs, ElementsAre(GlyphIndexIs(2)));
}

// An extension that wraps a lookup type other than single substitution contributes nothing.
TEST_F(TextBackendSimpleTest, NativeSmallCapsIgnoreAnExtensionOfAnotherType) {
  const FontHandle font = loadFont(MakeGsubTestFont(
      GsubSmcpTable({GsubExtensionLookup(SingleSubstGlyph(3, 2), /*extensionLookupType=*/4)})));
  EXPECT_FALSE(backend_.hasSmallCapsFeature(font));
}

// A language system whose records exceed the read budget leaves the face without native small
// caps rather than walking every record.
TEST_F(TextBackendSimpleTest, NativeSmallCapsStopAtTheReadBudget) {
  const std::vector<uint16_t> repeated(40000, 0);
  const FontHandle font = loadFont(MakeGsubTestFont(
      GsubTable({repeated}, {{"smcp", {0}}}, {GposLookup(1, SingleSubstGlyph(3, 2))})));
  EXPECT_FALSE(backend_.hasSmallCapsFeature(font));
}

// A GSUB table shorter than its header has no features.
TEST_F(TextBackendSimpleTest, NativeSmallCapsIgnoreATruncatedGsub) {
  const FontHandle font = loadFont(MakeGsubTestFont({0, 1, 0, 0, 0}));
  EXPECT_FALSE(backend_.hasSmallCapsFeature(font));

  const auto shaped =
      backend_.shapeRun(font, 100.0f, "a", 0, 1, false, FontVariant::SmallCaps, false);
  EXPECT_THAT(shaped.glyphs, ElementsAre(GlyphFontSizeScaleIs(FloatEq(0.8f))));
}

std::vector<uint8_t> MakeBracketFontData() {
  return MakeSfnt({
      {"cmap", CmapTable({{'(', '(', 1},
                          {')', ')', 2},
                          {'A', 'A', 3},
                          {0x3008, 0x3008, 1},
                          {0x3009, 0x3009, 2}})},
      {"glyf", QuadGlyphData()},
      {"head", HeadTable(1000)},
      {"hhea", HheaTable(800, -200, 100, 4)},
      {"hmtx", HmtxTable({400, 500, 600, 700})},
      {"loca", LocaTable()},
      {"maxp", MaxpTable(4)},
  });
}

TEST_F(TextBackendSimpleTest, SidewaysRtlBracketsKeepHorizontalMirroringAndSourceOrder) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const FontHandle font = loadFont(MakeBracketFontData());
  ASSERT_THAT(font, testing::Not(testing::Eq(FontHandle())));
  constexpr std::string_view text = "(A)";
  const auto covered = backend_.shapeRunNoKerning(font, 100, text, 0, text.size(), false,
                                                  FontVariant::Normal, false);
  ASSERT_THAT(covered.glyphs, ElementsAre(GlyphIndexIs(1), GlyphIndexIs(3), GlyphIndexIs(2)));
  TextBackend::ShapingContext::WorkBudget work{4096, 64};
  TextBackend::ShapingContext context;
  context.byteLength = text.size();
  context.work = &work;
  context.rightToLeft = true;
  const auto horizontal =
      backend_.shapeRunInContext(font, 100, text, context, 0, text.size(), false,
                                 TextOrientation::Mixed, FontVariant::Normal, false);
  ASSERT_THAT(
      horizontal.glyphs,
      ElementsAre(AllOf(GlyphIndexIs(1), Field("cluster", &TextBackend::ShapedGlyph::cluster, 2)),
                  AllOf(GlyphIndexIs(3), Field("cluster", &TextBackend::ShapedGlyph::cluster, 1)),
                  AllOf(GlyphIndexIs(2), Field("cluster", &TextBackend::ShapedGlyph::cluster, 0))));
  for (const auto orientation : {TextOrientation::Mixed, TextOrientation::Sideways}) {
    SCOPED_TRACE(orientation);
    const auto vertical = backend_.shapeRunInContext(font, 100, text, context, 0, text.size(), true,
                                                     orientation, FontVariant::Normal, false);
    ASSERT_THAT(work.rejected, testing::IsFalse());
    ASSERT_THAT(vertical.glyphs, SizeIs(horizontal.glyphs.size()));
    EXPECT_THAT(vertical.backward, testing::Optional(testing::IsTrue()));
    for (size_t i = 0; i < vertical.glyphs.size(); ++i) {
      EXPECT_THAT(vertical.glyphs[i].glyphIndex, testing::Eq(horizontal.glyphs[i].glyphIndex));
      EXPECT_THAT(vertical.glyphs[i].cluster, testing::Eq(horizontal.glyphs[i].cluster));
      EXPECT_THAT(vertical.glyphs[i].yAdvance, DoubleNear(horizontal.glyphs[i].xAdvance, 1e-4));
    }
  }
}

TEST_F(TextBackendSimpleTest, UprightAndMixedCjkContextRetainTheirVerticalShapingProfile) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  const FontHandle font = loadFont(MakeBracketFontData());
  ASSERT_THAT(font, testing::Not(testing::Eq(FontHandle())));
  for (const auto& [text, orientation, clusters] :
       {std::tuple{std::string_view("(A)"), TextOrientation::Upright,
                   std::vector<uint32_t>{0, 1, 2}},
        std::tuple{std::string_view("〈A〉"), TextOrientation::Mixed,
                   std::vector<uint32_t>{0, 3, 4}}}) {
    SCOPED_TRACE(text);
    const auto covered = backend_.shapeRunNoKerning(font, 100, text, 0, text.size(), true,
                                                    orientation, FontVariant::Normal, false);
    ASSERT_THAT(covered.glyphs, ElementsAre(GlyphIndexIs(1), GlyphIndexIs(3), GlyphIndexIs(2)));
    TextBackend::ShapingContext::WorkBudget work{4096, 64};
    TextBackend::ShapingContext context;
    context.byteLength = text.size();
    context.work = &work;
    context.rightToLeft = true;
    const auto contextual = backend_.shapeRunInContext(
        font, 100, text, context, 0, text.size(), true, orientation, FontVariant::Normal, false);
    ASSERT_THAT(work.rejected, testing::IsFalse());
    ASSERT_THAT(contextual.glyphs, SizeIs(3));
    EXPECT_THAT(contextual.backward, testing::Optional(testing::IsFalse()));
    for (size_t i = 0; i < contextual.glyphs.size(); ++i) {
      EXPECT_THAT(contextual.glyphs[i].glyphIndex, testing::Eq(covered.glyphs[i].glyphIndex));
      EXPECT_THAT(contextual.glyphs[i].cluster, testing::Eq(clusters[i]));
    }
  }
}

// -- Cross-span kerning -------------------------------------------------------

TEST_F(TextBackendSimpleTest, CrossSpanKernAppliesPerWritingModeAndOrientation) {
  const FontHandle font = fullFont();

  // Horizontal: kern pair (A, V) = -100 units at scale 0.1.
  EXPECT_NEAR(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', false), -10.0, 1e-4);
  // Vertical sideways Latin still kerns along the advance direction.
  EXPECT_NEAR(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 'V', true), -10.0, 1e-4);
  // Horizontal kerning against an upright CJK codepoint.
  EXPECT_NEAR(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 0x4E00, false), -8.0, 1e-4);
  // Vertical upright CJK never kerns, even with a matching kern pair.
  EXPECT_DOUBLE_EQ(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'A', 0x4E00, true), 0.0);
  // No kern pair defined in the (V, A) direction.
  EXPECT_DOUBLE_EQ(backend_.crossSpanKern(font, 100.0f, font, 100.0f, 'V', 'A', false), 0.0);
}

// -- Glyph outlines -----------------------------------------------------------

TEST_F(TextBackendSimpleTest, GlyphOutlineEmptyForEmptyGlyph) {
  const FontHandle font = fullFont();

  // Glyph 2 ('V') has a zero-length glyf entry.
  EXPECT_TRUE(backend_.glyphOutline(font, 2, 0.1f).empty());
}

TEST_F(TextBackendSimpleTest, GlyphOutlineDecodesQuadraticSegmentsWithFlippedY) {
  const FontHandle font = fullFont();

  // Glyph 1 is a single quadratic contour; Y flips from font-up to SVG-down.
  const Path path = backend_.glyphOutline(font, 1, 0.1f);
  ASSERT_FALSE(path.empty());

  const bool hasQuad =
      std::any_of(path.commands().begin(), path.commands().end(),
                  [](const auto& command) { return command.verb == Path::Verb::QuadTo; });
  EXPECT_TRUE(hasQuad);

  const Box2d bounds = path.bounds();
  EXPECT_NEAR(bounds.topLeft.x, 0.0, 1e-4);
  EXPECT_NEAR(bounds.bottomRight.x, 10.0, 1e-4);
  EXPECT_LT(bounds.topLeft.y, 0.0);  // Above the baseline in SVG coordinates.
  EXPECT_NEAR(bounds.bottomRight.y, 0.0, 1e-4);
}

TEST_F(TextBackendSimpleTest, VariableAdvancesAndInkMatchRobotoFlexDesignUnits) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  tests::ExpectRobotoFlexMetrics(backend_, font);
}

TEST_F(TextBackendSimpleTest, VariableGposPairAdjustmentMatchesNoKerningAndCrossSpanControls) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x6f70737au, 40.0), testing::IsTrue());
  ASSERT_THAT(settings.set(0x47524144u, -200.0), testing::IsTrue());
  constexpr std::string_view kText = "Grade";
  const auto paired =
      backend_.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false, settings);
  const auto unkerned = backend_.shapeRunNoKerningWithVariations(
      font, 40.0f, kText, 0, kText.size(), false, TextOrientation::Mixed, FontVariant::Normal,
      false, settings);
  ASSERT_THAT(paired.glyphs, SizeIs(kText.size()));
  ASSERT_THAT(unkerned.glyphs, SizeIs(kText.size()));
  constexpr double kDesignUnitsPerPixel = 51.2;
  EXPECT_THAT(paired.glyphs[2].xKern * kDesignUnitsPerPixel, DoubleNear(-37.0, 1.0));
  EXPECT_THAT(unkerned.glyphs[2].xKern, DoubleEq(0.0));
  const double crossSpan = backend_.crossSpanKernWithVariations(
      font, 40.0f, font, 40.0f, 'r', 'a', false, TextOrientation::Mixed, nullptr, settings);
  EXPECT_THAT(crossSpan * kDesignUnitsPerPixel, DoubleNear(-37.0, 1.0));
}

TEST_F(TextBackendSimpleTest, RepeatedVariableGlyphSharesOneShapingWorkAdmission) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x77676874u, 700.0), testing::IsTrue());
  constexpr std::string_view kText = "aaaa";
  const auto base = backend_.shapeRun(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false);
  ASSERT_THAT(base.glyphs, SizeIs(kText.size()));
  const auto complexity =
      backend_.variableGlyphOutlineComplexity(font, base.glyphs.front().glyphIndex, settings);
  ASSERT_THAT(complexity, testing::Optional(testing::_));

  TextBackend::ShapingContext::WorkBudget work{4096, 64};
  work.glyphOutlineVertices = complexity->maximumVertices;
  work.glyphOutlineWork = complexity->work;
  TextBackend::ShapingContext context{0, kText.size()};
  context.work = &work;
  const auto varied = backend_.shapeRunInContextWithVariations(
      font, 40.0f, kText, context, 0, kText.size(), false, TextOrientation::Mixed,
      FontVariant::Normal, /*kerning=*/true, settings);

  EXPECT_THAT(work.rejected, testing::IsFalse());
  EXPECT_THAT(varied.glyphs, SizeIs(kText.size()));
  EXPECT_THAT(work.glyphOutlineVertices, testing::Eq(0u));
  EXPECT_THAT(work.glyphOutlineWork, testing::Eq(0u));
}

TEST_F(TextBackendSimpleTest, DistinctVariableGlyphsRejectAtAggregateShapingWorkLimit) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x77676874u, 700.0), testing::IsTrue());
  constexpr std::string_view kText = "ab";
  const auto base = backend_.shapeRun(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false);
  ASSERT_THAT(base.glyphs, SizeIs(kText.size()));
  ASSERT_THAT(base.glyphs[0].glyphIndex, testing::Ne(base.glyphs[1].glyphIndex));
  const auto first =
      backend_.variableGlyphOutlineComplexity(font, base.glyphs.front().glyphIndex, settings);
  ASSERT_THAT(first, testing::Optional(testing::_));

  TextBackend::ShapingContext::WorkBudget work{4096, 64};
  work.glyphOutlineVertices = first->maximumVertices;
  work.glyphOutlineWork = first->work;
  TextBackend::ShapingContext context{0, kText.size()};
  context.work = &work;
  const auto varied = backend_.shapeRunInContextWithVariations(
      font, 40.0f, kText, context, 0, kText.size(), false, TextOrientation::Mixed,
      FontVariant::Normal, /*kerning=*/true, settings);

  EXPECT_THAT(work.rejected, testing::IsTrue());
  EXPECT_THAT(varied.glyphs, testing::IsEmpty());
}

TEST_F(TextBackendSimpleTest, LayoutChargesEachVariableGlyphOnceAcrossCalls) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x77676874u, 700.0), testing::IsTrue());
  const auto shape = [&](std::string_view text, TextBackend::VariationWork* layout) {
    // Each call has its own context, as each bidirectional or line-breaking fragment does.
    TextBackend::ShapingContext::WorkBudget calls{4096, 64};
    TextBackend::ShapingContext context{0, text.size()};
    context.work = &calls;
    auto run = backend_.shapeRunInContextWithVariations(
        font, 40.0f, text, context, 0, text.size(), false, TextOrientation::Mixed,
        FontVariant::Normal, /*kerning=*/true, {settings, layout});
    EXPECT_THAT(calls.rejected, testing::IsFalse());
    return run;
  };
  const auto reference = shape("a", nullptr);
  ASSERT_THAT(reference.glyphs, SizeIs(1));
  const auto complexity =
      backend_.variableGlyphOutlineComplexity(font, reference.glyphs[0].glyphIndex, settings);
  ASSERT_THAT(complexity, testing::Optional(_));

  TextBackend::VariationWork layout;
  layout.budget.glyphOutlineVertices = complexity->maximumVertices;
  layout.budget.glyphOutlineWork = complexity->work;
  EXPECT_THAT(shape("a", &layout).glyphs, SizeIs(1));
  EXPECT_THAT(layout.budget.glyphOutlineWork, Eq(0u));
  const auto repeated = shape("aa", &layout);
  ASSERT_THAT(repeated.glyphs, SizeIs(2));
  EXPECT_THAT(repeated.glyphs[0].xAdvance, DoubleEq(reference.glyphs[0].xAdvance));
  EXPECT_THAT(layout.budget.rejected, testing::IsFalse());

  // The allowance is spent, so neither a new shaping call nor a kerning call gets another one.
  EXPECT_THAT(shape("b", &layout).glyphs, testing::IsEmpty());
  EXPECT_THAT(layout.budget.rejected, testing::IsTrue());
  layout.budget.rejected = false;
  EXPECT_THAT(
      backend_.crossSpanKernWithVariations(font, 40.0f, font, 40.0f, 'r', 'a', false,
                                           TextOrientation::Mixed, nullptr, {settings, &layout}),
      DoubleEq(0.0));
  EXPECT_THAT(layout.budget.rejected, testing::IsTrue());
}

TEST_F(TextBackendSimpleTest, VariableGposPairFallsBackWhenHvarCannotKeepTheInstanceCoherent) {
  std::vector<uint8_t> bytes = LoadVariableFontFixture();
  const auto hvar = FindSfntTableOffset(bytes, "HVAR");
  ASSERT_THAT(hvar, testing::Optional(_));
  WriteBE16(&bytes, *hvar, 2u);
  const FontHandle font = loadFont(bytes);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x6f70737au, 40.0), testing::IsTrue());
  ASSERT_THAT(settings.set(0x47524144u, -200.0), testing::IsTrue());
  constexpr std::string_view kText = "ra";
  const auto base = backend_.shapeRun(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false);
  const auto varied =
      backend_.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false, settings);
  ASSERT_THAT(base.glyphs, SizeIs(2u));
  ASSERT_THAT(varied.glyphs, SizeIs(base.glyphs.size()));
  EXPECT_THAT(varied.glyphs[0].xAdvance, DoubleEq(base.glyphs[0].xAdvance));
  EXPECT_THAT(varied.glyphs[1].xAdvance, DoubleEq(base.glyphs[1].xAdvance));
  EXPECT_THAT(base.glyphs[1].xKern, DoubleEq(0.0));
  EXPECT_THAT(varied.glyphs[1].xKern, DoubleEq(base.glyphs[1].xKern));

  const double defaultCrossSpan = backend_.crossSpanKern(font, 40.0f, font, 40.0f, 'r', 'a', false);
  const double variedCrossSpan = backend_.crossSpanKernWithVariations(
      font, 40.0f, font, 40.0f, 'r', 'a', false, TextOrientation::Mixed, nullptr, settings);
  EXPECT_THAT(defaultCrossSpan, DoubleEq(0.0));
  EXPECT_THAT(variedCrossSpan, DoubleEq(defaultCrossSpan));
}

TEST_F(TextBackendSimpleTest, VariableTrueTypeAxesChangeAdvanceAndOutlineWithoutStateLeak) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  constexpr uint32_t kWeight = 0x77676874u;
  constexpr uint32_t kWidth = 0x77647468u;
  FontVariationSettings narrow;
  FontVariationSettings wide;
  FontVariationSettings light;
  FontVariationSettings bold;
  ASSERT_THAT(narrow.set(kWidth, 25.0), testing::IsTrue());
  ASSERT_THAT(wide.set(kWidth, 151.0), testing::IsTrue());
  ASSERT_THAT(light.set(kWeight, 100.0), testing::IsTrue());
  ASSERT_THAT(bold.set(kWeight, 700.0), testing::IsTrue());
  constexpr std::string_view kText = "Variable";
  const auto narrowRun =
      backend_.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false, narrow);
  const auto wideRun =
      backend_.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false, wide);
  ASSERT_THAT(narrowRun.glyphs, SizeIs(wideRun.glyphs.size()));
  const auto advance = [](const TextBackend::ShapedRun& run) {
    double sum = 0.0;
    for (const auto& glyph : run.glyphs) {
      sum += glyph.xAdvance;
    }
    return sum;
  };
  EXPECT_THAT(advance(narrowRun), testing::Ne(advance(wideRun)));
  ASSERT_THAT(narrowRun.glyphs, testing::Not(testing::IsEmpty()));
  const int glyph = narrowRun.glyphs.front().glyphIndex;
  const float scale = backend_.scaleForEmToPixels(font, 40.0f);
  const Path lightOutline = backend_.glyphOutlineWithVariations(font, glyph, scale, true, light);
  const Path boldOutline = backend_.glyphOutlineWithVariations(font, glyph, scale, true, bold);
  ASSERT_THAT(lightOutline.commands(), testing::Not(testing::IsEmpty()));
  ASSERT_THAT(boldOutline.commands(), testing::Not(testing::IsEmpty()));
  EXPECT_THAT(lightOutline.points(), testing::Not(testing::ElementsAreArray(boldOutline.points())));
  const auto baseComplexity = fontManager_.glyphOutlineComplexity(font, glyph);
  const auto variableComplexity = backend_.variableGlyphOutlineComplexity(font, glyph, light);
  ASSERT_THAT(baseComplexity, testing::Optional(_));
  ASSERT_THAT(variableComplexity, testing::Optional(_));
  EXPECT_THAT(variableComplexity->maximumVertices, Eq(baseComplexity->maximumVertices));
  EXPECT_THAT(variableComplexity->work, Gt(baseComplexity->work));
}

TEST_F(TextBackendSimpleTest, HvarSupportsFormatOneMapsAndLongWordDeltas) {
  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x77676874u, 700.0), testing::IsTrue());
  constexpr double kExpectedDelta = 599.9755859375;
  for (const auto& [label, longWords, formatOneMap] :
       std::vector<std::tuple<const char*, bool, bool>>{{"format zero", false, false},
                                                        {"format one", false, true},
                                                        {"long words", true, false}}) {
    SCOPED_TRACE(label);
    const FontHandle font =
        loadFont(MakeWeightAxisTestFont({{"HVAR", HvarWeightTable(longWords, formatOneMap)}}));
    ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
    EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, font, 1, weight),
                testing::Optional(DoubleNear(kExpectedDelta, 1e-9)));
  }
}

TEST_F(TextBackendSimpleTest, ExcessiveCoordinatesClampToTheDeclaredAxisRange) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  FontVariationSettings maximum;
  FontVariationSettings excessive;
  ASSERT_THAT(maximum.set(0x77647468u, 151.0), testing::IsTrue());
  ASSERT_THAT(excessive.set(0x77647468u, 1e30), testing::IsTrue());
  const auto expected = VariableHorizontalAdvanceDelta(fontManager_, font, 53, maximum);
  ASSERT_THAT(expected, testing::Optional(Not(DoubleEq(0.0))));
  EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, font, 53, excessive), Eq(expected));
}

// OpenType gives an item without variation data the index 0xFFFF/0xFFFF. HarfBuzz and FreeType
// read every other index outside the store as a zero delta too.
TEST_F(TextBackendSimpleTest, HvarIndexOutsideTheStoreMeansNoVariation) {
  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x77676874u, 700.0), testing::IsTrue());
  for (const uint32_t index : {0xffffffffu, 0x00000002u, 0x00010000u}) {
    SCOPED_TRACE(index);
    const FontHandle font = loadFont(MakeWeightAxisTestFont({{"HVAR", HvarMappedTable(index)}}));
    ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
    EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, font, 1, weight),
                testing::Optional(DoubleEq(0.0)));
  }
}

// OpenType ignores an axis whose region coordinates are out of order or cross zero.
TEST_F(TextBackendSimpleTest, InvalidVariationRegionAxisIsIgnored) {
  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x77676874u, 700.0), testing::IsTrue());
  for (const auto& [label, region] : std::vector<std::pair<const char*, VariationRegion>>{
           {"crosses zero", {.start = 0xc000, .peak = 0x4000, .end = 0x4000}},
           {"start after peak", {.start = 0x4000, .peak = 0x2000, .end = 0x4000}},
           {"peak after end", {.start = 0, .peak = 0x4000, .end = 0x1000}}}) {
    SCOPED_TRACE(label);
    const FontHandle font =
        loadFont(MakeWeightAxisTestFont({{"HVAR", HvarWeightTable(false, false, region)}}));
    ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
    EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, font, 1, weight),
                testing::Optional(DoubleEq(1000.0)));
  }
}

TEST_F(TextBackendSimpleTest, FormatOnePairVariationIsRelativeToThePairSet) {
  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x77676874u, 700.0), testing::IsTrue());
  const auto adjustment = [&](uint16_t outer, uint16_t inner,
                              const std::vector<uint16_t>& kernLookups) {
    const FontHandle font =
        loadFont(MakeWeightAxisTestFont({{"GDEF", GdefVariationStoreTable()},
                                         {"GPOS", GposFormatOneTable(outer, inner, kernLookups)}}));
    EXPECT_THAT(static_cast<bool>(font), testing::IsTrue());
    return VariablePairAdvanceAdjustmentForCoherentGlyphs(fontManager_, font, 1, 1, weight);
  };
  constexpr double kVaried = -50.0 + 599.9755859375;
  EXPECT_THAT(adjustment(0, 1, {1}), testing::Optional(DoubleNear(kVaried, 1e-9)));
  EXPECT_THAT(adjustment(0xffff, 0xffff, {1}), testing::Optional(DoubleEq(-50.0)));
  // Fonts often repeat one kern feature for each script. Features that list different lookups
  // need script selection, which the basic tier does not do.
  EXPECT_THAT(adjustment(0, 1, {1, 1}), testing::Optional(DoubleNear(kVaried, 1e-9)));
  EXPECT_THAT(adjustment(0, 1, {1, 0}), Eq(std::nullopt));
}

TEST_F(TextBackendSimpleTest, AvarAxisWithoutMappingsIsUnchanged) {
  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x77676874u, 700.0), testing::IsTrue());
  const auto delta = [&](const std::vector<std::pair<uint16_t, uint16_t>>& mappings) {
    const FontHandle font = loadFont(MakeWeightAxisTestFont(
        {{"HVAR", HvarWeightTable(false, false)}, {"avar", AvarTable(mappings)}}));
    EXPECT_THAT(static_cast<bool>(font), testing::IsTrue());
    return VariableHorizontalAdvanceDelta(fontManager_, font, 1, weight);
  };
  EXPECT_THAT(delta({}), testing::Optional(DoubleNear(599.9755859375, 1e-9)));
  EXPECT_THAT(delta({{0xc000, 0xc000}, {0, 0}, {0x4000, 0x4000}}),
              testing::Optional(DoubleNear(599.9755859375, 1e-9)));
}

TEST_F(TextBackendSimpleTest, CompositeGlyphFallsBackAsOneCoherentInstance) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x77676874u, 700.0), testing::IsTrue());
  constexpr std::string_view kText = "%";
  const auto base = backend_.shapeRun(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false);
  const auto varied =
      backend_.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false, weight);
  ASSERT_THAT(base.glyphs, SizeIs(1));
  ASSERT_THAT(varied.glyphs, SizeIs(1));
  EXPECT_THAT(base.glyphs.front().glyphIndex, Eq(6));
  EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, font, 6, weight),
              testing::Optional(Not(DoubleEq(0.0))));
  EXPECT_THAT(DecodeVariableTrueTypeOutline(fontManager_, font, 6, 1.0f, weight), Eq(std::nullopt));
  EXPECT_THAT(backend_.variableGlyphOutlineComplexity(font, 6, weight), Eq(std::nullopt));
  EXPECT_THAT(varied.glyphs.front().xAdvance, DoubleEq(base.glyphs.front().xAdvance));

  const float scale = backend_.scaleForEmToPixels(font, 40.0f);
  const Path baseOutline = backend_.glyphOutline(font, 6, scale);
  const Path variedOutline = backend_.glyphOutlineWithVariations(font, 6, scale, true, weight);
  EXPECT_THAT(variedOutline.points(), testing::ElementsAreArray(baseOutline.points()));
}

TEST_F(TextBackendSimpleTest, UnsupportedHvarFallsBackForBothOutlineAndAdvance) {
  std::vector<uint8_t> bytes = LoadVariableFontFixture();
  const auto hvar = FindSfntTableOffset(bytes, "HVAR");
  ASSERT_THAT(hvar, testing::Optional(_));
  WriteBE16(&bytes, *hvar, 2u);
  const FontHandle font = loadFont(bytes);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x77676874u, 700.0), testing::IsTrue());
  constexpr std::string_view kText = "T";
  const auto base = backend_.shapeRun(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false);
  const auto varied =
      backend_.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false, weight);
  ASSERT_THAT(base.glyphs, SizeIs(1));
  ASSERT_THAT(varied.glyphs, SizeIs(1));
  EXPECT_THAT(varied.glyphs.front().xAdvance, DoubleEq(base.glyphs.front().xAdvance));
  EXPECT_THAT(backend_.variableGlyphOutlineComplexity(font, base.glyphs.front().glyphIndex, weight),
              Eq(std::nullopt));
  const float scale = backend_.scaleForEmToPixels(font, 40.0f);
  const Path baseOutline = backend_.glyphOutline(font, base.glyphs.front().glyphIndex, scale);
  const Path variedOutline = backend_.glyphOutlineWithVariations(
      font, varied.glyphs.front().glyphIndex, scale, true, weight);
  EXPECT_THAT(variedOutline.points(), testing::ElementsAreArray(baseOutline.points()));
}

TEST_F(TextBackendSimpleTest, VariableTableDecodersRejectMalformedHeaders) {
  std::vector<uint8_t> bytes = LoadVariableFontFixture();
  const auto gvar = FindSfntTableOffset(bytes, "gvar");
  const auto hvar = FindSfntTableOffset(bytes, "HVAR");
  ASSERT_THAT(gvar, testing::Optional(testing::_));
  ASSERT_THAT(hvar, testing::Optional(testing::_));
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x77676874u, 700.0), testing::IsTrue());

  const FontHandle valid = loadFont(bytes);
  ASSERT_THAT(static_cast<bool>(valid), testing::IsTrue());
  const auto shaped = backend_.shapeRun(valid, 40.0f, "A", 0, 1, false, FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(1));
  const int glyph = shaped.glyphs.front().glyphIndex;
  const float scale = backend_.scaleForEmToPixels(valid, 40.0f);
  EXPECT_THAT(DecodeVariableTrueTypeOutline(fontManager_, valid, glyph, scale, settings),
              testing::Optional(testing::_));
  EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, valid, glyph, settings),
              testing::Optional(testing::_));

  WriteBE16(&bytes, *gvar, 2u);
  WriteBE16(&bytes, *hvar, 2u);
  const FontHandle malformed = loadFont(bytes);
  ASSERT_THAT(static_cast<bool>(malformed), testing::IsTrue());
  EXPECT_THAT(DecodeVariableTrueTypeOutline(fontManager_, malformed, glyph, scale, settings),
              testing::Eq(std::nullopt));
  EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, malformed, glyph, settings),
              testing::Eq(std::nullopt));
}

TEST_F(TextBackendSimpleTest, VariableCoordinatesApplyFixedPointAvarMapping) {
  std::vector<uint8_t> bytes = LoadVariableFontFixture();
  const auto avar = FindSfntTableOffset(bytes, "avar");
  ASSERT_THAT(avar, testing::Optional(testing::_));
  FontVariationSettings opticalSize;
  ASSERT_THAT(opticalSize.set(0x6f70737au, 40.0), testing::IsTrue());
  constexpr int kCapitalTGlyph = 53;

  const FontHandle mapped = loadFont(bytes);
  ASSERT_THAT(static_cast<bool>(mapped), testing::IsTrue());
  EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, mapped, kCapitalTGlyph, opticalSize),
              testing::Optional(DoubleNear(-112.314453125, 1e-9)));

  WriteBE16(&bytes, *avar, 2u);
  const FontHandle withoutValidAvar = loadFont(bytes);
  ASSERT_THAT(static_cast<bool>(withoutValidAvar), testing::IsTrue());
  EXPECT_THAT(
      VariableHorizontalAdvanceDelta(fontManager_, withoutValidAvar, kCapitalTGlyph, opticalSize),
      testing::Optional(DoubleNear(-42.402587890625, 1e-9)));
}

TEST_F(TextBackendSimpleTest, VariableCoordinatesMatchIndependentDesignOracle) {
  const FontHandle font = loadFont(LoadVariableFontFixture());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  const float scale = backend_.scaleForEmToPixels(font, 40.0f);

  FontVariationSettings weight;
  ASSERT_THAT(weight.set(0x6f70737au, 40.0), testing::IsTrue());
  ASSERT_THAT(weight.set(0x77647468u, 100.0), testing::IsTrue());
  ASSERT_THAT(weight.set(0x77676874u, 100.0), testing::IsTrue());
  const auto weightOutline = DecodeVariableTrueTypeOutline(fontManager_, font, 53, scale, weight);
  ASSERT_THAT(weightOutline, testing::Optional(testing::_));
  ASSERT_THAT(weightOutline->points(), SizeIs(8));
  EXPECT_THAT(weightOutline->points().front().x, DoubleNear(0.32388687133789062, 1e-12));
  EXPECT_THAT(weightOutline->points().front().y, DoubleNear(-27.525844573974609, 1e-12));
  EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, font, 53, weight),
              testing::Optional(DoubleNear(-136.314453125, 1e-9)));

  FontVariationSettings grade;
  ASSERT_THAT(grade.set(0x47524144u, -200.0), testing::IsTrue());
  ASSERT_THAT(grade.set(0x6f70737au, 40.0), testing::IsTrue());
  ASSERT_THAT(grade.set(0x77647468u, 100.0), testing::IsTrue());
  ASSERT_THAT(grade.set(0x77676874u, 400.0), testing::IsTrue());
  const auto gradeOutline = DecodeVariableTrueTypeOutline(fontManager_, font, 40, scale, grade);
  ASSERT_THAT(gradeOutline, testing::Optional(testing::_));
  ASSERT_THAT(gradeOutline->points(), SizeIs(42));
  EXPECT_THAT(gradeOutline->points().front().x, DoubleNear(2.3366451263427734, 1e-12));
  EXPECT_THAT(gradeOutline->points().front().y, DoubleNear(-13.666181564331055, 1e-12));
  EXPECT_THAT(VariableHorizontalAdvanceDelta(fontManager_, font, 40, grade),
              testing::Optional(DoubleNear(-151.5185546875, 1e-9)));
}

TEST_F(TextBackendSimpleTest, TrustedCffFallbackDecodesCurveSegments) {
  const FontHandle font = fontManager_.fallbackFont();
  ASSERT_TRUE(static_cast<bool>(font));
  ASSERT_TRUE(fontManager_.sfntTable(font, "CFF ").has_value());
  ASSERT_TRUE(fontManager_.isTrustedFont(font));

  const auto shaped = backend_.shapeRun(font, 100.0f, "O", 0, 1, false, FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, ElementsAre(GlyphIndexIs(testing::Gt(0))));

  const Path path = backend_.glyphOutline(font, shaped.glyphs[0].glyphIndex, 0.1f);
  ASSERT_FALSE(path.empty());
  EXPECT_TRUE(std::any_of(path.commands().begin(), path.commands().end(), [](const auto& command) {
    return command.verb == Path::Verb::QuadTo || command.verb == Path::Verb::CurveTo;
  }));
}

// -- Capability contracts -----------------------------------------------------

TEST_F(TextBackendSimpleTest, SimpleBackendHasNoAdvancedCapabilities) {
  const FontHandle font = fullFont();

  EXPECT_FALSE(backend_.isCursive('A'));
  EXPECT_FALSE(backend_.isCursive(0x0627));  // Arabic alef: cursive in the full backend only.
  EXPECT_FALSE(backend_.hasSmallCapsFeature(font));
  EXPECT_FALSE(backend_.bitmapGlyph(font, 1, 1.0f).has_value());
}

}  // namespace
}  // namespace donner::svg
